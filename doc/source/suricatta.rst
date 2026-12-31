.. SPDX-FileCopyrightText: 2013-2021 Stefano Babic <stefano.babic@swupdate.org>
.. SPDX-License-Identifier: GPL-2.0-only

=====================
Suricatta daemon mode
=====================

Introduction
------------

Suricatta is -- like mongoose -- a daemon mode of SWUpdate, hence the
name suricatta (engl. meerkat) as it belongs to the mongoose family.

Suricatta regularly polls a remote server for updates, downloads, and
installs them. Thereafter, it reboots the system and reports the update
status to the server, based on an update state variable currently stored
in bootloader's environment ensuring persistent storage across reboots. Some
U-Boot script logics or U-Boot's ``bootcount`` feature may be utilized
to alter this update state variable, e.g., by setting it to reflect
failure in case booting the newly flashed root file system has failed
and a switchback had to be performed.

Suricatta is designed to be extensible in terms of the servers supported
as described in Section `The Suricatta Interface`_. Currently,
support for the `hawkBit`_ server is implemented via the `hawkBit Direct
Device Integration API`_ alongside a simple general purpose HTTP server and
the OTA updates of ThingsBoard.
The support for suricatta modules written in Lua is not a particular server
support implementation but rather an option for writing such in Lua instead
of C.

.. _hawkBit Direct Device Integration API:  http://sp.apps.bosch-iot-cloud.com/documentation/developerguide/apispecifications/directdeviceintegrationapi.html
.. _hawkBit:  https://projects.eclipse.org/projects/iot.hawkbit


Running suricatta
-----------------

After having configured and compiled SWUpdate with enabled suricatta
support for hawkBit,

.. code::

  ./swupdate --help

lists the mandatory and optional arguments to be provided to suricatta
when using hawkBit as server. As an example,

.. code:: bash

    ./swupdate -l 5 -u '-t default -u http://10.0.0.2:8080 -i 25'

runs SWUpdate in suricatta daemon mode with log-level ``TRACE``, polling
a hawkBit instance at ``http://10.0.0.2:8080`` with tenant ``default``
and device ID ``25``.

If multiple server support is compiled in, the ``-S`` / ``--server``
option or a ``server`` entry in the configuration file's ``[suricatta]``
section selects the one to use at run-time. For convenience, when having
support for just one server compiled-in, this is chosen automatically.


Note that on startup when having installed an update, suricatta
tries to report the update status to its upstream server, e.g.,
hawkBit, prior to entering the main loop awaiting further updates.
If this initial report fails, e.g., because of a not (yet) configured
network or a currently unavailable hawkBit server, SWUpdate may exit
with an according error code. This behavior allows one to, for example,
try several upstream servers sequentially.
If suricatta should keep retrying until the update status is reported
to its upstream server irrespective of the error conditions, this has
to be realized externally in terms of restarting SWUpdate on exit.


After an update has been performed, an agent listening on the progress
interface may execute post-update actions, e.g., a reboot, on receiving
``DONE``. 
Additionally, a post-update command specified in the configuration file or
given by the ``-p`` command line option can be executed.

Note that at least a restart of SWUpdate has to be performed as post-update
action since only then suricatta tries to report the update status to its
upstream server. Otherwise, succinct update actions announced by the
upstream server are skipped with an according message until a restart of
SWUpdate has happened in order to not install the same update again.


The Suricatta Interface
-----------------------

Support for servers other than hawkBit or the general purpose HTTP server can be
realized by implementing the "interfaces" described in ``include/channel.h`` and
``include/suricatta/server.h``, the latter either in C or in Lua.
The channel interface abstracts a particular connection to the server, e.g.,
HTTP-based in case of hawkBit. The server interface defines the logics to poll
and install updates. See ``corelib/channel_curl.c`` / ``include/channel_curl.h``
and ``suricatta/server_hawkbit.{c,h}`` for an example implementation in C targeted
towards hawkBit.

``include/channel.h`` describes the functionality a channel
has to implement:

.. code:: c

    typedef struct channel channel_t;
    struct channel {
        ...
    };

    channel_t *channel_new(void);

which sets up and returns a ``channel_t`` struct with pointers to
functions for opening, closing, fetching, and sending data over
the channel.

``include/suricatta/server.h`` describes the functionality a server has
to implement:

.. code:: c

    typedef struct {
        server_op_res_t has_pending_action(int *action_id);
        server_op_res_t install_update(void);
        server_op_res_t send_target_data(void);
        unsigned int get_polling_interval(void);
        server_op_res_t start(const char *cfgfname, int argc, char *argv[]);
        server_op_res_t stop(void);
        server_op_res_t ipc(int fd);
        void (*help)(void);
    } server_t;

These functions constituting a particular suricatta server implementation
have to be registered for being selectable at run-time by calling
``register_server()`` (see ``include/suricatta/server.h``) with
a name and a ``server_t`` struct pointer implemented in a
``__attribute__((constructor))`` marked function, see
``suricatta/server_hawkbit.c`` as example.

The type ``server_op_res_t`` is defined in ``include/suricatta/suricatta.h``.
It represents the valid function return codes for a server's implementation.

In addition to implementing the particular channel and server, the
``suricatta/Kconfig`` file has to be adapted to include a new option
so that the new implementation becomes selectable in SWUpdate's
configuration. In the simplest case, adding an option like the following
one for hawkBit into the ``menu "Server"`` section is sufficient.

.. code:: bash

    config SURICATTA_HAWKBIT
        bool "hawkBit support"
        default y
        select JSON
        help
          Support for hawkBit server.
          https://projects.eclipse.org/projects/iot.hawkbit

Having included the new server implementation into the configuration,
edit ``suricatta/Makefile`` to specify the implementation's linkage into
the SWUpdate binary, e.g., for the hawkBit example implementation, the
following lines add ``server_hawkbit.o`` to the resulting SWUpdate binary
if ``SURICATTA_HAWKBIT`` was selected while configuring SWUpdate.

.. code:: bash

    ifneq ($(CONFIG_SURICATTA_HAWKBIT),)
    obj-$(CONFIG_SURICATTA) += server_hawkbit.o
    endif


