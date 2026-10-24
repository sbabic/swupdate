--[[

    SWUpdate Suricatta Lua module for the Mender Server.

    Author: Stefano Babic <stefano.babic@swupdate.org>
    Copyright (C) 2026, Stefano Babic
    SPDX-License-Identifier: GPL-2.0-only

    The module uses the device API of a Mender Server
    (https://docs.mender.io/api/): it authenticates the device with a
    signed request, sends the inventory, polls for deployments, installs
    them and reports their status.

    A deployment is a Mender Artifact with a SWU as payload of type
    "swu", for example:

        mender-artifact write module-image -T swu -f update.swu \
            -n release-2 -t <device type> -o update.mender

    The SWU is taken out of the artifact while it is downloaded, and it
    is installed as it streams; the artifact is never stored.

    After an update is installed, the persistent state is INSTALLED and
    the device reboots. The new system confirms the update by setting
    the state to TESTING (or by starting SWUpdate with "-c ok"), or
    rejects it with FAILED ("-c failed"). The module then reports
    success or failure to the server.

    The module keeps its state (installed artifact, deployment waiting
    for confirmation) in variables: in a libubootenv namespace if
    "namespace" is set, else in the bootloader environment.

--]]

local suricatta = require("suricatta")

local M = {}

M.API = {
    auth = "/api/devices/v1/authentication/auth_requests",
    next_v2 = "/api/devices/v2/deployments/device/deployments/next",
    next_v1 = "/api/devices/v1/deployments/device/deployments/next",
    status = "/api/devices/v1/deployments/device/deployments/%s/status",
    log = "/api/devices/v1/deployments/device/deployments/%s/log",
    inventory = "/api/devices/v1/inventory/device/attributes",
}

M.defaults = {
    private_key = "/var/lib/swupdate/mender-key.pem",
    key_type = "ed25519",
    payload_type = "swu",
    inventory_interval = 28800,
    abort_check_interval = 30,
}

--- Configuration, see M.defaults and server_start().
M.config = {}

M.device = {
    token = nil,          -- JWT from the server
    id_data = nil,        -- identity, JSON string
    pubkey = nil,         -- public key, PEM
    artifact_name = nil,  -- installed artifact
    pstate = nil,         -- persistent state
    last_inventory = nil, -- time of the last inventory upload
    not_accepted = false, -- authentication refused, waiting for acceptance
}

--- Deployment being handled, or reported after the reboot.
M.deployment = nil

--- Status to send for a deployment found in the state file at start.
M.pending_report = nil

M.channel = {}

M.polldelay = 300

--- The server has only the v1 deployments API (found at the first poll).
M.server_v1 = false


--[[ Helpers ]]

M.utils = {}

local function json_escape(s)
    return (s:gsub('[%c"\\]', function(c)
        local map = { ['"'] = '\\"', ["\\"] = "\\\\", ["\n"] = "\\n", ["\r"] = "\\r", ["\t"] = "\\t" }
        return map[c] or string.format("\\u%04x", c:byte())
    end))
end

--- Encode a Lua value as JSON. Tables with [1] are arrays, keys of
-- objects are sorted, so the encoding of the same value is stable.
function M.utils.json_encode(v)
    local t = type(v)
    if t == "nil" then
        return "null"
    elseif t == "boolean" then
        return tostring(v)
    elseif t == "number" then
        if v == math.floor(v) then
            return string.format("%d", v)
        end
        return tostring(v)
    elseif t == "string" then
        return '"' .. json_escape(v) .. '"'
    elseif t == "table" then
        local out = {}
        if v[1] ~= nil then
            for _, e in ipairs(v) do
                out[#out + 1] = M.utils.json_encode(e)
            end
            return "[" .. table.concat(out, ",") .. "]"
        end
        local keys = {}
        for k in pairs(v) do
            keys[#keys + 1] = tostring(k)
        end
        table.sort(keys)
        for _, k in ipairs(keys) do
            out[#out + 1] = M.utils.json_encode(k) .. ":" .. M.utils.json_encode(v[k])
        end
        return "{" .. table.concat(out, ",") .. "}"
    end
    error("cannot encode " .. t .. " as JSON")
end

function M.utils.url_encode(s)
    return (tostring(s):gsub("[^%w%-%._~]", function(c)
        return string.format("%%%02X", c:byte())
    end))
end

function M.utils.file_exists(path)
    local f = io.open(path, "r")
    if f then
        f:close()
        return true
    end
    return false
end

--- Parse "key=value" lines into a Table. A key found more than once
-- gets a list of values.
function M.utils.parse_kv(text)
    local result = {}
    for line in (text or ""):gmatch("[^\n]+") do
        local k, v = line:match("^%s*([^=%s][^=]-)%s*=%s*(.-)%s*$")
        if k then
            if result[k] == nil then
                result[k] = v
            elseif type(result[k]) == "table" then
                table.insert(result[k], v)
            else
                result[k] = { result[k], v }
            end
        end
    end
    return result
end

--- Run a program and parse its "key=value" output.
function M.utils.run_kv(cmd)
    local p = io.popen(cmd, "r")
    if not p then
        return nil
    end
    local out = p:read("*a")
    p:close()
    return M.utils.parse_kv(out)
end

local function trim(s)
    return (s or ""):match("^%s*(.-)%s*$")
end


--[[ State, in a libubootenv namespace or in the bootloader environment ]]

M.VARS = {
    artifact_name = "mender_artifact_name",             -- installed artifact
    deployment = "mender_deployment",                   -- deployment waiting for confirmation
    deployment_artifact = "mender_deployment_artifact", -- and its artifact
}

local function var_get(name)
    local value
    if M.config.namespace then
        value = suricatta.vars.get(name, M.config.namespace)
    else
        value = suricatta.bootloader.env.get(name)
    end
    if value == nil or value == "" then
        return nil
    end
    return value
end

local function var_set(name, value)
    local ok
    if M.config.namespace then
        ok = suricatta.vars.set(name, value, M.config.namespace)
    else
        ok = suricatta.bootloader.env.set(name, value)
    end
    if not ok then
        suricatta.notify.error("Cannot set %s.", name)
    end
    return ok
end

local function var_unset(name)
    if M.config.namespace then
        return suricatta.vars.unset(name, M.config.namespace)
    end
    return suricatta.bootloader.env.unset(name)
end

local function load_artifact_name()
    return var_get(M.VARS.artifact_name) or M.config.artifact_name
end

local function save_artifact_name(name)
    M.device.artifact_name = name
    return var_set(M.VARS.artifact_name, name)
end

local function load_deployment()
    local id = var_get(M.VARS.deployment)
    if id then
        return { id = id, artifact_name = var_get(M.VARS.deployment_artifact) }
    end
    return nil
end

--- The deployment counts as stored once its id is set, so set it last.
local function save_deployment(deployment)
    return var_set(M.VARS.deployment_artifact, deployment.artifact_name or "")
        and var_set(M.VARS.deployment, deployment.id)
end

local function clear_deployment()
    var_unset(M.VARS.deployment)
    var_unset(M.VARS.deployment_artifact)
end

local function save_pstate(state)
    if M.config.dry_run then
        return true
    end
    if not suricatta.pstate.save(state) then
        suricatta.notify.error("Cannot set the persistent state to %s.", suricatta.pstate[state] or "?")
        return false
    end
    M.device.pstate = state
    return true
end


--[[ Server communication ]]

local function api_url(path)
    return M.config.url .. path
end

local function auth_headers()
    return { ["Authorization"] = "Bearer " .. (M.device.token or "") }
end

--- Authenticate the device. Returns true if a token is available.
function M.authenticate()
    if M.device.token then
        return true
    end

    local request = { id_data = M.device.id_data, pubkey = M.device.pubkey }
    if M.config.tenant_token then
        request.tenant_token = M.config.tenant_token
    end
    local body = M.utils.json_encode(request)
    local signature, err = suricatta.crypto.sign(M.config.private_key, body)
    if not signature then
        suricatta.notify.error("Cannot sign the authentication request: %s", tostring(err))
        return false
    end

    local res, _, data = M.channel.main.put({
        url = api_url(M.API.auth),
        method = suricatta.channel.method.POST,
        format = suricatta.channel.content.RAW,
        content_type = "application/json",
        request_body = body,
        headers_to_send = { ["X-MEN-Signature"] = signature },
    })
    data = data or {}
    if res and data.http_response_code == 200 then
        M.device.token = trim(data.raw_reply)
        if M.device.token == "" then
            M.device.token = nil
            suricatta.notify.error("The server returned an empty token.")
            return false
        end
        if M.device.not_accepted then
            suricatta.notify.info("Device accepted by the server.")
        end
        M.device.not_accepted = false
        suricatta.notify.info("Authenticated on %s.", M.config.url)
        return true
    end
    if data.http_response_code == 401 then
        if not M.device.not_accepted then
            suricatta.notify.warn("Device not accepted by the server yet, identity %s.", M.device.id_data)
        end
        M.device.not_accepted = true
    else
        suricatta.notify.error("Authentication failed, HTTP %s.", tostring(data.http_response_code))
    end
    return false
end

--- Send a request with the token; authenticate again if it expired.
-- @param  op   "get" or "put"
-- @param  opt  channel options
-- @return result, data as returned by the channel
local function request(op, opt)
    if not M.authenticate() then
        return nil, { http_response_code = 401 }
    end
    for _ = 1, 2 do
        opt.headers_to_send = auth_headers()
        local res, _, data = M.channel.main[op](opt)
        data = data or {}
        if data.http_response_code ~= 401 then
            return res, data
        end
        suricatta.notify.debug("Token refused, authenticating again.")
        M.device.token = nil
        if not M.authenticate() then
            return nil, data
        end
    end
    return nil, { http_response_code = 401 }
end

--- Report the status of a deployment.
-- @return true, or false and the HTTP code (409: deployment aborted)
function M.send_status(id, status, substate)
    local body = { status = status }
    if substate then
        body.substate = substate
    end
    local _, data = request("put", {
        url = api_url(M.API.status:format(M.utils.url_encode(id))),
        method = suricatta.channel.method.PUT,
        format = suricatta.channel.content.NONE,
        content_type = "application/json",
        request_body = M.utils.json_encode(body),
        nocheckanswer = true,
    })
    local code = data.http_response_code
    if code == 204 or code == 200 then
        suricatta.notify.debug("Deployment %s: status %s sent.", id, status)
        return true
    end
    if code == 409 then
        suricatta.notify.warn("Deployment %s was aborted on the server.", id)
    else
        suricatta.notify.error("Cannot send status %s for deployment %s, HTTP %s.", status, id, tostring(code))
    end
    return false, code
end

--- Upload a log for a deployment.
function M.send_log(id, lines)
    local messages = {}
    local stamp = os.date("!%Y-%m-%dT%H:%M:%SZ")
    for _, line in ipairs(lines or {}) do
        messages[#messages + 1] = { timestamp = stamp, level = "ERROR", message = tostring(line) }
    end
    if #messages == 0 then
        return true
    end
    local _, data = request("put", {
        url = api_url(M.API.log:format(M.utils.url_encode(id))),
        method = suricatta.channel.method.PUT,
        format = suricatta.channel.content.NONE,
        content_type = "application/json",
        request_body = M.utils.json_encode({ messages = messages }),
        nocheckanswer = true,
    })
    return data.http_response_code == 204 or data.http_response_code == 200
end

--- Send the inventory.
function M.send_inventory()
    local attributes = {
        device_type = M.config.device_type,
        artifact_name = M.device.artifact_name or "unknown",
    }
    local version = suricatta.getversion()
    attributes.swupdate_version = string.format("%d.%d.%d", version.version or 0,
                                                version.patchlevel or 0, version.sublevel or 0)
    if M.config.inventory_script then
        for k, v in pairs(M.utils.run_kv(M.config.inventory_script) or {}) do
            attributes[k] = v
        end
    end

    local names = {}
    for k in pairs(attributes) do
        names[#names + 1] = k
    end
    table.sort(names)
    local list = {}
    for _, k in ipairs(names) do
        list[#list + 1] = { name = k, value = attributes[k] }
    end

    local _, data = request("put", {
        url = api_url(M.API.inventory),
        method = suricatta.channel.method.PATCH,
        format = suricatta.channel.content.NONE,
        content_type = "application/json",
        request_body = M.utils.json_encode(list),
        nocheckanswer = true,
    })
    if data.http_response_code == 200 or data.http_response_code == 204 then
        M.device.last_inventory = os.time()
        suricatta.notify.debug("Inventory sent.")
        return true
    end
    suricatta.notify.error("Cannot send the inventory, HTTP %s.", tostring(data.http_response_code))
    return false
end

--- Ask the server for the next deployment.
-- @return deployment Table, false if there is none, nil on error
function M.next_deployment()
    local res, data
    if not M.server_v1 then
        res, data = request("put", {
            url = api_url(M.API.next_v2),
            method = suricatta.channel.method.POST,
            format = suricatta.channel.content.JSON,
            content_type = "application/json",
            request_body = M.utils.json_encode({
                device_provides = {
                    device_type = M.config.device_type,
                    artifact_name = M.device.artifact_name,
                },
            }),
        })
        if data.http_response_code == 404 or data.http_response_code == 405 then
            -- Older server without the v2 API: use v1 from now on.
            suricatta.notify.info("Server without the v2 deployments API, using v1.")
            M.server_v1 = true
        end
    end
    if M.server_v1 then
        res, data = request("get", {
            url = api_url(M.API.next_v1) .. string.format("?artifact_name=%s&device_type=%s",
                M.utils.url_encode(M.device.artifact_name), M.utils.url_encode(M.config.device_type)),
            format = suricatta.channel.content.JSON,
        })
    end
    if data.http_response_code == 204 then
        return false
    end
    if not res or data.http_response_code ~= 200 then
        suricatta.notify.error("Cannot get the next deployment, HTTP %s.", tostring(data.http_response_code))
        return nil
    end

    local reply = data.json_reply or {}
    local artifact = reply.artifact or {}
    if type(reply.id) ~= "string" or type(artifact.source) ~= "table" or type(artifact.source.uri) ~= "string" then
        suricatta.notify.error("Invalid deployment from the server.")
        return nil
    end
    return {
        id = reply.id,
        artifact_name = artifact.artifact_name,
        uri = artifact.source.uri,
        device_types = artifact.device_types_compatible or {},
    }
end


--[[ Suricatta interface ]]

M.suricatta_funcs = {}

--- Report the result of an update after the reboot, if any.
-- @return true when there is nothing more to report
local function report_pending()
    local pending = M.pending_report
    if not pending then
        return true
    end
    local ok, code = M.send_status(pending.id, pending.status)
    if not ok and code ~= 409 and code ~= 404 then
        return false -- try again at the next poll
    end
    if pending.status == "failure" and pending.log then
        M.send_log(pending.id, pending.log)
    end
    M.pending_report = nil
    return true
end

--- Check a deployment installed before a reboot.
local function check_installed()
    local deployment = M.deployment
    if not deployment or not deployment.installed then
        return
    end
    local pstate = M.config.pstate or suricatta.pstate.get()
    M.config.pstate = nil
    if pstate == suricatta.pstate.INSTALLED then
        return
    end
    if pstate == suricatta.pstate.TESTING then
        suricatta.notify.info("Update %s confirmed.", tostring(deployment.artifact_name))
        save_artifact_name(deployment.artifact_name)
        M.pending_report = { id = deployment.id, status = "success" }
    else
        suricatta.notify.warn("Update %s not confirmed (state %s).", tostring(deployment.artifact_name),
                              suricatta.pstate[pstate] or tostring(pstate))
        M.pending_report = {
            id = deployment.id,
            status = "failure",
            log = { "Update was not confirmed after the reboot, state " .. (suricatta.pstate[pstate] or "?") },
        }
    end
    clear_deployment()
    M.deployment = nil
    save_pstate(suricatta.pstate.OK)
    M.device.last_inventory = nil -- send the new artifact name
end

--- Query the server for pending actions.
--
-- Lua counterpart of `server_op_res_t server_has_pending_action(int *action_id)`.
function M.suricatta_funcs.has_pending_action(action_id)
    check_installed()
    if M.deployment and M.deployment.installed then
        suricatta.notify.debug("Update installed, waiting for the reboot.")
        return action_id, suricatta.status.NO_UPDATE_AVAILABLE
    end
    if not M.authenticate() then
        return action_id, suricatta.status.NO_UPDATE_AVAILABLE
    end
    if not report_pending() then
        return action_id, suricatta.status.NO_UPDATE_AVAILABLE
    end
    if not M.device.last_inventory or os.time() - M.device.last_inventory >= M.config.inventory_interval then
        M.send_inventory()
    end

    local deployment = M.next_deployment()
    if not deployment then
        return action_id, suricatta.status.NO_UPDATE_AVAILABLE
    end

    if deployment.artifact_name and deployment.artifact_name == M.device.artifact_name then
        suricatta.notify.info("Artifact %s is already installed.", deployment.artifact_name)
        M.send_status(deployment.id, "already-installed")
        return action_id, suricatta.status.NO_UPDATE_AVAILABLE
    end
    local compatible = false
    for _, t in ipairs(deployment.device_types) do
        if t == M.config.device_type then
            compatible = true
        end
    end
    if not compatible then
        suricatta.notify.error("Deployment %s is not for device type %s.", deployment.id, M.config.device_type)
        M.send_status(deployment.id, "failure")
        M.send_log(deployment.id, { "Artifact is not compatible with device type " .. M.config.device_type })
        return action_id, suricatta.status.NO_UPDATE_AVAILABLE
    end

    suricatta.notify.info("Deployment %s: artifact %s.", deployment.id, tostring(deployment.artifact_name))
    M.deployment = deployment
    return action_id, suricatta.status.UPDATE_AVAILABLE
end
suricatta.server.register(M.suricatta_funcs.has_pending_action, suricatta.server.HAS_PENDING_ACTION)

--- Check during the download whether the deployment was aborted.
function M.suricatta_funcs.check_cancel()
    local deployment = M.deployment
    if not deployment then
        return suricatta.status.OK
    end
    local now = os.time()
    if deployment.last_check and now - deployment.last_check < M.config.abort_check_interval then
        return suricatta.status.OK
    end
    deployment.last_check = now
    local ok, code = M.send_status(deployment.id, "downloading")
    if not ok and code == 409 then
        return suricatta.status.UPDATE_CANCELED
    end
    return suricatta.status.OK
end
suricatta.server.register(M.suricatta_funcs.check_cancel, suricatta.server.CALLBACK_CHECK_CANCEL)

--- Install the deployment found by has_pending_action().
--
-- Lua counterpart of `server_op_res_t server_install_update(void)`.
function M.suricatta_funcs.install_update()
    local deployment = M.deployment
    if not deployment then
        return suricatta.status.EERR
    end

    if not M.send_status(deployment.id, "downloading") then
        M.deployment = nil
        return suricatta.status.EERR
    end
    deployment.last_check = os.time()

    -- The artifact is stored elsewhere: no token for it.
    local res, _, errors, response = suricatta.install({
        channel = M.channel.download,
        url = deployment.uri,
        drain_messages = false,
        unwrap = {
            format = "mender",
            payload_type = M.config.payload_type,
            device_type = M.config.device_type,
        },
    })

    if not res then
        suricatta.notify.error("Deployment %s failed.", deployment.id)
        local log = {}
        for _, line in ipairs(errors or {}) do
            log[#log + 1] = line
        end
        if #log == 0 then
            log[1] = "Installation failed"
        end
        M.send_status(deployment.id, "failure")
        M.send_log(deployment.id, log)
        M.deployment = nil
        return suricatta.status.EERR
    end

    deployment.artifact_name = (response or {}).artifact_name or deployment.artifact_name
    suricatta.notify.info("Deployment %s: artifact %s installed.", deployment.id, tostring(deployment.artifact_name))

    if M.config.dry_run then
        M.send_status(deployment.id, "success")
        M.deployment = nil
        return suricatta.status.OK
    end

    if not save_deployment(deployment) then
        clear_deployment()
        suricatta.notify.error("Cannot store the deployment.")
        M.send_status(deployment.id, "failure")
        M.send_log(deployment.id, { "Cannot store the deployment on the device" })
        M.deployment = nil
        return suricatta.status.EERR
    end
    if suricatta.pstate.get() ~= suricatta.pstate.INSTALLED then
        if not save_pstate(suricatta.pstate.IN_PROGRESS) or not save_pstate(suricatta.pstate.INSTALLED) then
            clear_deployment()
            M.send_status(deployment.id, "failure")
            M.deployment = nil
            return suricatta.status.EERR
        end
    end
    deployment.installed = true
    M.send_status(deployment.id, "rebooting")
    return suricatta.status.OK
end
suricatta.server.register(M.suricatta_funcs.install_update, suricatta.server.INSTALL_UPDATE)

--- Lua counterpart of `unsigned int server_get_polling_interval(void)`.
function M.suricatta_funcs.get_polling_interval()
    return M.polldelay
end
suricatta.server.register(M.suricatta_funcs.get_polling_interval, suricatta.server.GET_POLLING_INTERVAL)

--- Lua counterpart of `server_op_res_t server_send_target_data(void)`.
function M.suricatta_funcs.send_target_data()
    if M.send_inventory() then
        return suricatta.status.OK
    end
    return suricatta.status.EERR
end
suricatta.server.register(M.suricatta_funcs.send_target_data, suricatta.server.SEND_TARGET_DATA)

--- Lua counterpart of `server_op_res_t server_ipc(ipc_message *msg)`.
function M.suricatta_funcs.ipc(message)
    message = message or {}
    if message.cmd == message.commands.CONFIG and message.json and message.json.polling then
        M.polldelay = tonumber(message.json.polling) or M.polldelay
        return '{ "reply": "applied" }', suricatta.status.OK
    end
    return '{ "request": "unknown" }', suricatta.status.EBADMSG
end
suricatta.server.register(M.suricatta_funcs.ipc, suricatta.server.IPC)

--- Lua counterpart of `void server_print_help(void)`.
function M.suricatta_funcs.print_help(defaults)
    defaults = defaults or {}
    local stdout = io.output()
    stdout:write("\t  -u, --url <URL>           * Mender Server URL, e.g., https://hosted.mender.io\n")
    stdout:write("\t  -D, --device_type <type>  * Device type\n")
    stdout:write("\t  -T, --tenant_token <tok>  Tenant token\n")
    stdout:write(string.format("\t  -k, --private_key <file>  Device key, created if missing (default: %s)\n",
                               M.defaults.private_key))
    stdout:write(string.format("\t  -p, --polldelay <s>       Polling interval (default: %ss)\n",
                               tostring(defaults.polldelay or M.polldelay)))
    stdout:write("\t  -c, --confirm <ok|failed> Confirm the installed update\n")
    stdout:write("\t  -x, --nocheckcert         Do not verify the server certificate\n")
    stdout:write("\t  -v                        Verbose channel messages\n")
    stdout:write("\tConfiguration file [suricatta] section, besides the channel options:\n")
    stdout:write("\t  url, device_type, tenant_token, private_key, key_type (ed25519, ec, rsa),\n")
    stdout:write("\t  namespace, artifact_name, id, identity_script, inventory_script,\n")
    stdout:write("\t  inventory_interval, abort_check_interval, payload_type\n")
    return suricatta.status.OK
end
suricatta.server.register(M.suricatta_funcs.print_help, suricatta.server.PRINT_HELP)

--- Identity of the device, JSON string.
local function get_identity()
    local identity
    if M.config.identity_script then
        identity = M.utils.run_kv(M.config.identity_script)
        if not identity or next(identity) == nil then
            suricatta.notify.error("Identity script %s returned nothing.", M.config.identity_script)
            return nil
        end
    elseif M.config.id then
        identity = { id = M.config.id }
    else
        -- As the default identity of Mender: the MAC address
        local p = io.popen("cat /sys/class/net/*/address 2>/dev/null")
        local macs = p and p:read("*a") or ""
        if p then
            p:close()
        end
        for mac in macs:gmatch("%S+") do
            if mac ~= "00:00:00:00:00:00" then
                identity = { mac = mac }
                break
            end
        end
        if not identity then
            suricatta.notify.error("No identity: set id or identity_script.")
            return nil
        end
    end
    return M.utils.json_encode(identity)
end

local function parse_args(configuration, argv)
    local opts = {
        ["-u"] = "url", ["--url"] = "url",
        ["-D"] = "device_type", ["--device_type"] = "device_type",
        ["-T"] = "tenant_token", ["--tenant_token"] = "tenant_token",
        ["-k"] = "private_key", ["--private_key"] = "private_key",
        ["-p"] = "polldelay", ["--polldelay"] = "polldelay",
        ["-c"] = "confirm", ["--confirm"] = "confirm",
    }
    local i = 1
    while i <= #argv do
        local a = argv[i]
        if opts[a] then
            if argv[i + 1] == nil then
                io.stderr:write(("ERROR: Missing argument for %s.\n"):format(a))
                return false
            end
            configuration[opts[a]] = argv[i + 1]
            i = i + 1
        elseif a == "-x" or a == "--nocheckcert" then
            configuration.strictssl = false
        elseif a == "-v" then
            configuration.debug = true
        end
        i = i + 1
    end
    return true
end

--- Start the Suricatta server.
--
-- Lua counterpart of `server_op_res_t server_start(char *fname, int argc, char *argv[])`.
function M.suricatta_funcs.server_start(defaults, argv, fconfig)
    local configuration = {}
    for k, v in pairs(defaults or {}) do
        configuration[k] = v
    end
    for k, v in pairs(fconfig or {}) do
        configuration[k] = v
    end
    if not parse_args(configuration, argv or {}) then
        return suricatta.status.EINIT
    end

    -- Module settings, the rest are channel options.
    M.config = {}
    for k, v in pairs(M.defaults) do
        M.config[k] = v
    end
    for _, k in ipairs({ "url", "device_type", "tenant_token", "private_key", "key_type", "namespace",
                         "artifact_name", "id", "identity_script", "inventory_script",
                         "inventory_interval", "abort_check_interval", "payload_type", "confirm" }) do
        if configuration[k] ~= nil then
            M.config[k] = configuration[k]
        end
        configuration[k] = nil
    end
    M.config.inventory_interval = tonumber(M.config.inventory_interval) or M.defaults.inventory_interval
    M.config.abort_check_interval = tonumber(M.config.abort_check_interval) or M.defaults.abort_check_interval
    M.config.dry_run = configuration.dry_run
    M.polldelay = tonumber(configuration.polldelay) or M.polldelay
    configuration.polldelay = nil

    if type(M.config.url) ~= "string" or M.config.url == "" then
        suricatta.notify.error("Mandatory parameter missing: url")
        return suricatta.status.EINIT
    end
    M.config.url = M.config.url:gsub("/+$", "")
    if type(M.config.device_type) ~= "string" or M.config.device_type == "" then
        suricatta.notify.error("Mandatory parameter missing: device_type")
        return suricatta.status.EINIT
    end
    if M.config.confirm then
        local c = tostring(M.config.confirm):lower()
        if c == "ok" then
            M.config.pstate = suricatta.pstate.TESTING
        elseif c == "failed" then
            M.config.pstate = suricatta.pstate.FAILED
        else
            suricatta.notify.error("Invalid confirm value %s, use ok or failed.", c)
            return suricatta.status.EINIT
        end
    end
    if not suricatta.crypto then
        suricatta.notify.error("Mender needs suricatta.crypto (SWUpdate built with OpenSSL).")
        return suricatta.status.EINIT
    end

    -- Device key
    if not M.utils.file_exists(M.config.private_key) then
        suricatta.notify.info("Creating the device key %s (%s).", M.config.private_key, M.config.key_type)
        local ok, err = suricatta.crypto.genkey(M.config.private_key, M.config.key_type)
        if not ok then
            suricatta.notify.error("Cannot create the device key: %s", tostring(err))
            return suricatta.status.EINIT
        end
    end
    local pubkey, err = suricatta.crypto.pubkey(M.config.private_key)
    if not pubkey then
        suricatta.notify.error("Cannot read the device key: %s", tostring(err))
        return suricatta.status.EINIT
    end
    M.device.pubkey = pubkey
    M.device.id_data = get_identity()
    if not M.device.id_data then
        return suricatta.status.EINIT
    end
    M.device.token = nil
    M.device.last_inventory = nil
    M.server_v1 = false
    if not M.config.namespace and suricatta.bootloader.is(suricatta.bootloader.bootloaders.NONE) then
        suricatta.notify.warn("No bootloader and no namespace: the state is lost at restart.")
    end
    M.device.artifact_name = load_artifact_name()
    if not M.device.artifact_name then
        suricatta.notify.error("No artifact name stored: set artifact_name for the first start.")
        return suricatta.status.EINIT
    end

    -- An update installed before the restart is checked at the first poll.
    M.pending_report = nil
    M.deployment = load_deployment()
    if M.deployment then
        M.deployment.installed = true
        suricatta.notify.info("Deployment %s installed, checking its state.", M.deployment.id)
    end

    local res
    res, M.channel.main = suricatta.channel.open(configuration)
    if not res then
        suricatta.notify.error("Cannot open the channel.")
        return suricatta.status.EINIT
    end
    res, M.channel.download = suricatta.channel.open(configuration)
    if not res then
        suricatta.notify.error("Cannot open the download channel.")
        M.channel.main.close()
        return suricatta.status.EINIT
    end

    suricatta.notify.info("Mender: %s, device type %s, artifact %s.", M.config.url, M.config.device_type,
                          M.device.artifact_name)
    return suricatta.status.OK
end
suricatta.server.register(M.suricatta_funcs.server_start, suricatta.server.SERVER_START)

--- Lua counterpart of `server_op_res_t server_stop(void)`.
function M.suricatta_funcs.server_stop()
    for name, chan in pairs(M.channel) do
        chan.close()
        M.channel[name] = nil
    end
    M.device.token = nil
    return suricatta.status.OK
end
suricatta.server.register(M.suricatta_funcs.server_stop, suricatta.server.SERVER_STOP)

return M