Support for wfx
---------------

The `wfx`_ server is supported by the Lua Suricatta module
``suricatta/server_wfx.lua`` (cf. Section `Support for Suricatta Modules in Lua`_).
Specifically, it implements a binding to the `Device Artifact Update`_ (DAU) workflow
family.

If enabled via ``CONFIG_SURICATTA_WFX``, the wfx Lua Suricatta module is embedded
into the SWUpdate binary so that no extra deployment steps are required. Note that
this is purely a convenience shortcut for the installation of a Lua Suricatta module
as described in `Support for Suricatta Modules in Lua`_.

.. _wfx:  https://github.com/siemens/wfx
.. _Device Artifact Update:  https://github.com/siemens/wfx/tree/main/workflow/dau


Job Definition
..............

As being a general purpose workflow executor, wfx doesn't impose a particular job
definition nor schema, except that it's in JSON format. Instead, the job definition
is a contract between the operator creating jobs, each possibly following a different
workflow, and the client(s) executing those jobs in lock-step with the wfx.

The wfx Lua Suricatta module understands job definitions as in the following
example (see ``job.definition.json_schema`` in ``suricatta/server_wfx.lua``):

.. code:: json

    {
        "version": "1.0",
        "type": ["firmware", "dummy"],
        "artifacts": [
            {
                "name": "Example Device Firmware Artifact",
                "version": "1.1",
                "uri": "http://localhost:8080/download/example_artifact.swu"
            }
        ]
    }

The ``type`` list field allows to label update jobs. Labels are sent ``:``-concatenated
to the progress interface on `Update Activation`_. Each label may only contain characters
of the POSIX Portable Filename Character Set (``A-Z``, ``a-z``, ``0-9``, ``.``, ``_``,
``-``), a job definition with other characters is rejected. The only predefined label ``firmware``
instructs the wfx Lua Suricatta module to record an installed update to the bootloader
environment (see :doc:`bootloader_interface`).
Within the artifacts list, only the ``uri`` field is strictly required for each artifact
while the fields ``name`` and ``version`` are used for informational purposes, if provided.
Further fields, including top-level fields, are ignored on purpose and may be freely used,
e.g., to enrich the job definition with metadata for update management.

Since wfx is not concerned with the job definition except for conveying it to the
client (i.e. SWUpdate), it can be adapted to specific needs by feeding a different
job definition into the wfx on job creation and adapting the verification and job
handling methods in the wfx Lua Suricatta module's ``job.definition = {...}`` Table.


Workflows
.........

The two Device Artifact Update (DAU) workflows `wfx.workflow.dau.direct`_ and
`wfx.workflow.dau.phased`_ are supported by the wfx Lua Suricatta module.
Hint: Use wfx's ``wfx-viewer`` command line tool to visualize the  YAML
workflows in SVG or PlantUML format.


For each transition in a workflow for which the ``eligible`` field contains
``CLIENT``, e.g.,

.. code:: yaml

    transitions:
      - from: <FROM_STATE>
        to: <TO_STATE>
        eligible: CLIENT

there has to be a matching transition execution function defined in the wfx Lua
Suricatta module. It executes the client actions to go from state ``<FROM_STATE>``
to state ``<TO_STATE>`` and finally sends the new job status to the wfx, updating it:

.. code:: lua

    job.workflow.dispatch:set(
        "<FROM_STATE>",
        "<TO_STATE>",
        --- @param  self  job.workflow.transition
        --- @param  job   job
        --- @return transition.result
        function(self, job)
            if not job.status
                :set({
                    state = self.to.name, -- resolves to `<TO_STATE>`
                    message = ("[%s] <TO_STATE> reached"):format(self.to.name),
                    progress = 100,
                })
                :send() then
                -- Do not try to execute further transitions, yield to wfx.
                return transition.result.FAIL_YIELD
            end
            return transition.result.COMPLETED
        end
    )

See ``suricatta/server_wfx.lua`` for examples of such transition execution functions.


New or adapted workflows are supported by appropriately defining/modifying the
transition execution functions in ``suricatta/server_wfx.lua`` -- or taking it as
inspiration and creating a new wfx Lua Suricatta module as described in `Support
for Suricatta Modules in Lua`_.

.. _wfx.workflow.dau.phased:  https://github.com/siemens/wfx/blob/main/workflow/dau/wfx.workflow.dau.phased.yml
.. _wfx.workflow.dau.direct:  https://github.com/siemens/wfx/blob/main/workflow/dau/wfx.workflow.dau.direct.yml


Update Activation
.................

The Device Artifact Update (DAU) workflows offer a dedicated activation step in
the update steps sequence to decouple artifact installation and activation times
so to not, e.g., upon a power-cut, prematurely test-boot into the new firmware
after installation until the activation is actually due.

When the activation step is executed, the wfx Lua Suricatta module sends a progress
message (see :doc:`progress`) upon which a progress client executes or schedules
activation measures. For example, the following JSON is sent as the progress
message's ``.info`` field on activation of the `Job Definition`_ example given above:

.. code:: json

    {
        "state": "ACTIVATING",
        "progress": 100,
        "message": "firmware:dummy"
    }

The progress message's ``.status`` is ``PROGRESS``, see ``tools/swupdate-progress.c``
for details on how a progress client can be implemented.

**Note:** The activation message may be sent multiple times if the update activation
is pending, namely on each wfx poll operation and if a new update job is enqueued
while the current one is not activated.

Because of the (predefined) ``firmware`` label present, the progress client should
initiate or schedule a reboot of the device in order to test-boot the new firmware.
Also because of the ``firmware`` label present, the wfx Lua Suricatta module records
the installed update to the bootloader environment. If this label was missing, no such
recording would've been made which is suitable for, e.g., configuration or
application updates.

In order for the this mechanism to work, SWUpdate must not record the update to the
bootloader environment after it has installed it or, in case of configuration or
application updates, must not touch the bootloader environment at all (see the
Sections `Update Transaction and Status Marker` and `bootloader` in
:doc:`sw-description`).

Hence, for firmware updates requiring a test-boot into the new firmware, the
following properties should be set in the ``.swu`` file's ``sw-description``:

.. code::

    software =
    {
        bootloader_transaction_marker = true;
        bootloader_state_marker = false;
        ...

For configuration or application updates, the following properties apply:

.. code::

    software =
    {
        bootloader_transaction_marker = false;
        bootloader_state_marker = false;
        ...


Support for Mender
------------------

The `Mender`_ Server is supported by the Lua Suricatta module
``suricatta/server_mender.lua`` (cf. Section `Support for Suricatta Modules in Lua`_),
using the Mender device API. If enabled via ``CONFIG_SURICATTA_MENDER``, the
module is embedded into the SWUpdate binary. It needs OpenSSL.

A Mender Server delivers updates as Mender Artifacts. The SWU is put into an
artifact as payload of type ``swu`` with `SWUGenerator`_, after the SWU has
been created and signed:

.. code::

    swugenerator -o update.mender mender -i update.swu \
        -N release-2 -D <device type>

The artifact name defaults to the ``version`` in ``sw-description``, and ``-D``
can be repeated for more device types. Mender's own tool does the same:

.. code::

    mender-artifact write module-image -T swu -f update.swu \
        -n release-2 -t <device type> -o update.mender

.. _SWUGenerator:  https://github.com/sbabic/swugenerator

The artifact is not stored on the device: the SWU is taken out of it while it
is downloaded, and installed as it streams. The checksums of the artifact's
manifest are verified, and the end of the SWU reaches the installer only if the
whole artifact is valid. ``manifest.sig`` is not verified, the SWU has its own
signature. Mender state scripts are ignored, and artifacts with more than one
payload or augmented artifacts are refused.

The module does the following:

- It authenticates the device with a request signed by the device key. The key
  is created at the first start. Until the device is accepted on the server,
  the requests are refused and the module tries again at every poll.
- It sends the inventory: device type, artifact name, SWUpdate version and the
  output of an optional inventory script.
- It polls for deployments, checks the device type and installs the update,
  reporting ``downloading`` and then ``rebooting``. A deployment aborted on the
  server stops the download. An artifact that is already installed is
  reported as ``already-installed``.
- After an installation, the persistent state is ``INSTALLED`` and the module
  waits. The new system confirms the update with the state ``TESTING``
  (``-c ok``), or rejects it with ``FAILED`` (``-c failed``); the module then
  reports ``success`` or ``failure`` and stores the new artifact name.

The module keeps its state in variables, not in files: the name of the installed
artifact (``mender_artifact_name``) and the deployment waiting for confirmation
(``mender_deployment``, ``mender_deployment_artifact``). With ``namespace`` set,
they are SWUpdate variables in that namespace of the libubootenv configuration
(see ``fwenv-config-location`` in the ``globals`` section); otherwise they are in
the bootloader environment.

The configuration is read from the ``suricatta`` section of the configuration file:

.. code::

    suricatta :
    {
        url = "https://hosted.mender.io";
        device_type = "board";
        tenant_token = "...";
        artifact_name = "release-1";
        polldelay = 1800;
    };

+----------------------+-------------------------------------------------------+
| Setting              | Meaning                                               |
+======================+=======================================================+
| url                  | Mender Server URL (mandatory)                         |
+----------------------+-------------------------------------------------------+
| device_type          | device type (mandatory)                               |
+----------------------+-------------------------------------------------------+
| tenant_token         | tenant token, for hosted Mender                       |
+----------------------+-------------------------------------------------------+
| private_key          | device key, created if missing                        |
|                      | (default ``/var/lib/swupdate/mender-key.pem``)        |
+----------------------+-------------------------------------------------------+
| key_type             | type of a new key: ``ed25519`` (default), ``ec`` or   |
|                      | ``rsa``                                               |
+----------------------+-------------------------------------------------------+
| namespace            | libubootenv namespace for the state; if not set, the  |
|                      | bootloader environment is used                        |
+----------------------+-------------------------------------------------------+
| artifact_name        | name of the installed artifact, used until a name is  |
|                      | stored by an update                                   |
+----------------------+-------------------------------------------------------+
| identity_script      | program printing the identity as ``key=value`` lines, |
|                      | as ``mender-device-identity``                         |
+----------------------+-------------------------------------------------------+
| id                   | identity ``{"id": <id>}`` if there is no script;      |
|                      | without both, the MAC address is used                 |
+----------------------+-------------------------------------------------------+
| inventory_script     | program printing more inventory as ``key=value``      |
+----------------------+-------------------------------------------------------+
| inventory_interval   | seconds between inventory updates (default 28800)     |
+----------------------+-------------------------------------------------------+
| abort_check_interval | seconds between checks for an abort while downloading |
|                      | (default 30)                                          |
+----------------------+-------------------------------------------------------+
| payload_type         | payload type of the artifact (default ``swu``)        |
+----------------------+-------------------------------------------------------+

The channel settings (``cafile``, ``sslkey``, ``retries``, ...) apply as for the
other modules. The artifact is downloaded without the device token, as the
server hands out a link to the storage.

To try the module without a Mender Server, ``examples/suricatta/server_mender.py``
is a mock of the device API. It accepts the device, verifies its signed requests,
offers one deployment and logs what the device reports. It deploys a Mender
Artifact, or wraps a SWU into one:

.. code::

    ./examples/suricatta/server_mender.py --swu update.swu --name release-2 \
        --device-type board

.. _Mender:  https://mender.io


Support for general purpose HTTP server
---------------------------------------

This is a very simple backend that uses standard HTTP response codes to signal if
an update is available. There are closed source backends implementing this interface,
but because the interface is very simple interface, this server type is also suitable
for implementing an own backend server. For inspiration, there's a simple (mock)
server implementation available in ``examples/suricatta/server_general.py``.

The API consists of a GET with Query parameters to inform the server about the installed version.
The query string has the format:

::

        http(s)://<base URL>?param1=val1&param2=value2...

As examples for parameters, the device can send its serial number, MAC address and the running version of the software.
It is duty of the backend to interpret this - SWUpdate just takes them from the "identify" section of
the configuration file and encodes the URL.

The server answers with the following return codes:

+-----------+-------------+------------------------------------------------------------+
| HTTP Code | Text        | Description                                                |
+===========+=============+============================================================+
|    302    | Found       | A new software is available at URL in the Location header  |
+-----------+-------------+------------------------------------------------------------+
|    400    | Bad Request | Some query parameters are missing or in wrong format       |
+-----------+-------------+------------------------------------------------------------+
|    403    | Forbidden   | Client certificate not valid                               |
+-----------+-------------+------------------------------------------------------------+
|    404    | Not found   | No update is available for this device                     |
+-----------+-------------+------------------------------------------------------------+
|    503    | Unavailable | An update is available but server can't handle another     |
|           |             | update process now.                                        |
+-----------+-------------+------------------------------------------------------------+

Server's answer can contain the following headers:

+---------------+--------+------------------------------------------------------------+
| Header's name | Codes  | Description                                                |
+===============+========+============================================================+
| Retry-after   |   503  | Contains a number which tells the device how long to wait  |
|               |        | until ask the next time for updates. (Seconds)             |
+---------------+--------+------------------------------------------------------------+
| Content-MD5   |   302  | Contains the checksum of the update file which is available|
|               |        | under the url of location header                           |
+---------------+--------+------------------------------------------------------------+
| Location      |   302  | URL where the update file can be downloaded.               |
+---------------+--------+------------------------------------------------------------+

The device can send logging data to the server. Any information is transmitted in a HTTP
PUT request with the data as plain string in the message body. The Content-Type Header
need to be set to text/plain.

The URL for the logging can be set as separate URL in the configuration file or via
--logurl command line parameter:

The device sends data in a CSV format (Comma Separated Values). The format is:

::

        value1,value2,...

The format can be specified in the configuration file. A *format* For each *event* can be set.
The supported events are:

+---------------+------------------------------------------------------------+
| Event         | Description                                                |
+===============+========+===================================================+
| check         | dummy. It could send an event each time the server is      |
|               | polled.                                                    |
+---------------+------------------------------------------------------------+
| started       | A new software is found and SWUpdate starts to install it  |
+---------------+------------------------------------------------------------+
| success       | A new software was successfully installed                  |
+---------------+------------------------------------------------------------+
| fail          | Failure by installing the new software                     |
+---------------+------------------------------------------------------------+

The `general server` has its own section inside the configuration file. All channel-specific options (SSL, proxy, rate limiting, and custom headers) are supported. As an example:

::

        gservice =
        {
	        url 		= ....;
	        logurl		= ;
	        polldelay	= 30;
	        nocheckcert	= false;
	        retry		= 3;
	        retrywait	= 10;
	        max-download-speed = "512k";
	        /*
	        cafile		= "/etc/ssl/cafile";
	        sslkey		= "/etc/ssl/sslkey";
	        sslcert		= "/etc/ssl/sslcert";
	        */
	        logevent : (
		        {event = "check"; format="#2,date,fw,hw,sp"},
		        {event = "started"; format="#12,date,fw,hw,sp"},
		        {event = "success"; format="#13,date,fw,hw,sp"},
		        {event = "fail"; format="#14,date,fw,hw,sp"}
	        );
        }

The available configuration options for the ``gservice`` section are:

+----------------------------+---------+-------------------------------------------------------------+
| Parameter                  | Type    | Description                                                 |
+============================+=========+=============================================================+
| ``url``                    | string  | URL of the general suricatta server.                        |
+----------------------------+---------+-------------------------------------------------------------+
| ``logurl``                 | string  | URL where log/progress events are sent (via PUT).           |
+----------------------------+---------+-------------------------------------------------------------+
| ``polldelay``              | integer | Polling cycle in seconds.                                   |
+----------------------------+---------+-------------------------------------------------------------+
| ``retry``                  | integer | Number of retries to connect to the server.                 |
+----------------------------+---------+-------------------------------------------------------------+
| ``retrywait``              | integer | Time in seconds to wait between connection retries.         |
+----------------------------+---------+-------------------------------------------------------------+
| ``nocheckcert``            | boolean | Skip SSL certificate validation if set to true.             |
+----------------------------+---------+-------------------------------------------------------------+
| ``cafile``                 | string  | Path to the Certificate Authority (PEM) bundle file.        |
+----------------------------+---------+-------------------------------------------------------------+
| ``sslkey``                 | string  | Path of the private key file for SSL connection.            |
+----------------------------+---------+-------------------------------------------------------------+
| ``sslcert``                | string  | Path of the certificate file for SSL connection.            |
+----------------------------+---------+-------------------------------------------------------------+
| ``sslkeypassword``         | string  | Password for the SSL private key.                           |
+----------------------------+---------+-------------------------------------------------------------+
| ``ciphers``                | string  | Allowed ciphers suite list in CURL format.                  |
+----------------------------+---------+-------------------------------------------------------------+
| ``tls_group``              | string  | Allowed TLS key exchange groups, colon separated. The       |
|                            |         | handshake fails if the server supports none of them.        |
+----------------------------+---------+-------------------------------------------------------------+
| ``pinnedpubkey``           | string  | Public key the server must have, in the format of CURL:     |
|                            |         | ``sha256//`` and the SHA-256 of the key in base64, several  |
|                            |         | separated by ``;``. It is checked in addition to the        |
|                            |         | certificate, and also with ``nocheckcert``.                 |
+----------------------------+---------+-------------------------------------------------------------+
| ``proxy``                  | string  | HTTP proxy address to reach the server.                     |
+----------------------------+---------+-------------------------------------------------------------+
| ``interface``              | string  | Network interface or IP address to bind communication to.   |
+----------------------------+---------+-------------------------------------------------------------+
| ``max-download-speed``     | string  | Maximum download speed limit (e.g., "512k", "1M").          |
+----------------------------+---------+-------------------------------------------------------------+
| ``api_key_header``         | string  | HTTP custom header name used for API Key authentication.    |
+----------------------------+---------+-------------------------------------------------------------+
| ``api_key``                | string  | Custom API Key authentication value.                        |
+----------------------------+---------+-------------------------------------------------------------+
| ``logevent``               | array   | Array of tables for defining event reporting formats.       |
+----------------------------+---------+-------------------------------------------------------------+


`date` is a special field and it is interpreted as localtime in RFC 2822 format. Each
Comma Separated field is looked up inside the `identify` section in the configuration
file, and if a match is found the substitution occurs. In case of no match, the field
is sent as it is. For example, if the identify section has the following values:


::

        identify : (
        	{ name = "sp"; value = "333"; },
        	{ name = "hw"; value = "ipse"; },
        	{ name = "fw"; value = "1.0"; }
        );


with the events set as above, the formatted text in case of "success" will be:

::

        Formatted log: #13,Mon, 17 Sep 2018 10:55:18 CEST,1.0,ipse,333


Support for ThingsBoard
-----------------------

`ThingsBoard <https://thingsboard.io>`_ is an IoT platform with its own OTA
updates: a package is uploaded as firmware or software and assigned to a device
or to a device profile. The ``thingsboard`` server implements the device side
through the HTTP device API, the device is authenticated with its access token.

The server polls the shared attributes ``fw_title`` and ``fw_version`` (or
``sw_title`` and ``sw_version`` for software packages), which ThingsBoard sets
when a package is assigned. When they differ from the package running on the
device, the package is downloaded and installed: as a SWU, it is streamed into
the installer. A package stored outside ThingsBoard (``fw_url``) is downloaded
from its URL.

The progress is reported as telemetry, as ThingsBoard expects:

+---------------+-------------------------------------------------------------+
| fw_state      | When                                                        |
+===============+=============================================================+
| DOWNLOADING   | the download and the installation start                     |
+---------------+-------------------------------------------------------------+
| DOWNLOADED    | the SWU is installed                                        |
+---------------+-------------------------------------------------------------+
| UPDATING      | the update is completed after a reboot (update state        |
|               | INSTALLED)                                                  |
+---------------+-------------------------------------------------------------+
| UPDATED       | the update is completed, with ``current_fw_title`` and      |
|               | ``current_fw_version``                                      |
+---------------+-------------------------------------------------------------+
| FAILED        | the update failed, ``fw_error`` has the reason              |
+---------------+-------------------------------------------------------------+

The package running on the device is stored in SWUpdate's persistent
variables (``thingsboard_fw_title`` and ``thingsboard_fw_version``), so
``namespace-vars`` must be set in the ``globals`` section: without it, no
update is installed, because the device would install the same package after
each reboot. Until a package is installed, the device takes the package from the
``title`` and ``version`` settings. A package that failed is not installed
again until another one is assigned.

When the update state is stored in the bootloader (see `Introduction`_ and
the ``ustate`` variable), the result is reported after the reboot:
UPDATED if the state is TESTING, FAILED if it is FAILED. The state is reset to
OK afterwards. Without update state, the update is reported as UPDATED when the
installation and the post-update command succeed.

The setup is in the ``thingsboard`` section of the configuration file, see
``examples/configuration/swupdate.cfg``, or on the command line:

::

        swupdate -u "--server thingsboard -u https://thingsboard.example.com -k <access token>"

ThingsBoard limits by default the size of a package uploaded through its
API: either the limit is raised on the server, or the SWU is stored outside
ThingsBoard and assigned by URL.

The access token is part of the URLs of the HTTP device API: at the TRACE log
level, the URLs and then the token are in the log.

Support for Bitstort
--------------------

Bitstort is an update server that speaks hawkBit's DDI API, so the
``hawkbit`` server works with it, and a protocol of its own. The
``bitstort`` server implements this second protocol. It is enabled with
``CONFIG_SURICATTA_BITSTORT`` and needs libwebsockets.

The device keeps a WebSocket open to the server (sub-protocol
``bitstort.v1``). The server sends an update or cancels it at once, nothing
is polled, and the server knows at once if a device is connected. The SWU is
downloaded with libcurl from an address given by the server, and the ZCK
files of a delta update are passed to the delta handler as with hawkBit.

When the connection is lost, SWUpdate connects again after 1 second, doubling
the wait up to 5 minutes.

While suricatta is disabled (``-d`` on the command line, ``enable = false``
in the configuration, or the ``enable`` IPC command), the connection stays
open, but an update sent by the server is not started: it waits until
suricatta is enabled again.

With ``pinnedpubkey`` in the configuration the device talks only to a
server with that public key: the key is checked on the WebSocket before a
token or anything else is sent, and by libcurl for the download. This holds
also when an authority that the device trusts issues a certificate for the
same name to somebody else. The value is ``sha256//`` and the SHA-256 of the
key in base64, as this prints it for a certificate::

    openssl x509 -in server.crt -pubkey -noout | openssl pkey -pubin -outform DER |
        openssl dgst -sha256 -binary | openssl base64

Name a second key, separated by ``;``, before the server changes its key:
a device that only knows the old one cannot be reached any more, not even
to be told the new one. The check needs SWUpdate built with OpenSSL.

An IPv6 address in the URL is written in brackets, as in
``http://[fd00::1]:8080``. With ``https``, libwebsockets cannot check the
certificate of a server given by an IPv6 address, and SWUpdate refuses to
start: use a host name.

The options are those of the hawkBit server, as far as they apply:

+-------------------------+----------+--------------------------------------------+
|  Command line parameter | Type     | Description                                |
+=========================+==========+============================================+
| -t <tenant>             | string   | Tenant on the server (mandatory)           |
+-------------------------+----------+--------------------------------------------+
| -u <url>                | string   | Address of the server, http:// or https:// |
|                         |          | (mandatory)                                |
+-------------------------+----------+--------------------------------------------+
| -i <id>                 | string   | Device ID (mandatory)                      |
+-------------------------+----------+--------------------------------------------+
| -k <token>              | string   | Target token of the device                 |
+-------------------------+----------+--------------------------------------------+
| -g <token>              | string   | Gateway token of the tenant                |
+-------------------------+----------+--------------------------------------------+
| -K <file>               | string   | File with the device's key, to enrol       |
|                         |          | without a token; created if missing        |
+-------------------------+----------+--------------------------------------------+
| -c <state>              | integer  | Update state to report, as for hawkBit:    |
|                         |          | 1 = installed, the restart is to come,     |
|                         |          | 2 = the new software runs, 3 = it failed   |
+-------------------------+----------+--------------------------------------------+
| -x                      | -        | Do not check the server's certificate      |
+-------------------------+----------+--------------------------------------------+
| --identify <name>       | string   | An attribute sent to the server            |
| <value>                 |          |                                            |
+-------------------------+----------+--------------------------------------------+

In the configuration file the settings are read from the ``suricatta``
section and then from a ``bitstort`` section: ``tenant``, ``id``, ``url``,
``targettoken``, ``gatewaytoken``, ``keyfile``, ``keycurve``, and the settings
of the channel (``cafile``, ``sslkey``, ``sslcert``, ...). A device with ``sslkey`` and
``sslcert`` and without a token authenticates with its certificate.
``slot-variable`` and ``bootcount-variable`` name variables of the
bootloader's environment: their values are reported to the server as the
running slot and the boot counter. The attributes are read from the
``identify`` section.

The server can ask for metrics: numbers about the device, such as its load
or a temperature. SWUpdate does not measure anything itself. It sends the
variables of a namespace of libubootenv, named by ``metrics-namespace`` in
the ``bitstort`` section, at the interval the server names; without the
setting nothing is sent. ::

    globals :
    {
        fwenv-config-location = "/etc/fw_env.yaml";
    };
    bitstort :
    {
        metrics-namespace = "metrics";
    };

The namespace is a set of its own in the YAML configuration of libubootenv,
and a program on the device fills it, with ``fw_setenv`` or with the
library. Who may write the values is ruled by libubootenv and by the
permissions of the files. The values change often: put the set on a file in
a filesystem in memory, not on flash. ::

    metrics:
      size : 0x1000
      lockfile : /run/metrics.lock
      devices:
        - path : /run/metrics.env

    # once after each start: the file, and an empty set in it
    truncate -s 4096 /run/metrics.env
    fw_setenv -c /etc/fw_env.yaml -m metrics -f /dev/null started 1
    # then, whenever there is a new value
    fw_setenv -c /etc/fw_env.yaml -m metrics load1 0.42

A variable is sent when its name is up to 40 characters of ``a-z``, ``0-9``,
``_`` and ``.`` starting with a letter, and its value is a number; anything
else is left out, as is what goes beyond 32 values. SWUpdate sends what it
finds: a value that is no longer updated is sent again and again, so a
program that stops measuring should remove its variables.

With ``-K`` (``CONFIG_SURICATTA_BITSTORT_KEY``, it needs OpenSSL) the device
enrols with a key of its own and no token has to be put on it. The file
holds an ECDSA private key on P-256 or P-384 in PEM; if it is missing, the
key is created at the first start, readable by the owner only, on the curve
named by ``keycurve`` in the ``bitstort`` section: ``P-384`` by default, or
``P-256``. A Bitstort server before 0.9.0 takes P-256 keys only: set
``keycurve = "P-256"`` for it. An existing key is used on its own curve, so
devices that already have a P-256 key keep it, and a key created with
``openssl`` works too. The server gets the public key and a signature over a
value it chose, with SHA-256 for P-256 and SHA-384 for P-384. A key the
server does not know waits there until somebody accepts it, and the device tries again by
itself; the fingerprint to compare is logged at start (SHA-256 of the public
key in DER, as ``openssl pkey -pubout -outform DER | sha256sum`` prints it).
To change the key, store the new private key as ``<file>.new``: at the next
connection the server is told, and when it has answered, ``<file>.new``
replaces ``<file>``. The key is as safe as the file; a key in a TPM or
another secure element is not supported.

While an update runs SWUpdate tells the server how far it is: the share of
the download and of the installation in percent, the number of the step and
the image that is installed. The values are those of SWUpdate's progress
interface, as the progress tools get them, and they are sent for each new
step and for every five points. If the installation fails, the log of the
installer is sent with the result, up to 48 KiB of it. The log of an
installation that went well is sent only when the server asks for it with
the deployment, for somebody who follows the update of one device.

After an update SWUpdate reports that the SWU is installed and the
deployment stays open on the server. After the restart the update state
(from the bootloader's environment, or ``-c``) tells the result: with
``testing`` the deployment is reported as successful, with ``failed`` as
failed, and the state is set back to ``ok`` when the server has acknowledged
it. The deployment is the one whose number SWUpdate stored in its variables
before it installed; without a namespace for them (``namespace-vars``) it is
the one that the server names as open. The result is reported once: a
deployment that the server makes later is installed, even if the state was
never set back. A cancel that the server sends for a deployment whose result
is on the way is answered with that result.

When an installation fails, or the server cancels it, the installer leaves
the update state at ``failed``. SWUpdate keeps it, and the stored number,
until the server has acknowledged the result, and then sets the state back
to ``ok``: after a restart in the meantime, the result is reported again for
the same deployment, and never for a deployment that the server makes later.

Limits: an update is cancelled only while it is downloaded, not once it is
installed; a cached SWU (``-2`` of hawkBit), a proxy and the IPC commands of
the hawkBit server (activation, configuration) are not supported.

Support for Suricatta Modules in Lua
------------------------------------

The ``server_lua.c`` C-to-Lua bridge enables writing suricatta modules in Lua. It
provides the infrastructure in terms of the interface to SWUpdate "core" to the Lua
realm, enabling the "business logic" such as handling update flows and communicating
with backend server APIs to be modeled in Lua. To the Lua realm, the ``server_lua.c``
C-to-Lua bridge provides the same functionality as the other suricatta modules
written in C have, realizing a separation of means and control. Effectively, it lifts
the interface outlined in Section `The Suricatta Interface`_ to the Lua realm.


As an example server implementation, see ``examples/suricatta/server_general.py`` for
a simple (mock) server of a backend that's modeled after the "General Purpose HTTP
Server" (cf. Section `Support for general purpose HTTP server`_). The matching Lua
suricatta module is found in ``examples/suricatta/swupdate_suricatta.lua``. Place it in
Lua's path so that a ``require("swupdate_suricatta")`` can load it or embed it into the
SWUpdate binary by enabling ``CONFIG_EMBEDDED_SURICATTA_LUA`` and setting
``CONFIG_EMBEDDED_SURICATTA_LUA_SOURCE`` accordingly.

The interface specification in terms of a Lua (suricatta) module is found in
``suricatta/suricatta.lua``, reproduced for convenience in
Section :ref:`suricatta.lua.specification`.

`suricatta`
...........

The ``suricatta`` table is the module's main table housing the exposed functions and
definitions via the sub-tables described below.
In addition, the main functions ``suricatta.install()`` and ``suricatta.download()``
as well as the convenience functions ``suricatta.getversion()``, ``suricatta.sleep()``,
and ``suricatta.get_tmpdir()`` are exposed:

The function ``suricatta.install(install_channel)`` installs an update artifact from
a remote server or a local file. The ``install_channel`` table parameter designates
the channel to be used for accessing the artifact plus channel options diverging
from the defaults set at channel creation time. For example, an ``install_channel``
table may look like this:

.. code-block:: lua

    { channel = chn, url = "https://artifacts.io/update.swu" }

where ``chn`` is the return value of a call to ``channel.open()``. The other table
attributes, like ``url`` in this example, are channel options diverging from or
omitted while channel creation time, see :ref:`suricatta.channel`. For installing
a local file, an ``install_channel`` table may look like this:

.. code-block:: lua

    { channel = chn, url = "file:///path/to/file.swu" }


The function ``suricatta.download(download_channel, localpath)`` just downloads an
update artifact. The parameter ``download_channel`` is as for ``suricatta.install()``.
The parameter ``localpath`` designates the output path for the artifact. The
``suricatta.get_tmpdir()`` function (see below) is in particular useful for this case
to supply a temporary download location as ``localpath``. A just downloaded artifact
may be installed later using ``suricata.install()`` with an appropriate ``file://``
URL, realizing a deferred installation.

Both, ``suricatta.install()`` and ``suricatta.download()`` return ``true``, or, in
case of error, ``nil``, a ``suricatta.status`` value, and a table with messages in
case of errors, else an empty table.

|

The function ``suricatta.getversion()`` returns a table with SWUpdate's ``version``
and ``patchlevel`` fields. This information can be used to determine API
(in-)compatibility of the Lua suricatta module with the SWUpdate version running it.

The function ``suricatta.sleep(seconds)`` is a wrapper around `SLEEP(3)` for, e.g.,
implementing a REST API call retry mechanism after a number of given seconds have
elapsed.

The function ``suricatta.get_tmpdir()`` returns the path to SWUpdate's temporary
working directory where, e.g., the ``suricatta.download()`` function may place the
downloaded artifacts.


`suricatta.status`
..................

The ``suricatta.status`` table exposes the ``server_op_res_t`` enum values defined in
``include/util.h`` to the Lua realm.


`suricatta.notify`
..................

The ``suricatta.notify`` table provides the usual logging functions to the Lua
suricatta module matching their uppercase-named pendants available in the C realm.

One notable exception is ``suricatta.notify.progress(message, cause)`` which 
dispatches the message to the progress interface (see :doc:`progress`). Custom
progress client implementations listening and acting on custom progress messages
can be realized using this function.

All notify functions return ``nil``.


`suricatta.pstate`
..................

The ``suricatta.pstate`` table provides a binding to SWUpdate's (persistent) state
handling functions defined in ``include/state.h``, however, limited to the bootloader
environment variable ``STATE_KEY`` defined by ``CONFIG_UPDATE_STATE_BOOTLOADER`` and
defaulting to ``ustate``. In addition, it captures the ``update_state_t`` enum values.

The function ``suricatta.pstate.save(state)`` requires one of ``suricatta.pstate``'s
"enum" values as parameter and returns ``true``, or, in case of error, ``nil``.
The function ``suricatta.pstate.get()`` returns one of ``suricatta.pstate``'s
"enum" values or, in case of error, ``STATE_ERROR``.


`suricatta.server`
..................

The ``suricatta.server`` table provides the sole function
``suricatta.server.register(function_p, purpose)``. It registers a Lua function
"pointed" to by ``function_p`` for the purpose ``purpose`` which is defined by
``suricatta.server``'s "enum" values. Those enum values correspond to the functions
defined in the interface outlined in the Section on `The Suricatta Interface`_.

In addition to these functions, the two callback functions ``CALLBACK_PROGRESS`` and
``CALLBACK_CHECK_CANCEL`` can be registered optionally: The former can be used to upload
progress information to the server while the latter serves as ``dwlwrdata`` function
(see ``include/channel_curl.h``) to decide on whether an installation should be aborted
while the download phase.

For details on the (callback) functions and their signatures, see the interface
specification ``suricatta/suricatta.lua`` and the documented example Lua suricatta
module found in ``examples/suricatta/swupdate_suricatta.lua``.

The ``suricatta.server.register()`` function returns ``true``, or, in case of error,
``nil``.


Concurrency
...........

The registered functions are not all called from the same thread: the ``IPC``
function runs in the thread handling the IPC requests, and the
``CALLBACK_PROGRESS`` function runs in a thread of its own while an update is
installed. All functions share the same Lua state, i.e., the same global
variables, and only one of them executes Lua code at a time.

A function blocked in ``suricatta.sleep()``, in a channel's ``get()`` or
``put()``, or in ``suricatta.install()`` / ``suricatta.download()`` lets the other
functions run meanwhile. For example, the ``IPC`` function may be called while
the ``HAS_PENDING_ACTION`` function sleeps or the ``INSTALL_UPDATE`` function
installs an update. Hence:

* The module's state (global variables, upvalues) may have changed when one of
  these calls returns.
* A channel must not be used by two functions at the same time: a channel in use
  by a blocked function must not be used or closed meanwhile. The ``IPC`` and the
  ``CALLBACK_PROGRESS`` functions should use their own channel, if any.
* ``suricatta.install()`` and ``suricatta.download()`` must not be called from
  the ``IPC`` function or from the callback functions: only one update is
  installed at a time.


.. _suricatta.channel:

`suricatta.channel`
...................

The ``suricatta.channel`` table captures channel handling for suricatta Lua modules.
The single function ``suricatta.channel.open(options)`` creates and opens a channel
to a server. Its single parameter ``options`` is a table specifying the channel's
default options such as `proxy`, `retries`, `usessl`, `strictssl`, or
`headers_to_send`. For convenience, options that may change per request such as
`url`, `content-type`, or `headers_to_send` may be set as defaults on channel
creation time while being selectively overruled on a per request basis. The channel
options currently supported to be set are listed in the ``suricatta.channel.options``
table. In essence, the ``options`` parameter table is the Lua table equivalent of
``include/channel_curl.h``'s ``channel_data_t``.


The ``suricatta.channel.open(options)`` function returns a channel table which is
either passed to the ``suricatta.install()`` and ``suricatta.download()`` functions
or used directly for communication with a server. More specifically, it has the three
functions

* ``get(options)`` for retrieving information from the server,
* ``put(options)`` for sending information to the server, and
* ``close()`` for closing the channel.

The ``get()`` and ``put()`` functions' single parameter ``options`` is a per-request
channel option table as described above.

The functions ``get()`` and ``put()`` return ``true``, or, in case of error, ``nil``,
a ``suricatta.status`` value, and an operation result table.
The latter contains the fields:

* ``http_response_code`` carrying the HTTP error code,
* ``format`` as one of ``suricatta.channel.content``'s options,
* ``raw_reply`` if ``options`` contained ``format = suricatta.channel.content.RAW``,
* ``json_reply`` if ``options`` contained ``format = suricatta.channel.content.JSON``, and
* the HTTP headers received in the ``received_headers`` table, if any.


The ``suricatta.channel.content`` "enum" table defines the "format", i.e., the response
body content type and whether to parse it or not:

* ``NONE`` means the response body is discarded.
* ``RAW`` means the raw server's reply is available as ``raw_reply``.
* ``JSON`` means the server's JSON reply is parsed into a Lua table and available
  as ``json_reply``.

  JSON integers are Lua integers with Lua 5.3 and later, with the full 64-bit
  range. Lua 5.1, 5.2 and LuaJIT have no integer type: there, JSON integers are
  Lua numbers (doubles), exact up to 2^53. A larger value is rounded, and a
  warning is printed.


The ``suricatta.channel.method`` "enum" table defines the HTTP method to use for
a request issued with the ``put(options)`` function, i.e., `POST`, `PATCH`, or `PUT` as
specified in the ``options`` parameter table via the ``method`` attribute.
In addition to the HTTP method, the request body's content is set with the
``request_body`` attribute in the ``options`` parameter table.


As a contrived example, consider the following call to a channel's ``put()`` function

.. code-block:: lua

    ...
    local res, _, data = channel.put({
            url          = string.format("%s/%s", base_url, device_id),
            content_type = "application/json",
            method       = suricatta.channel.method.PATCH,
            format       = suricatta.channel.content.NONE,
            request_body = "{ ... }"
        })
    ...

that issues a HTTP `PATCH` to some URL with a JSON content without having interest in
the response body.

More examples of how to use a channel can be found in the example suricatta Lua
module ``examples/suricatta/swupdate_suricatta.lua``.

`suricatta.bootloader`
......................

The ``suricatta.bootloader`` table exposes SWUpdate's bootloader environment
modification functions to suricatta Lua modules.

The enum-like table ``suricatta.bootloader.bootloaders`` holds the bootloaders
SWUpdate supports, i.e.

   .. code-block:: lua

    suricatta.bootloader.bootloaders = {
        EBG   = "ebg",
        NONE  = "none",
        GRUB  = "grub",
        UBOOT = "uboot",
    },


The function ``suricatta.bootloader.get()`` returns the currently selected
bootloader in terms of a ``suricatta.bootloader.bootloaders`` field value.

The function ``suricatta.bootloader.is(name)`` takes one of
``suricatta.bootloader.bootloaders``'s field values as ``name`` and returns
``true`` if it is the currently selected bootloader, ``false`` otherwise.

The functions in the ``suricatta.bootloader.env`` table interact with the
currently selected bootloader's environment:

The function ``suricatta.bootloader.env.get(variable)`` retrieves the value
associated to ``variable`` from the bootloader's environment.

The function ``suricatta.bootloader.env.set(variable, value)`` sets the
bootloader environment's key ``variable`` to ``value``.

The function ``suricatta.bootloader.env.unset(variable)`` deletes the bootloader
environment's key ``variable``.

The function ``suricatta.bootloader.env.apply(filename)`` applies
all key=value lines of a local file ``filename`` to the currently selected
bootloader's environment.

`suricatta.json`
................

The ``suricatta.json`` table provides JSON helper functions to suricatta Lua modules.

The function ``suricatta.json.escape(input)`` escapes the string ``input`` to proper
JSON and returns it. ``input`` is always treated as plain string, even if it already
is JSON. The result is the content of the JSON string literal *without* the enclosing
double quotes, so that it can be embedded into JSON text being assembled, e.g.,
``('{ "message": "%s" }'):format(suricatta.json.escape(message))``.
In case of error, ``nil`` is returned.

The function ``suricatta.json.validate(input)`` checks whether the string ``input``
is proper JSON and returns a boolean. Note that a valid JSON value having trailing
data other than whitespace, e.g. ``{ "a": 1 } junk``, is treated as invalid.

.. _suricatta.lua.specification:

Lua Suricatta Interface Specification
.....................................

.. literalinclude:: ../../suricatta/suricatta.lua
   :linenos:
   :tab-width: 3
   :language: lua
