/*
 * Author: Christian Storm
 * Copyright (C) 2022, Siemens AG
 *
 * SPDX-License-Identifier:     GPL-2.0-or-later
 */

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <inttypes.h>
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <errno.h>
#include <limits.h>

#include <lua.h>
#include <lauxlib.h>
#include <lualib.h>
#include <lua_util.h>
#include <lua_compat.h>

#include <json-c/json_visit.h>

#include <util.h>
#include <network_ipc.h>
#include <progress_ipc.h>
#include <channel.h>
#include <channel_curl.h>
#include <parselib.h>
#include <state.h>
#include <bootloader.h>
#include <swupdate_settings.h>
#include <swupdate_dict.h>
#include <swupdate_vars.h>
#include "server_utils.h"
#include "suricatta/server.h"
#ifdef CONFIG_MENDER_ARTIFACT
#include <mender_artifact.h>
#endif
#ifdef CONFIG_SSL_IMPL_OPENSSL
void suricatta_lua_crypto_register(lua_State *L);
#endif


#if defined(CONFIG_EMBEDDED_SURICATTA_LUA)
extern const char EMBEDDED_SURICATTA_LUA_SOURCE_START[];
extern const char EMBEDDED_SURICATTA_LUA_SOURCE_END[];
#endif

extern channel_op_res_t channel_curl_init(void);


/*
 * struct for passing a channel closure's C data via the Lua stack
 * to other C functions not in the channel closure's domain.
 */
typedef struct {
	channel_data_t *channel_data;
	channel_t *channel;
} udchannel;


/*
 * Global default channel options.
 */
static channel_data_t channel_data_defaults = {
	.retry_sleep = CHANNEL_DEFAULT_RESUME_DELAY,
	.retries = CHANNEL_DEFAULT_RESUME_TRIES,
	.low_speed_timeout = 300,
	.format = CHANNEL_PARSE_JSON, /* just default, it can be overwritten */
	.debug = false,
#ifdef CONFIG_SURICATTA_SSL
	.usessl = true,
#endif
	.strictssl = true,
	.nocheckanswer = false,
	.nofollow = false,
	.source = SOURCE_SURICATTA,
};

/* Global Lua state for this Suricatta Lua module implementation. */
static lua_State *gL = NULL;

/* Lua state for the IPC thread, a Lua thread of `gL`. */
static lua_State *gL_ipc = NULL;

/* Lua state for the progress offloader thread, a Lua thread of `gL`. */
static lua_State *gL_progress = NULL;

/* Global Lua state Lock for serializing access to `gL` and its Lua threads. */
static pthread_mutex_t gL_lock = PTHREAD_MUTEX_INITIALIZER;

/*
 * 'enum' to help mapping Lua functions to
 *  (1) server interface functions (include/suricatta/server.h) and
 *  (2) callback Lua functions.
 */
#define MAP(x) SURICATTA_FUNC_ ## x,
#define SURICATTA_FUNCS \
	MAP(HAS_PENDING_ACTION)\
	MAP(INSTALL_UPDATE)\
	MAP(SEND_TARGET_DATA)\
	MAP(GET_POLLING_INTERVAL)\
	MAP(SERVER_START)\
	MAP(SERVER_STOP)\
	MAP(IPC)\
	MAP(PRINT_HELP)\
	MAP(CALLBACK_PROGRESS)\
	MAP(CALLBACK_CHECK_CANCEL)
typedef enum {
	SURICATTA_FUNCS \
	SURICATTA_FUNC_LAST
} function_t;
#undef MAP

/*
 * Lua functions up to (and including) SURICATTA_FUNC_MANDATORY
 * are mandatory to be registered. This is checked for in
 * suricatta_lua_create().
 * */
#define SURICATTA_FUNC_MANDATORY SURICATTA_FUNC_PRINT_HELP

/*
 * Function registry into which the Lua function implementations for
 * the server interface and the callback functions are stored.
 */
#define SURICATTA_FUNC_NULL -1
#define MAP(x) [SURICATTA_FUNC_ ## x] = SURICATTA_FUNC_NULL,
static int func_registry[SURICATTA_FUNC_LAST] = { SURICATTA_FUNCS };
#undef MAP


/*
 * Log array gathered via IPC from an installation in progress,
 * returned as part of the installation result.
 * */
static const char **ipc_journal = NULL;


/*
 * Data passed to the Lua callback function C wrappers
 * while installation is in-flight.
 *
 * @see check_cancel_callback()
 * @see progress_offloader_thread()
 * @see progress_collector_thread()
 * */
struct msgq_data_t {
	struct progress_msg entry;
	STAILQ_ENTRY(msgq_data_t) entries;
};
STAILQ_HEAD(messageq_head_t, msgq_data_t);
typedef struct {
	lua_State *L;
	pthread_t *thread_collector;
	pthread_t *thread_offloader;
	struct messageq_head_t progress_msgq;
	pthread_mutex_t *progress_msgq_lock;
	pthread_cond_t *progress_msgq_cond;	/* signaled when a message is queued */
	bool drain_progress_msgq;
	int lua_check_cancel_func;
	int fdout;
#ifdef CONFIG_MENDER_ARTIFACT
	struct mender_artifact *unwrap;	/* unwraps the download, if set */
	int ipcfd;			/* installer stream for the unwrapped payload */
#endif
} callback_data_t;


/**
 * @brief Push name=value to Lua Table on stack top.
 *
 * Executes Table[name] = value for the Table on top of Lua's stack.
 *
 * @param L      The Lua state.
 * @param name   Name (key) of Table entry.
 * @param value  C value to push to Table[name].
 */
#define push_to_table(L, name, value) ({ \
	(__builtin_choose_expr(__builtin_types_compatible_p( \
		typeof(name), char[]         ), lua_pushstring, \
	 __builtin_choose_expr(__builtin_types_compatible_p( \
		typeof(name), char*          ), lua_pushstring, \
	 __builtin_choose_expr(__builtin_types_compatible_p( \
		typeof(name), int            ), lua_pushinteger, \
	 (void)0)))(L, name) \
	); \
	(__builtin_choose_expr(__builtin_types_compatible_p( \
		typeof(value), bool              ), lua_pushboolean, \
	 __builtin_choose_expr(__builtin_types_compatible_p( \
		typeof(value), unsigned int      ), lua_pushinteger, \
	 __builtin_choose_expr(__builtin_types_compatible_p( \
		typeof(value), int               ), lua_pushinteger, \
	 __builtin_choose_expr(__builtin_types_compatible_p( \
		typeof(value), long long         ), lua_pushinteger, \
	 __builtin_choose_expr(__builtin_types_compatible_p( \
		typeof(value), unsigned long long), lua_pushinteger, \
	 __builtin_choose_expr(__builtin_types_compatible_p( \
		typeof(value), long              ), lua_pushinteger, \
	 __builtin_choose_expr(__builtin_types_compatible_p( \
		typeof(value), double            ), lua_pushnumber, \
	 __builtin_choose_expr(__builtin_types_compatible_p( \
		typeof(value), channel_body_t), lua_pushinteger, \
	 __builtin_choose_expr(__builtin_types_compatible_p( \
		typeof(value), char[]            ), lua_pushstring, \
	 __builtin_choose_expr(__builtin_types_compatible_p( \
		typeof(value), char*             ), lua_pushstring, \
	 __builtin_choose_expr(__builtin_types_compatible_p( \
		typeof(value), const char*       ), lua_pushstring, \
	 (void)0)))))))))))(L, value) \
	); \
	lua_settable(L, -3); \
})


/**
 * @brief Push name=value and reverse-lookup to Lua Table on stack top.
 *
 * Executes for the Table on top of Lua's stack:
 *   Table[name]  = value
 *   Table[value] = name
 *
 * @param L      The Lua state.
 * @param name   Name (key) of Table entry.
 * @param value  C value to push to Table[name].
 */
#define push_enum_to_table(L, name, value) ({ \
	push_to_table(L, name, value); \
	push_to_table(L, value, name); \
})


/**
 * @brief Get value by name from Lua Table on stack top.
 *
 * The mechanics is as follows:
 * (1) Table[name] is defined,
 *     → get the value from the Lua Table on top of Lua's stack into dest.
 * (2) Table[name] is not defined
 *     (2.1) copy_dest is not given,
 *            → dest is not modified.
 *      (2.2) copy_dest is given and dest is a string
 *            → dest is strdup()'d.
 *
 * @param L          The Lua state.
 * @param name       Name (key) of Table entry.
 * @param dest       C destination for Table[key]'s value.
 * @param copy_dest  Whether or not to duplicate dest's value
 */
#define COPY_DEST true
/* Duplicate a string from the Lua stack, NULL if it is not a string */
static inline char *lua_dupstring(lua_State *L, int idx)
{
	const char *s = lua_tostring(L, idx);
	return s ? strdup(s) : NULL;
}
#define get_from_table_3(L, name, dest) ({ \
	lua_getfield(L, -1, name); \
	if (!lua_isnil(L, -1)) { \
		dest = \
		(__builtin_choose_expr(__builtin_types_compatible_p( \
			typeof(dest), bool          ), lua_toboolean(L, -1), \
		 __builtin_choose_expr(__builtin_types_compatible_p( \
			typeof(dest), unsigned int  ), (unsigned int)lua_tointeger(L, -1), \
		 __builtin_choose_expr(__builtin_types_compatible_p( \
			typeof(dest), int           ), (int)lua_tointeger(L, -1), \
		 __builtin_choose_expr(__builtin_types_compatible_p( \
			typeof(dest), long          ), (long)lua_tointeger(L, -1), \
		 __builtin_choose_expr(__builtin_types_compatible_p( \
			typeof(dest), channel_body_t), lua_tointeger(L, -1), \
		 __builtin_choose_expr(__builtin_types_compatible_p( \
			typeof(dest), char*         ), lua_dupstring(L, -1), \
		 __builtin_choose_expr(__builtin_types_compatible_p( \
			typeof(dest), const char*   ), lua_dupstring(L, -1), \
		 (void)0))))))) \
		); \
	} \
	lua_pop(L, 1); \
})
#define get_from_table_4(L, name, dest, copy_dest) ({ \
	get_from_table_3(L, name, dest); \
	lua_getfield(L, -1, name); \
	if (lua_isnil(L, -1)) { \
		dest = \
		(__builtin_choose_expr(__builtin_types_compatible_p( \
			typeof(dest), char*         ), dest ? strdup(dest) : NULL, \
		 __builtin_choose_expr(__builtin_types_compatible_p( \
			typeof(dest), const char*   ), dest ? strdup(dest) : NULL, \
		 (void)0)) \
		); \
	} \
	lua_pop(L, 1); \
})
#define get_from_table_X(x, arg1, arg2, arg3, arg4, FUNC, ...)  FUNC
#define get_from_table(...) get_from_table_X(, ##__VA_ARGS__, \
					     get_from_table_4(__VA_ARGS__),\
					     get_from_table_3(__VA_ARGS__) \
					     )

/**
 * @brief Push the Lua equivalent of a JSON type to Table on stack top.
 *
 * @param  L      The Lua state.
 * @param  jsobj  The JSON object.
 * @return JSON_C_VISIT_RETURN_CONTINUE
 */
static int json_push_to_table(lua_State *L, json_object *jsobj)
{
	switch (json_object_get_type(jsobj)) {
	case json_type_string: {
		lua_pushstring(L, json_object_get_string(jsobj));
		break;
	}
	case json_type_boolean:
		lua_pushboolean(L, json_object_get_boolean(jsobj));
		break;
	case json_type_double:
		lua_pushnumber(L, json_object_get_double(jsobj));
		break;
	case json_type_int: {
		int64_t value = json_object_get_int64(jsobj);
#if !defined(LUA_VERSION_NUM) || LUA_VERSION_NUM < 503
		/*
		 * Lua < 5.3 has no integer type, numbers are doubles and exact
		 * up to 2^53. Its lua_Integer is ptrdiff_t, 32 bit on 32-bit
		 * targets, and would truncate a 64-bit value.
		 */
		if (value > (1LL << 53) || value < -(1LL << 53))
			WARN("JSON integer %" PRId64 " is rounded: Lua < 5.3 holds integers"
			     " exactly up to 2^53 only", value);
		lua_pushnumber(L, (lua_Number)value);
#else
		lua_pushinteger(L, value);
#endif
		break;
	}
	case json_type_null:
		/* Lua has no notion of 'null', mimic it by an empty Table. */
		lua_createtable(L, 0, 0);
		break;
	case json_type_object:
	case json_type_array:
		/* Visiting array or object: just create a new Lua Table */
		lua_newtable(L);
		return JSON_C_VISIT_RETURN_CONTINUE;
	}
	lua_settable(L, -3);
	return JSON_C_VISIT_RETURN_CONTINUE;
}


/**
 * @brief Callback for generating a Lua Table from JSON object.
 *
 * Callback for json-c's json_c_visit() populating a Lua Table while
 * walking the JSON hierarchy. See json-c's json_c_visit() documentation.
 *
 * @param  jsobj         The JSON object.
 * @param  flags         Flags for the JSON object.
 * @param  parent_jsobj  The JSON object's parent, if any.
 * @param  jsobj_key     Set if visiting a JSON object ("dict").
 * @param  jsobj_index   Set if visiting a JSON array.
 * @param  userarg       The Lua state passed through.
 * @return 0, or, in case of error, -1.
 */
static int json_to_table_callback(json_object *jsobj, int flags,
				  json_object __attribute__((__unused__)) * parent_jsobj,
				  const char *jsobj_key, size_t *jsobj_index, void *userarg)
{
	lua_State *L = (lua_State *)userarg;

	/*
	 * Each nesting level keeps a key and a table on the stack:
	 * Lua does not check the stack size, a deep JSON from the
	 * server would write beyond it.
	 */
	if (flags != JSON_C_VISIT_SECOND && !lua_checkstack(L, 3)) {
		ERROR("JSON too deeply nested");
		return JSON_C_VISIT_RETURN_ERROR;
	}

	if (!jsobj_key && !jsobj_index) {
		/* Neither array nor object, can be root node. */
		return JSON_C_VISIT_RETURN_CONTINUE;
	}
	if (flags == JSON_C_VISIT_SECOND) {
		/* Second visit to array or object: "commit" to Lua Table. */
		lua_settable(L, -3);
		return JSON_C_VISIT_RETURN_CONTINUE;
	}
	if (jsobj_index && !jsobj_key) {
		/* Visiting array element: push to Lua "Array" Table part. */
		lua_pushinteger(L, (int)*jsobj_index + 1);
	} else {
		/* Visiting object element: push to Lua "Dict" Table part. */
		lua_pushstring(L, jsobj_key);
	}
	return json_push_to_table(L, jsobj);
}


/**
 * @brief Create a Lua Table from JSON object.
 *
 * Creates a new Lua Table on stack top from a JSON object.
 * On error, the Lua stack is unchanged.
 *
 * @param  L          The Lua state.
 * @param  json_root  The JSON object.
 * @return true if successful, false otherwise.
 */
static bool json_to_table(lua_State *L, json_object *json_root)
{
	int stacktop = lua_gettop(L);
	lua_newtable(L);
	if (json_c_visit(json_root, 0, json_to_table_callback, L) < 0) {
		lua_settop(L, stacktop);
		return false;
	}
	return true;
}

/**
 * @brief Push true or nil to Lua stack according to result argument.
 *
 * Pushes true to the Lua stack if result is SERVER_OK.
 * Otherwise, nil is pushed onto the Lua stack.
 *
 * @param  L       The Lua state.
 * @param  result  enum value of server_op_res_t.
 */
static inline void push_result(lua_State *L, server_op_res_t result)
{
	result == SERVER_OK ? lua_pushboolean(L, true) : lua_pushnil(L);
}


/**
 * @brief Helper function testing whether a Lua function is registered.
 *
 * If registered, the function is left on top of Lua's stack.
 * Otherwise, the stack is not modified.
 *
 * @param  L     The Lua state.
 * @param  func  The Lua function to call, mapped to by the function_t enum.
 * @return true, or, if func is not registered, false.
 */
static bool push_registered_lua_func(lua_State *L, function_t func)
{
	lua_rawgeti(L, LUA_REGISTRYINDEX, func_registry[func]);
	if (lua_isfunction(L, -1)) {
		return true;
	}
	lua_pop(L, 1);
	return false;
}


/**
 * @brief Wrapper to call a registered Lua function.
 *
 * The reference to the Lua function to call is stored in Lua's registry table.
 * The required index to the Lua function is given in the 'func' parameter.
 * The arguments as counted in the parameter 'numargs' must be pushed onto the
 * Lua stack prior to calling this function.
 *
 * The Lua function's last return value is taken as this C function's return
 * code and is popped from the Lua stack. Any further Lua return values are
 * left on the stack for the caller to evaluate. Hence, callers must record
 * the stack top *before* pushing the arguments and restore it when done.
 *
 * @param  L        The Lua state.
 * @param  func     The Lua function to call, mapped to by the function_t enum.
 * @param  numargs  The number of arguments for the Lua function.
 * @return func's (int) return code, or, in case of error, -1.
 */
static int call_lua_func(lua_State *L, function_t func, int numargs)
{
	#define MAP(x) #x,
	static const char *const function_names[] = { SURICATTA_FUNCS };
	#undef MAP

	const int top = lua_gettop(L) - numargs;
	if (!push_registered_lua_func(L, func)) {
		/*
		 * Optional (callback) function is not registered,
		 * return no error in this case.
		 * Mandatory functions' registration is checked in
		 * suricatta_lua_create().
		 * */
		return 0;
	}

	/*
	 * Move the function below its arguments on stack,
	 * satisfying the lua_pcall() protocol.
	 * */
	lua_insert(L, -(numargs + 1));

	if (lua_pcall(L, numargs, LUA_MULTRET, 0) != LUA_OK) {
		ERROR("Error executing Lua function %s: %s", function_names[func],
		      lua_tostring(L, -1));
		lua_pop(L, 1);
		return -1;
	}
	if (top == lua_gettop(L)) {
		WARN("Missing return code from Lua function %s, assuming FAILURE.",
		     function_names[func]);
		return -1;
	}
	if (!lua_isnumber(L, -1)) {
		WARN("Non-integer return code from Lua function %s, assuming FAILURE.",
		     function_names[func]);
		lua_pop(L, 1);
		return -1;
	}
	int result = (int)lua_tointeger(L, -1);
	lua_pop(L, 1);
	return result;
}


/**
 * @brief Helper function properly mapping call_lua_func() to server_op_res_t.
 *
 * Note: As there is no size defined in server_op_res_t such as
 * a SERVER_LAST_CODE, any int result value > 0 is simply casted
 * to server_op_res_t and assumed to be in the enum's "range".
 *
 * @param  result  int return code of call_lua_func().
 * @return enum value of server_op_res_t.
 */
static inline server_op_res_t map_lua_result(int result)
{
	if (result < 0) {
		return SERVER_EERR;
	}
	return (server_op_res_t)result;
}


/**
 * @brief Register a server interface's or callback Lua function.
 *
 * @param  [Lua] Lua function "pointer".
 * @param  [Lua] Lua function type "enum" value of function_t.
 * @return [Lua] True, or, in case of error, nil.
 */
static int register_lua_func(lua_State *L)
{
	luaL_checktype(L, -2, LUA_TFUNCTION);
	lua_Integer func = luaL_checkinteger(L, -1);
	if (func < 0 || func >= SURICATTA_FUNC_LAST) {
		ERROR("Illegal function selector given.");
		lua_pop(L, 2);
		lua_pushnil(L);
	} else {
		lua_pop(L, 1);
		/* Release a previously registered function, if any. */
		luaL_unref(L, LUA_REGISTRYINDEX, func_registry[func]);
		func_registry[func] = luaL_ref(L, LUA_REGISTRYINDEX);
		lua_pushboolean(L, true);
	}
	return 1;
}


/**
 * @brief Push channel options Table onto Lua stack.
 *
 * Creates a new table on the Lua stack and pushes channel option to it.
 *
 * @param L              The Lua state.
 * @param channel_data   channel_data_t to fill Lua Table with.
 *                       See include/channel_curl.h and lua_channel_open().
 * @return void
 */
static void channel_push_options(lua_State *L, channel_data_t *channel_data)
{
	lua_newtable(L);
	push_to_table(L, "url",                channel_data->url);
	push_to_table(L, "cached_file",        channel_data->cached_file);
	push_to_table(L, "auth",               channel_data->auth);
	push_to_table(L, "request_body",       channel_data->request_body);
	push_to_table(L, "iface",              channel_data->iface);
	push_to_table(L, "dry_run",            channel_data->dry_run);
	push_to_table(L, "cafile",             channel_data->cafile);
	push_to_table(L, "sslkey",             channel_data->sslkey);
	push_to_table(L, "sslkeypassword",     channel_data->sslkeypassword);
	push_to_table(L, "sslcert",            channel_data->sslcert);
	push_to_table(L, "ciphers",            channel_data->ciphers);
	push_to_table(L, "tls_group",          channel_data->tls_group);
	push_to_table(L, "pinnedpubkey",       channel_data->pinnedpubkey);
	if (channel_data->proxy && channel_data->proxy == USE_PROXY_ENV) {
		push_to_table(L, "proxy",      "");
	} else {
		push_to_table(L, "proxy",      channel_data->proxy);
	}
	push_to_table(L, "info",               channel_data->info);
	push_to_table(L, "auth_token",         channel_data->auth_token);
	push_to_table(L, "content_type",       channel_data->content_type);
	push_to_table(L, "retry_sleep",        channel_data->retry_sleep);
	push_to_table(L, "method",             channel_data->method);
	push_to_table(L, "retries",            channel_data->retries);
	push_to_table(L, "low_speed_timeout",  channel_data->low_speed_timeout);
	push_to_table(L, "connection_timeout", channel_data->connection_timeout);
	push_to_table(L, "format",             channel_data->format);
	push_to_table(L, "debug",              channel_data->debug);
	push_to_table(L, "usessl",             channel_data->usessl);
	push_to_table(L, "strictssl",          channel_data->strictssl);
	push_to_table(L, "nocheckanswer",      channel_data->nocheckanswer);
	push_to_table(L, "nofollow",           channel_data->nofollow);
	push_to_table(L, "max_download_speed", channel_data->max_download_speed);
	lua_pushstring(L, "headers_to_send");
	lua_newtable(L);
	if (channel_data->headers_to_send &&
	    !LIST_EMPTY(channel_data->headers_to_send)) {
		struct dict_entry *entry;
		LIST_FOREACH(entry, channel_data->headers_to_send, next) {
			lua_pushstring(L, dict_entry_get_key(entry));
			lua_pushstring(L, dict_entry_get_value(entry));
			lua_settable(L, -3);
		}
	}
	lua_settable(L, -3);
}


/**
 * @brief Set channel options from Lua Table on stack top.
 *
 * Duplicate (COPY_DEST) channel_data's value if the channel option
 * is not set in the Table but is set in channel_data.
 * channel_free_options() will free() these values.
 *
 * @param L             The Lua state.
 * @param channel_data  channel_data_t to fill from Lua Table.
 *                      See include/channel_curl.h and lua_channel_open().
 */
static void channel_set_options(lua_State *L, channel_data_t *channel_data)
{
	get_from_table(L, "url",                channel_data->url, COPY_DEST);
	get_from_table(L, "cached_file",        channel_data->cached_file, COPY_DEST);
	get_from_table(L, "auth",               channel_data->auth, COPY_DEST);
	get_from_table(L, "request_body",       channel_data->request_body, COPY_DEST);
	get_from_table(L, "iface",              channel_data->iface, COPY_DEST);
	get_from_table(L, "dry_run",            channel_data->dry_run);
	get_from_table(L, "cafile",             channel_data->cafile, COPY_DEST);
	get_from_table(L, "sslkey",             channel_data->sslkey, COPY_DEST);
	get_from_table(L, "sslkeypassword",     channel_data->sslkeypassword, COPY_DEST);
	get_from_table(L, "sslcert",            channel_data->sslcert, COPY_DEST);
	get_from_table(L, "ciphers",            channel_data->ciphers, COPY_DEST);
	get_from_table(L, "tls_group",          channel_data->tls_group, COPY_DEST);
	get_from_table(L, "pinnedpubkey",       channel_data->pinnedpubkey, COPY_DEST);
	get_from_table(L, "info",               channel_data->info, COPY_DEST);
	get_from_table(L, "auth_token",         channel_data->auth_token, COPY_DEST);
	get_from_table(L, "content_type",       channel_data->content_type, COPY_DEST);
	get_from_table(L, "retry_sleep",        channel_data->retry_sleep);
	get_from_table(L, "method",             channel_data->method);
	get_from_table(L, "retries",            channel_data->retries);
	get_from_table(L, "low_speed_timeout",  channel_data->low_speed_timeout);
	get_from_table(L, "connection_timeout", channel_data->connection_timeout);
	get_from_table(L, "format",             channel_data->format);
	get_from_table(L, "debug",              channel_data->debug);
	get_from_table(L, "usessl",             channel_data->usessl);
	get_from_table(L, "strictssl",          channel_data->strictssl);
	get_from_table(L, "nocheckanswer",      channel_data->nocheckanswer);
	get_from_table(L, "nofollow",           channel_data->nofollow);
	char* max_download_speed = NULL;
	get_from_table(L, "max_download_speed", max_download_speed);
	if (max_download_speed) {
		channel_data->max_download_speed = (unsigned int)ustrtoull(max_download_speed, NULL, 10);
		if (errno)
			WARN("max-download-speed %s: ustrtoull failed",
			     max_download_speed);
		free(max_download_speed);
	}
	lua_getfield(L, -1, "proxy");
	if (lua_isstring(L, -1)) {
		channel_data->proxy = strnlen(lua_tostring(L, -1), 1) > 0
			? strdup(lua_tostring(L, -1)) : USE_PROXY_ENV;
	} else {
		channel_data->proxy = NULL;
	}
	lua_pop(L, 1);
}


/**
 * @brief Free set channel options.
 *
 * Free memory allocated by channel_set_options() to (string) options.
 *
 * @param channel_data  channel_data_t as in include/channel_curl.h.
 */
static void channel_free_options(channel_data_t *channel_data)
{
	/* Note: If ptr is NULL, no operation is performed as per MALLOC(3). */
	free(channel_data->url);
	free(channel_data->cached_file);
	free(channel_data->auth);
	free(channel_data->request_body);
	free(channel_data->auth_token);
	free((void *)channel_data->content_type);
	free(channel_data->iface);
	free(channel_data->cafile);
	free(channel_data->sslkey);
	free(channel_data->sslkeypassword);
	free(channel_data->sslcert);
	free(channel_data->ciphers);
	free(channel_data->tls_group);
	free(channel_data->pinnedpubkey);
	if (channel_data->proxy && channel_data->proxy != USE_PROXY_ENV) {
		free(channel_data->proxy);
	}
	free(channel_data->info);
}


/**
 * @brief Set HTTP headers from Lua Table on stack's top.
 *
 * @param  L          The Lua state.
 * @param  headers    Pointer to the headers dict.
 * @param  tablename  Stack-top Lua Table's header Subtable name.
 * @return true if headers set, false otherwise.
 */
static bool channel_set_header_options(lua_State *L, struct dict *headers,
				       const char *tablename)
{
	lua_getfield(L, -1, tablename);
	if (lua_isnil(L, -1) || lua_type(L, -1) != LUA_TTABLE) {
		lua_pop(L, 1);
		return false;
	}
	lua_pushnil(L);
	while (lua_next(L, -2) != 0) {
		if (lua_type(L, -1) == LUA_TSTRING &&
		    lua_type(L, -2) == LUA_TSTRING) {
			(void)dict_set_value(headers,
					     lua_tostring(L, -2),
					     lua_tostring(L, -1));
		}
		lua_pop(L, 1);
	}
	lua_pop(L, 1);
	return true;
}


/**
 * @brief Helper function actually executing a channel operation.
 *
 * See lua_channel_get() and lua_channel_put() for Lua
 * parameter and return values.
 *
 * @param L   The Lua state.
 * @param op  What channel operation to perform.
 */
static int channel_do_operation(lua_State *L, channel_method_t op)
{
	luaL_checktype(L, -1, LUA_TTABLE);
	udchannel *udc = (udchannel *)lua_touserdata(L, lua_upvalueindex(1));

	if (!udc->channel) {
		ERROR("Called GET/PUT channel operation on a closed channel.");
		lua_pushnil(L);
		lua_pushinteger(L, SERVER_EINIT);
		lua_newtable(L);
		return 3;
	}

	__attribute__((cleanup(channel_free_options))) channel_data_t channel_data = { 0 };
	(void)memcpy(&channel_data, udc->channel_data, sizeof(*udc->channel_data));
	channel_set_options(L, &channel_data);

	struct dict header_send;
	LIST_INIT(&header_send);
	/* Set HTTP headers as specified while channel creation. */
	if (udc->channel_data->headers_to_send) {
		struct dict_entry *entry;
		LIST_FOREACH(entry, udc->channel_data->headers_to_send, next) {
			(void)dict_insert_value(&header_send,
						dict_entry_get_key(entry),
						dict_entry_get_value(entry));
		}

	}
	/* Set HTTP headers as specified for this operation. */
	(void)channel_set_header_options(L, &header_send, "headers_to_send");
	channel_data.headers_to_send = &header_send;

	/* Setup received HTTP headers dict. */
	struct dict header_receive;
	LIST_INIT(&header_receive);
	channel_data.received_headers = &header_receive;

	lua_pop(L, 1);

	/*
	 * Perform the operation. This is blocking in the Lua realm, so release
	 * the Global Lua state Lock in order to not stall, e.g., concurrent IPC
	 * handling and progress reporting.
	 * Note: The channel must not be used or closed by another thread meanwhile.
	 */
	(void)pthread_mutex_unlock(&gL_lock);
	server_op_res_t result = map_channel_retcode(
	    op == CHANNEL_GET
		? udc->channel->get(udc->channel, (void *)&channel_data)
		: udc->channel->put(udc->channel, (void *)&channel_data));
	(void)pthread_mutex_lock(&gL_lock);

	/* Assemble result for passing back to the Lua realm. */
	push_result(L, result);
	lua_pushinteger(L, result);
	lua_newtable(L);
	push_to_table(L, "http_response_code", channel_data.http_response_code);
	push_to_table(L, "format",             channel_data.format);
	if (channel_data.format == CHANNEL_PARSE_JSON) {
		lua_pushstring(L, "json_reply");
		if (!channel_data.json_reply ||
			!json_to_table(L, channel_data.json_reply)) {
			lua_pushnil(L);
		}
		lua_settable(L, -3);

		if (channel_data.json_reply &&
			json_object_put(channel_data.json_reply) != 1) {
			ERROR("JSON object should be freed but was not.");
		}
	}
	if (channel_data.format == CHANNEL_PARSE_RAW) {
		lua_pushstring(L, "raw_reply");
		if (!channel_data.raw_reply) {
			lua_pushnil(L);
		} else {
			lua_pushstring(L, channel_data.raw_reply);
			free(channel_data.raw_reply);
		}
		lua_settable(L, -3);
	}

	lua_pushstring(L, "received_headers");
	lua_newtable(L);
	if (!LIST_EMPTY(channel_data.received_headers)) {
		struct dict_entry *entry;
		LIST_FOREACH(entry, channel_data.received_headers, next) {
			lua_pushstring(L, dict_entry_get_key(entry));
			lua_pushstring(L, dict_entry_get_value(entry));
			lua_settable(L, -3);
		}
	}
	lua_settable(L, -3);
	dict_drop_db(&header_send);
	dict_drop_db(&header_receive);

	return 3;
}


/**
 * @brief GET from remote server.
 *
 * @param  [Lua] Channel options Lua Table.
 * @return [Lua] True, or, in case of error, nil.
 *         [Lua] A suricatta.status value.
 *         [Lua] Operation result Table.
 */
static int lua_channel_get(lua_State *L)
{
	return channel_do_operation(L, CHANNEL_GET);
}


/**
 * @brief PUT to remote server.
 *
 * @param  [Lua] Channel options Lua Table.
 * @return [Lua] True, or, in case of error, nil.
 *         [Lua] A suricatta.status value.
 *         [Lua] Operation result Table.
 */
static int lua_channel_put(lua_State *L)
{
	return channel_do_operation(L, CHANNEL_PUT);
}


/**
 * @brief Get SWUpdate's temporary working directory.
 *
 * @return [Lua] TMPDIR String.
 */
static int lua_suricatta_get_tmpdir(lua_State *L)
{
	lua_pushstring(L, get_tmpdir());
	return 1;
}


/**
 * @brief Callback to check for (download) cancellation on server.
 *
 * Run the Lua equivalent of the dwlwrdata callback function
 * (see channel_data_t in include/channel_curl.h) to decide
 * on whether an installation should be cancelled while the
 * download phase.
 *
 * The Lua function must have been registered as with the
 * "regular" suricatta interface functions.
 *
 * Note: This callback runs on the Lua thread having called
 * suricatta.{install,download}(), so that it's safe to use that Lua
 * state here to check for cancellation, mutex'd with other Lua callbacks.
 *
 * @return size * nmemb to continue downloading, != size * nmemb to cancel
 */
static size_t check_cancel_callback(char *streamdata, size_t size, size_t nmemb, void *data)
{
	channel_data_t *channel_data = (channel_data_t *)data;
	callback_data_t *callback_data = (callback_data_t *)channel_data->user;

	if (callback_data->lua_check_cancel_func != SURICATTA_FUNC_NULL) {
		(void)pthread_mutex_lock(&gL_lock);
		int top = lua_gettop(callback_data->L);
		int result = call_lua_func(callback_data->L,
					   callback_data->lua_check_cancel_func, 0);
		lua_settop(callback_data->L, top);
		(void)pthread_mutex_unlock(&gL_lock);
		if (result == SERVER_UPDATE_CANCELED) {
			return 0;
		}
	}

#ifdef CONFIG_MENDER_ARTIFACT
	if (callback_data->unwrap) {
		/* An error page is no artifact, the channel reports the HTTP error. */
		if (channel_data->http_response_code >= 400) {
			return size * nmemb;
		}
		if (mender_artifact_feed(callback_data->unwrap, streamdata,
					 size * nmemb) != 0) {
			return 0;
		}
		return size * nmemb;
	}
#endif

	if (callback_data->fdout != -1) {
		if (copy_write(&callback_data->fdout, streamdata, size * nmemb) != 0) {
			return 0;
		}
	}

	return size * nmemb;
}


#ifdef CONFIG_MENDER_ARTIFACT
/**
 * @brief Write the payload of an unwrapped artifact to its destination.
 *
 * The destination is the file of suricatta.download(), or the installer
 * for suricatta.install().
 */
static int unwrap_payload_callback(void *priv, const void *buf, size_t len)
{
	callback_data_t *callback_data = (callback_data_t *)priv;

	if (callback_data->fdout != -1) {
		return copy_write(&callback_data->fdout, buf, len) != 0 ? -EIO : 0;
	}
	if (ipc_send_data(callback_data->ipcfd, (char *)buf, (int)len) < 0) {
		ERROR("Writing into SWUpdate IPC stream failed.");
		return -EIO;
	}
	return 0;
}


/**
 * @brief Set up unwrapping of the download, if requested.
 *
 * The operation Table on stack top may have the field
 *   unwrap = { format = "mender", payload_type = "swu", device_type = "..." }
 * payload_type defaults to "swu", device_type is not checked if not given.
 *
 * @return 0 if not requested, 1 if set up, -1 on error.
 */
static int unwrap_setup(lua_State *L, callback_data_t *callback_data)
{
	struct mender_artifact_cfg cfg = {
		.payload_type = "swu",
		.payload = unwrap_payload_callback,
		.priv = callback_data,
	};
	const char *format;
	int ret = -1;

	lua_getfield(L, -1, "unwrap");
	if (lua_isnil(L, -1)) {
		lua_pop(L, 1);
		return 0;
	}
	if (!lua_istable(L, -1)) {
		ERROR("Field 'unwrap' must be a Table.");
		goto out;
	}
	lua_getfield(L, -1, "format");
	format = lua_tostring(L, -1);
	if (!format || strcmp(format, "mender") != 0) {
		ERROR("Unknown unwrap format '%s'.", format ? format : "");
		lua_pop(L, 1);
		goto out;
	}
	lua_pop(L, 1);
	lua_getfield(L, -1, "payload_type");
	if (lua_type(L, -1) == LUA_TSTRING) {
		cfg.payload_type = lua_tostring(L, -1);
	}
	lua_getfield(L, -2, "device_type");
	if (lua_type(L, -1) == LUA_TSTRING) {
		cfg.device_type = lua_tostring(L, -1);
	}
	/* The strings are copied. */
	callback_data->unwrap = mender_artifact_new(&cfg);
	lua_pop(L, 2);
	if (!callback_data->unwrap) {
		ERROR("Cannot set up the Mender Artifact unwrapper.");
		goto out;
	}
	ret = 1;
out:
	lua_pop(L, 1);
	return ret;
}


/**
 * @brief Open the installer stream for the unwrapped payload.
 *
 * Done here as the channel cannot send the download as it is.
 */
static int unwrap_ipc_start(channel_data_t *channel_data)
{
	struct swupdate_request req;
	int fd = -1;

	swupdate_prepare_req(&req);
	req.dry_run = channel_data->dry_run;
	req.source = channel_data->source;
	if (channel_data->info) {
		strncpy(req.info, channel_data->info, sizeof(req.info) - 1);
		req.len = strlen(req.info);
	}
	for (int retries = 3; retries >= 0; retries--) {
		fd = ipc_inst_start_ext(&req, sizeof(req));
		if (fd > 0) {
			break;
		}
		sleep(1);
	}
	if (fd < 0) {
		ERROR("Cannot open SWUpdate IPC stream: %s", strerror(errno));
	}
	return fd;
}
#endif


/**
 * @brief IPC wait callback storing error messages into journal.
 *
 * Callback function for ipc_wait_for_complete() as in ipc/network_ipc.c
 * that appends error messages to the journal returned as installation result.
 *
 * @param  msg  IPC message.
 * @return 0, however not checked by ipc_wait_for_complete().
 */
static int ipc_wait_for_complete_cb(ipc_message *msg)
{
	if (strncmp(msg->data.status.desc, "ERROR", 5) == 0) {
		int lines = (ipc_journal == NULL ? 0 : count_string_array(ipc_journal)) + 2;
		const char **tmp = reallocarray(ipc_journal, lines, sizeof(char*));
		if (!tmp) {
			ERROR("Cannot (re-)allocate IPC journal memory.");
			return 0;
		}
		ipc_journal = tmp;
		ipc_journal[lines - 2] = strndup(msg->data.status.desc, PRINFOSIZE);
		ipc_journal[lines - 1] = NULL;
	}
	return 0;
}


/* Cleanup handler: release the progress queue mutex on cancellation */
static void progress_msgq_unlock(void *lock)
{
	(void)pthread_mutex_unlock((pthread_mutex_t *)lock);
}

/**
 * @brief Thread offloading collected progress messages to the server.
 *
 * Note: Progress is reported to the server using a dedicated
 * Lua thread as the "original" suricatta Lua state is suspended in
 * the call to suricatta.{install,download}().
 *
 * @see progress_collector_thread().
 *
 * @param  data  Pointer to a callback_data_t structure.
 */
static void *progress_offloader_thread(void *data)
{
	callback_data_t *thread_data = (callback_data_t *)data;

	while (true) {
		(void)pthread_mutex_lock(thread_data->progress_msgq_lock);
		if (STAILQ_EMPTY(&thread_data->progress_msgq)) {
			/*
			 * Wait until a message is queued. pthread_cond_wait() is
			 * the cancellation point on an empty progress message
			 * queue: if cancelled, it returns with the mutex locked,
			 * the cleanup handler releases it.
			 */
			pthread_cleanup_push(progress_msgq_unlock, thread_data->progress_msgq_lock);
			while (STAILQ_EMPTY(&thread_data->progress_msgq))
				(void)pthread_cond_wait(thread_data->progress_msgq_cond,
							thread_data->progress_msgq_lock);
			pthread_cleanup_pop(1);
		} else {
			(void)pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL);
			struct msgq_data_t *qitem = STAILQ_FIRST(
			    &thread_data->progress_msgq);
			struct progress_msg *message = &qitem->entry;

			(void)pthread_mutex_lock(&gL_lock);
			int top = lua_gettop(gL_progress);
			lua_newtable(gL_progress);
			push_to_table(gL_progress, "apiversion",  message->apiversion);
			push_to_table(gL_progress, "status",      message->status);
			push_to_table(gL_progress, "dwl_percent", message->dwl_percent);
			push_to_table(gL_progress, "dwl_kbytes",  message->dwl_bytes / 1024);
			push_to_table(gL_progress, "nsteps",      message->nsteps);
			push_to_table(gL_progress, "cur_step",    message->cur_step);
			push_to_table(gL_progress, "cur_percent", message->cur_percent);
			push_to_table(gL_progress, "cur_image",   (char*)message->cur_image);
			push_to_table(gL_progress, "hnd_name",    (char*)message->hnd_name);
			push_to_table(gL_progress, "source",      message->source);
			push_to_table(gL_progress, "info",        (char*)message->info);
			if (message->infolen > 0) {
				lua_pushstring(gL_progress, "jsoninfo");
				struct json_object *json_root = json_tokener_parse(
				    message->info);
				if (!json_root ||
				    !json_to_table(gL_progress, json_root)) {
					lua_pushnil(gL_progress);
				}
				if (json_root && json_object_put(json_root) != 1) {
					ERROR("Progress JSON object should be freed but was not.");
				}
				lua_settable(gL_progress, -3);
			}
			STAILQ_REMOVE_HEAD(&thread_data->progress_msgq, entries);
			free(qitem);
			(void)pthread_mutex_unlock(thread_data->progress_msgq_lock);
			(void)call_lua_func(gL_progress, SURICATTA_FUNC_CALLBACK_PROGRESS, 1);
			lua_settop(gL_progress, top);
			(void)pthread_mutex_unlock(&gL_lock);
			(void)pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, NULL);

			if (thread_data->drain_progress_msgq == false) {
				/* Accept cancellation if messages mustn't be flushed completely. */
				(void)pthread_testcancel();
			}
		}
	}
	return NULL;
}


/**
 * @brief Cleanup handler for the progress messages collector thread.
 *
 * Closes the progress socket file descriptor on thread cancellation.
 *
 * @param pfd  Pointer to the progress file descriptor.
 */
static void progress_collector_thread_cleanup(void *pfd)
{
	/* Just close it, ignoring errors. */
	(void)close(*(int *)pfd);
}


/**
 * @brief Thread collecting progress messages for offload by another thread.
 *
 * @see progress_offloader_thread().
 *
 * @param  data  Pointer to a callback_data_t structure.
 */
static void *progress_collector_thread(void *data)
{
	callback_data_t *thread_data = (callback_data_t *)data;
	struct progress_msg message;
	int progress_fd = -1;

	pthread_cleanup_push(progress_collector_thread_cleanup, (void *)&progress_fd);

	while (true) {
		if (progress_fd < 0) {
			if ((progress_fd = progress_ipc_connect(true)) < 0) {
				usleep(250000);
				continue;
			}
		}

		if (progress_ipc_receive(&progress_fd, &message) <= 0) {
			continue;
		}

		/* Null-terminate progress message strings. */
		if (message.infolen > 0) {
			if (message.infolen > sizeof(message.info) - 1) {
				message.infolen = sizeof(message.info) - 1;
			}
		}
		message.info[message.infolen] = '\0';
		message.hnd_name[sizeof(message.hnd_name) - 1] = '\0';
		message.cur_image[sizeof(message.cur_image) - 1] = '\0';

		struct msgq_data_t *qentry = malloc(sizeof(struct msgq_data_t));
		if (!qentry) {
			ERROR("Cannot allocate progress message, dropped.");
			continue;
		}
		(void)memcpy(&qentry->entry, &message, sizeof(struct progress_msg));
		(void)pthread_mutex_lock(thread_data->progress_msgq_lock);
		STAILQ_INSERT_TAIL(&thread_data->progress_msgq, qentry, entries);
		(void)pthread_cond_signal(thread_data->progress_msgq_cond);
		(void)pthread_mutex_unlock(thread_data->progress_msgq_lock);
	}

	pthread_cleanup_pop(1);
	return NULL;
}


/**
 * @brief Helper function to cancel and join (progress) threads.
 *
 * @param thread       Pointer to thread's pthread_t.
 * @param thread_name  Name of the thread.
 */
static void join_progress_threads(pthread_t *thread, const char *thread_name)
{
	if (pthread_cancel(*thread) != 0) {
		ERROR("Cannot enqueue %s thread cancellation.", thread_name);
	} else {
		void *join_result;
		if (pthread_join(*thread, &join_result) != 0) {
			ERROR("Thread join on %s thread failed!", thread_name);
		}
		if (join_result != PTHREAD_CANCELED) {
			ERROR("Thread %s terminated deliberately.", thread_name);
		}
	}
}


/**
 * @brief Installation helper doing the installation heavy lifting.
 *
 * @param  [Lua] Channel options Lua Table plus channel={channel} attribute.
 * @return [Lua] True, or, in case of error, nil.
 *         [Lua] A suricatta.status value.
 *         [Lua] Table with messages in case of error, else empty Table.
 *         [Lua] Table with HTTP response code and headers.
 * @see lua_suricatta_{install,download}() for parameter details.
 *
 * @param  L      The Lua state.
 * @param  fdout  File descriptor to save artifact to, or -1 for IPC.
 */
static void do_install(lua_State *L, int fdout)
{
	__attribute__((cleanup(channel_free_options))) channel_data_t channel_data = { 0 };
	callback_data_t callback_data = {
		.L = L,
		.fdout = fdout,
#ifdef CONFIG_MENDER_ARTIFACT
		.ipcfd = -1,
#endif
	};

	lua_getfield(L, -1, "channel");
	if (!lua_istable(L, -1) || (lua_getmetatable(L, -1) == 0)) {
		ERROR("Channel table does not have metatable.");
		lua_pop(L, 2);
		goto error;
	}
	lua_getfield(L, -1, "__getchannel");
	if (!lua_isfunction(L, -1)) {
		ERROR("Channel metatable does not have __getchannel() function.");
		lua_pop(L, 4);
		goto error;
	}
	if (lua_pcall(L, 0, 1, 0) != LUA_OK) {
		ERROR("Error processing channel metatable: %s", lua_tostring(L, -1));
		lua_pop(L, 3 + 1);
		goto error;
	}
	udchannel *udc = (udchannel *)lua_touserdata(L, -1);
	if (!udc || !udc->channel || !udc->channel_data) {
		ERROR("Called install/download on a closed channel.");
		lua_pop(L, 3 + 1);
		goto error;
	}
	(void)memcpy(&channel_data, udc->channel_data, sizeof(*udc->channel_data));
	lua_pop(L, 3);
	channel_set_options(L, &channel_data);
	get_from_table(L, "drain_messages", callback_data.drain_progress_msgq);
#ifdef CONFIG_MENDER_ARTIFACT
	if (unwrap_setup(L, &callback_data) < 0) {
		lua_pop(L, 1);
		goto error;
	}
#endif
	lua_pop(L, 1);

	channel_data.noipc = fdout == -1 ? false : true;
	channel_data.user = (void *)&callback_data;
#ifdef CONFIG_MENDER_ARTIFACT
	if (callback_data.unwrap) {
		/* Only the payload goes to the installer, sent from here. */
		channel_data.noipc = true;
		if (fdout == -1) {
			callback_data.ipcfd = unwrap_ipc_start(&channel_data);
			if (callback_data.ipcfd < 0) {
				goto error;
			}
		}
	}
#endif

	/* Setup Lua callback function to call in check_cancel_callback(). */
	channel_data.dwlwrdata = check_cancel_callback;
	callback_data.lua_check_cancel_func = SURICATTA_FUNC_NULL;
	if (push_registered_lua_func(L, SURICATTA_FUNC_CALLBACK_CHECK_CANCEL)) {
		lua_pop(L, 1);
		callback_data.lua_check_cancel_func = SURICATTA_FUNC_CALLBACK_CHECK_CANCEL;
	}

	/* Setup progress message handling threads and Lua callback function. */
	pthread_mutex_t _progress_msgq_lock;
	pthread_cond_t _progress_msgq_cond;
	pthread_t _thread_progress_collector;
	pthread_t _thread_progress_offloader;
	if (push_registered_lua_func(L, SURICATTA_FUNC_CALLBACK_PROGRESS)) {
		lua_pop(L, 1);

		/* Initialize progress messages (tail) queue. */
		STAILQ_INIT(&callback_data.progress_msgq);

		/* Initialize progress messages (tail) queue synchronization mutex. */
		if (pthread_mutex_init(&_progress_msgq_lock, NULL)) {
			ERROR("Error creating progress message queue mutex.");
			goto error;
		}
		callback_data.progress_msgq_lock = &_progress_msgq_lock;
		if (pthread_cond_init(&_progress_msgq_cond, NULL)) {
			ERROR("Error creating progress message queue condition.");
			goto error;
		}
		callback_data.progress_msgq_cond = &_progress_msgq_cond;

		/* Spawn threads handling progress notification to server. */
		if (pthread_create(&_thread_progress_collector, NULL,
				   progress_collector_thread,
				   &callback_data) != 0) {
			ERROR("Error starting progress message handling threads.");
			goto error;
		}
		if (pthread_create(&_thread_progress_offloader, NULL,
				   progress_offloader_thread,
				   &callback_data) != 0) {
			ERROR("Error starting progress message handling threads.");
			join_progress_threads(&_thread_progress_collector, "progress_collector");
			while (!STAILQ_EMPTY(&callback_data.progress_msgq)) {
				struct msgq_data_t *entry = STAILQ_FIRST(
				    &callback_data.progress_msgq);
				STAILQ_REMOVE_HEAD(&callback_data.progress_msgq, entries);
				free(entry);
			}
			goto error;
		}
		callback_data.thread_collector = &_thread_progress_collector;
		callback_data.thread_offloader = &_thread_progress_offloader;
	}

	/* Setup received HTTP headers dict. */
	struct dict received_headers;
	LIST_INIT(&received_headers);
	channel_data.received_headers = &received_headers;

	/*
	 * As being blocked in the Lua realm, release the Global Lua state Lock
	 * so that the progress offloader thread, the channel's cancel callback,
	 * and the IPC thread can run.
	 */
	(void)pthread_mutex_unlock(&gL_lock);
	server_op_res_t result = map_channel_retcode(
	    udc->channel->get_file(udc->channel, (void *)&channel_data));
#ifdef CONFIG_MENDER_ARTIFACT
	if (callback_data.unwrap) {
		/*
		 * The end of the payload is sent only if the whole artifact
		 * is valid, else the installer gets a truncated SWU and fails.
		 */
		if (result == SERVER_OK &&
		    mender_artifact_finish(callback_data.unwrap) != 0) {
			ERROR("Invalid Mender Artifact, update discarded.");
			result = SERVER_EERR;
		}
		if (callback_data.ipcfd >= 0) {
			(void)close(callback_data.ipcfd);
			callback_data.ipcfd = -1;
		}
	}
#endif
	RECOVERY_STATUS iresult = (RECOVERY_STATUS)ipc_wait_for_complete(
	    ipc_wait_for_complete_cb);

	/* Clean up the progress message handling threads and queue. */
	if (callback_data.thread_collector && callback_data.thread_offloader) {
		join_progress_threads(callback_data.thread_offloader, "progress_offloader");
		join_progress_threads(callback_data.thread_collector, "progress_collector");

		while (!STAILQ_EMPTY(&callback_data.progress_msgq)) {
			struct msgq_data_t *entry = STAILQ_FIRST(
			    &callback_data.progress_msgq);
			STAILQ_REMOVE_HEAD(&callback_data.progress_msgq, entries);
			free(entry);
		}
	}
	/*
	 * Re-acquire the Global Lua state Lock only after the progress threads
	 * have been joined.
	 */
	(void)pthread_mutex_lock(&gL_lock);

	if (result == SERVER_OK) {
		result = iresult == FAILURE ? SERVER_EERR : SERVER_OK;
	}
	push_result(L, result);
	lua_pushinteger(L, result);
	lua_newtable(L);
	if (ipc_journal) {
		const char **iter = ipc_journal;
		while (*iter != NULL) {
			lua_pushstring(L, *iter);
			lua_rawseti(L, -2, (int)lua_rawlen(L, -2) + 1);
			iter++;
		}
		free_string_array((char **)ipc_journal);
		ipc_journal = NULL;
	}

	lua_newtable(L);
	push_to_table(L, "http_response_code", channel_data.http_response_code);
#ifdef CONFIG_MENDER_ARTIFACT
	if (callback_data.unwrap && mender_artifact_name(callback_data.unwrap)) {
		push_to_table(L, "artifact_name", mender_artifact_name(callback_data.unwrap));
	}
#endif
	lua_pushstring(L, "received_headers");
	lua_newtable(L);
	if (!LIST_EMPTY(channel_data.received_headers)) {
		struct dict_entry *entry;
		LIST_FOREACH(entry, channel_data.received_headers, next) {
			lua_pushstring(L, dict_entry_get_key(entry));
			lua_pushstring(L, dict_entry_get_value(entry));
			lua_settable(L, -3);
		}
	}
	lua_settable(L, -3);
	dict_drop_db(&received_headers);

	goto done;
error:
	lua_pushnil(L);
	lua_pushinteger(L, SERVER_EINIT);
	lua_newtable(L);
	lua_newtable(L);
done:
#ifdef CONFIG_MENDER_ARTIFACT
	if (callback_data.ipcfd >= 0) {
		(void)close(callback_data.ipcfd);
	}
	mender_artifact_free(callback_data.unwrap);
#endif
	if (callback_data.progress_msgq_cond) {
		if (pthread_cond_destroy(callback_data.progress_msgq_cond) != 0) {
			ERROR("Condition deallocation for progress message queue failed!");
		}
	}
	if (callback_data.progress_msgq_lock) {
		if (pthread_mutex_destroy(callback_data.progress_msgq_lock) != 0) {
			ERROR("Mutex deallocation for progress message queue failed!");
		}
	}
}


/**
 * @brief Install an update artifact from remote server or local file.
 *
 * For installing a local update artifact file, the url Table field should
 * read file:///path/to/file.swu. For downloading *and* installing an update
 * artifact, the url should read, e.g., https://artifacts.io/update.swu.
 * Note that this file is to be deleted, if applicable, from the Lua realm.
 *
 * @param  [Lua] Channel options Lua Table plus mandatory channel={channel} attribute.
 * @return [Lua] True, or, in case of error, nil.
 *         [Lua] A suricatta.status value.
 *         [Lua] Table with messages in case of error, else empty Table.
 *         [Lua] Table with HTTP response codes and headers.
 */
static int lua_suricatta_install(lua_State *L)
{
	luaL_checktype(L, -1, LUA_TTABLE);
	do_install(L, -1);
	return 4;
}


/**
 * @brief Download an update artifact from remote server (w/o installing it).
 *
 * @param  [Lua] Download channel options Lua Table plus mandatory channel={channel} attribute.
 * @param  [Lua] Output local file name
 * @return [Lua] True, or, in case of error, nil.
 *         [Lua] A suricatta.status value.
 *         [Lua] Table with messages in case of error, else empty Table.
 *         [Lua] Table with HTTP response codes and headers.
 */
static int lua_suricatta_download(lua_State *L)
{
	luaL_checktype(L, -1, LUA_TSTRING);
	luaL_checktype(L, -2, LUA_TTABLE);
	DEBUG("Saving artifact to %s", luaL_checkstring(L, -1));
	int fdout = open(luaL_checkstring(L, -1), O_CREAT | O_WRONLY | O_TRUNC,
			 S_IRUSR | S_IWUSR | S_IRGRP | S_IWGRP);
	if (fdout == -1) {
		ERROR("Cannot open %s for writing.", luaL_checkstring(L, -1));
		lua_pop(L, 2);
		lua_pushnil(L);
		lua_pushinteger(L, SERVER_EINIT);
		lua_newtable(L);
		lua_newtable(L);
		return 4;
	}
	lua_pop(L, 1);
	do_install(L, fdout);
	(void)close(fdout);
	return 4;
}


/**
 * @brief Helper to push channel closure to Lua stack.
 *
 * Helper function to push the channel's closure variables 'channel' and
 * 'channel_data' (via udchannel) to Lua's stack to allow C functions not
 * in the channel's closure domain to access them via lua_touserdata().
 *
 * @return [Lua] udchannel.
 */
static int push_channel_closure(lua_State *L)
{
	udchannel *udc = lua_touserdata(L, lua_upvalueindex(1));
	udchannel *tgt = lua_newuserdata(L, sizeof(udchannel));
	*tgt = *udc;
	luaL_checktype(L, -1, LUA_TUSERDATA);
	return 1;
}


/**
 * @brief Helper function deallocating a channel.
 * @param channel       Channel to close.
 * @param channel_data  Channel data as per include/channel_curl.h.
 */
static void do_channel_close(channel_t *channel, channel_data_t *channel_data)
{
	if (channel) {
		(void)channel->close(channel);
		free(channel);
		channel = NULL;
	}

	if (channel_data) {
		channel_free_options(channel_data);

		if (channel_data->headers_to_send) {
			dict_drop_db(channel_data->headers_to_send);
			free(channel_data->headers_to_send);
		}

		free(channel_data);
		channel_data = NULL;
	}
}


/**
 * @brief Close channel to remote server.
 */
static int lua_channel_close(lua_State *L)
{
	udchannel *udc = (udchannel *)lua_touserdata(L, lua_upvalueindex(1));
	if (!udc->channel && !udc->channel_data) {
		ERROR("Called CLOSE operation on a closed channel.");
		return 0;
	}
	do_channel_close(udc->channel, udc->channel_data);
	/* get, put and close share udc: a later call must see it closed */
	udc->channel = NULL;
	udc->channel_data = NULL;
	return 0;
}


/**
 * @brief Open channel to remote server.
 *
 * @param  [Lua] Lua Table with Channel defaults.
 *               See channel_set_options() and include/channel_curl.h.
 * @return [Lua] True, or, in case of error, nil.
 *         [Lua] Channel operations Table, empty Table in case of error.
 */
static int lua_channel_open(lua_State *L)
{
	luaL_checktype(L, -1, LUA_TTABLE);

	channel_t *channel = NULL;
	channel_data_t *channel_data = malloc(sizeof(*channel_data));
	if (!channel_data) {
		ERROR("Cannot allocate channel memory.");
		goto failure;
	}
	(void)memcpy(channel_data, &channel_data_defaults, sizeof(*channel_data));

	/* Set common options selectively overridable in channel operations. */
	channel_set_options(L, channel_data);

	channel_data->headers_to_send = malloc(sizeof(struct dict));
	if (!channel_data->headers_to_send) {
		ERROR("Cannot allocate channel header memory.");
		goto failure;
	}

	/* Set global default HTTP header options for channel. */
	LIST_INIT(channel_data->headers_to_send);
	(void)channel_set_header_options(L, channel_data->headers_to_send,
					 "headers_to_send");

	lua_pop(L, 1);

	luaL_Reg lua_funcs_channel[] = {
		{ "get",   lua_channel_get   },
		{ "put",   lua_channel_put   },
		{ "close", lua_channel_close },
		{ NULL, NULL }
	};

	channel = channel_new();
	if (!channel) {
		ERROR("Cannot allocate new channel memory.");
		goto failure;
	}

	channel_op_res_t result = channel->open(channel, channel_data);
	if (result != CHANNEL_OK) {
		ERROR("Cannot open channel.");
		goto failure;
	}

	lua_pushboolean(L, true);
	lua_newtable(L);

	lua_pushstring(L, "options");
	channel_push_options(L, channel_data);
	lua_settable(L, -3);

	udchannel *udc = lua_newuserdata(L, sizeof(udchannel));
	udc->channel = channel;
	udc->channel_data = channel_data;
	lua_pushvalue(L, -1);
	lua_insert(L, -3);
	luaL_setfuncs(L, lua_funcs_channel, 1);
	lua_insert(L, -2);
	lua_pushcclosure(L, push_channel_closure, 1);
	lua_createtable(L, 0, 1);
	lua_insert(L, -2);
	lua_setfield(L, -2, "__getchannel");
	lua_setmetatable(L, -2);
	return 2;

failure:
	do_channel_close(channel, channel_data);
	lua_pushnil(L);
	lua_newtable(L);
	return 2;
}

/**
 * @brief Escape a String to proper JSON.
 *
 * The result is the JSON string content, i.e., without the enclosing double
 * quotes, so that it can be embedded into JSON text being assembled.
 *
 * @param  [Lua] String to escape to proper JSON.
 * @return [Lua] Escaped JSON string, or nil on error
 */
static int lua_json_escape(lua_State *L)
{
	size_t input_len = 0;
	const char *input = lua_tolstring(L, 1, &input_len);
	if (!input || input_len >= INT_MAX) {
		lua_pushnil(L);
		return 1;
	}

	json_object *jobj = json_object_new_string_len(input, (int)input_len);
	if (!jobj) {
		lua_pushnil(L);
		return 1;
	}

	const char *estr = json_object_to_json_string_ext(jobj,
							  JSON_C_TO_STRING_PLAIN |
							  JSON_C_TO_STRING_NOSLASHESCAPE);
	if (!estr) {
		json_object_put(jobj);
		lua_pushnil(L);
		return 1;
	}

	size_t len = strlen(estr);
	if (len >= 2 && estr[0] == '"' && estr[len - 1] == '"') {
		lua_pushlstring(L, estr + 1, len - 2);
	} else {
		lua_pushstring(L, estr);
	}
	json_object_put(jobj);
	return 1;
}

/**
 * @brief Validate whether a String is proper JSON.
 *
 * Data other than JSON whitespace (RFC 8259, Section 2) trailing a
 * complete JSON value, e.g., `{ "a": 1 } junk`, renders the input invalid.
 *
 * @param  [Lua] String to validate.
 * @return [Lua] True if the input is valid JSON, false otherwise.
 */
static int lua_json_validate(lua_State *L)
{
	size_t input_len = 0;
	const char *input = lua_tolstring(L, 1, &input_len);
	if (!input || input_len >= INT_MAX) {
		lua_pushboolean(L, false);
		return 1;
	}

	struct json_tokener *tokener = json_tokener_new();
	if (!tokener) {
		lua_pushboolean(L, false);
		return 1;
	}
	json_object *jobj = json_tokener_parse_ex(tokener, input, (int)input_len + 1);
	enum json_tokener_error jerr = json_tokener_get_error(tokener);
	size_t parse_end = json_tokener_get_parse_end(tokener);
	json_tokener_free(tokener);
	json_object_put(jobj);

	/*
	 * json-c stops right after a complete JSON value, explicitly skip valid
	 * trailing JSON whitespace, if any.
	 */
	while (parse_end < input_len &&
	       (input[parse_end] == ' ' || input[parse_end] == '\t' ||
		input[parse_end] == '\n' || input[parse_end] == '\r'))
		parse_end++;
	lua_pushboolean(L, jerr == json_tokener_success && parse_end >= input_len);
	return 1;
}

/**
 * @brief Test whether a bootloader is currently set.
 *
 * @param  [Lua] Name of bootloader to test for being currently set.
 * @return [Lua] True if given name is the currently set bootloader, false otherwise.
 */
static int lua_bootloader_is(lua_State *L)
{
	lua_pushboolean(L, is_bootloader(luaL_checkstring(L, -1)));
	return 1;
}

/**
 * @brief Get currently set bootloader's name.
 *
 * @return [Lua] Name of currently set bootloader.
 */
static int lua_bootloader_get(lua_State *L)
{
	(void)lua_pushstring(L, get_bootloader());
	return 1;
}

/**
 * @brief Get value of a bootloader environment variable.
 *
 * @param  [Lua] Name of the bootloader environment variable to get value of.
 * @return [Lua] Value of the bootloader environment variable.
 */
static int lua_bootloader_env_get(lua_State *L)
{
	char* value = bootloader_env_get(luaL_checkstring(L, -1));
	(void)lua_pushstring(L, value);
	free(value);
	return 1;
}

/**
 * @brief Set value of a bootloader environment variable.
 *
 * @param  [Lua] Name of the bootloader environment variable to set.
 * @param  [Lua] Value to set the bootloader environment variable to.
 * @return [Lua] True, or, in case of error, nil.
 */
static int lua_bootloader_env_set(lua_State *L)
{
	bootloader_env_set(luaL_checkstring(L, -2), luaL_checkstring(L, -1)) == 0
		? lua_pushboolean(L, true)
		: lua_pushnil(L);
	return 1;
}

/**
 * @brief Drop a bootloader environment variable.
 *
 * @param  [Lua] Name of the bootloader environment variable to drop.
 * @return [Lua] True, or, in case of error, nil.
 */
static int lua_bootloader_env_unset(lua_State *L)
{
	bootloader_env_unset(luaL_checkstring(L, -1)) == 0
		? lua_pushboolean(L, true)
		: lua_pushnil(L);
	return 1;
}

/**
 * @brief Get a SWUpdate variable.
 *
 * SWUpdate variables are stored by libubootenv, in a namespace of its
 * configuration (see "namespace-vars" and "fwenv-config-location").
 *
 * @param  [Lua] Name of the variable.
 * @param  [Lua] Namespace (optional, default: "namespace-vars").
 * @return [Lua] Value of the variable, or nil if not set or on error.
 */
static int lua_vars_get(lua_State *L)
{
	char *value = swupdate_vars_get(luaL_checkstring(L, 1), luaL_optstring(L, 2, NULL));

	if (value) {
		lua_pushstring(L, value);
		free(value);
	} else {
		lua_pushnil(L);
	}
	return 1;
}

/**
 * @brief Set a SWUpdate variable.
 *
 * @param  [Lua] Name of the variable.
 * @param  [Lua] Value of the variable.
 * @param  [Lua] Namespace (optional, default: "namespace-vars").
 * @return [Lua] True, or, in case of error, nil.
 */
static int lua_vars_set(lua_State *L)
{
	swupdate_vars_set(luaL_checkstring(L, 1), luaL_checkstring(L, 2),
			  luaL_optstring(L, 3, NULL)) == 0
		? lua_pushboolean(L, true)
		: lua_pushnil(L);
	return 1;
}

/**
 * @brief Drop a SWUpdate variable.
 *
 * @param  [Lua] Name of the variable.
 * @param  [Lua] Namespace (optional, default: "namespace-vars").
 * @return [Lua] True, or, in case of error, nil.
 */
static int lua_vars_unset(lua_State *L)
{
	swupdate_vars_unset(luaL_checkstring(L, 1), luaL_optstring(L, 2, NULL)) == 0
		? lua_pushboolean(L, true)
		: lua_pushnil(L);
	return 1;
}

/**
 * @brief Set multiple bootloader environment variables from local file.
 *
 * @param  [Lua] Path to local file in format `<variable>=<value>`.
 * @return [Lua] True, or, in case of error, nil.
 */
static int lua_bootloader_env_apply(lua_State *L)
{
	bootloader_apply_list(luaL_checkstring(L, -1)) == 0
		? lua_pushboolean(L, true)
		: lua_pushnil(L);
	return 1;
}

/**
 * @brief Get update state from persistent storage (bootloader).
 *
 * @return [Lua] One of pstate's enum values.
 */
static int lua_pstate_get(lua_State *L)
{
	update_state_t state = get_state();
	lua_pushinteger(L, is_valid_state(state) ? (int)state : STATE_ERROR);
	return 1;
}


/**
 * @brief Save update state to persistent storage (bootloader).
 *
 * @param  [Lua] One of pstate's enum values.
 * @return [Lua] True, or, in case of error, nil.
 */
static int lua_pstate_save(lua_State *L)
{
	update_state_t state = luaL_checknumber(L, -1);
	lua_pop(L, 1);
	if (!is_valid_state(state)) {
		lua_pushnil(L);
	} else {
		push_result(L, save_state(state) == 0 ? SERVER_OK : SERVER_EERR);
	}
	return 1;
}


/**
 * @brief Sleep for a specified number of seconds.
 *
 * Seconds timer resolution is sufficient for the purpose of a
 * short pause in loops. That's why handling the return value
 * (short-sleep due to signal) is deliberately ignored.
 *
 * @param  [Lua] Number of seconds to sleep.
 */
static int lua_suricatta_sleep(lua_State *L)
{
	unsigned int seconds = (unsigned int)luaL_checkinteger(L, -1);
	/*
	 * This is blocking in the Lua realm while sleeping. Hence, release
	 * (and after sleeping re-acquire) the Global Lua state Lock to allow,
	 * e.g., concurrent IPC handling.
	 */
	(void)pthread_mutex_unlock(&gL_lock);
	(void)sleep(seconds);
	(void)pthread_mutex_lock(&gL_lock);
	return 0;
}


/**
 * @brief Register the 'suricatta' module to Lua.
 *
 * @param  L  The Lua state.
 * @return 1, i.e., the 'suricatta' module Table on stack.
 */
static int suricatta_lua_module(lua_State *L)
{
	/* Remove 'modname' string from stack. */
	lua_pop(L, 1);

	luaL_checkversion(L);
	lua_newtable(L);
	luaL_Reg lua_funcs_suricatta[] = {
		{ "sleep",      lua_suricatta_sleep      },
		{ "install",    lua_suricatta_install    },
		{ "download",   lua_suricatta_download   },
		{ "get_tmpdir", lua_suricatta_get_tmpdir },
		{ "getversion", lua_get_swupdate_version },
		{ NULL, NULL }
	};
	luaL_setfuncs(L, lua_funcs_suricatta, 0);

	lua_pushstring(L, "server");
	lua_newtable(L);
	luaL_Reg lua_funcs_server[] = {
		{ "register", register_lua_func },
		{ NULL, NULL }
	};
	luaL_setfuncs(L, lua_funcs_server, 0);
	#define MAP(x) push_to_table(L, #x, SURICATTA_FUNC_ ## x);
	SURICATTA_FUNCS
	#undef MAP
	lua_settable(L, -3);

	luaL_Reg lua_funcs_json[] = {
		{ "escape",   lua_json_escape   },
		{ "validate", lua_json_validate },
		{ NULL, NULL }
	};
	luaL_Reg lua_funcs_bootloader[] = {
		{ "is",  lua_bootloader_is  },
		{ "get", lua_bootloader_get },
		{ NULL, NULL }
	};
	luaL_Reg lua_funcs_bootloader_env[] = {
		{ "get",   lua_bootloader_env_get   },
		{ "set",   lua_bootloader_env_set   },
		{ "unset", lua_bootloader_env_unset },
		{ "apply", lua_bootloader_env_apply },
		{ NULL, NULL }
	};
	lua_pushstring(L, "json");
	lua_newtable(L);
	luaL_setfuncs(L, lua_funcs_json, 0);
	lua_settable(L, -3);
	lua_pushstring(L, "bootloader");
	lua_newtable(L);
	luaL_setfuncs(L, lua_funcs_bootloader, 0);
	lua_pushstring(L, "bootloaders");
	lua_newtable(L);
	push_to_table(L, "EBG",   BOOTLOADER_EBG);
	push_to_table(L, "NONE",  BOOTLOADER_NONE);
	push_to_table(L, "GRUB",  BOOTLOADER_GRUB);
	push_to_table(L, "UBOOT", BOOTLOADER_UBOOT);
	push_to_table(L, "CBOOT", BOOTLOADER_CBOOT);
	lua_settable(L, -3);
	lua_pushstring(L, "env");
	lua_newtable(L);
	luaL_setfuncs(L, lua_funcs_bootloader_env, 0);
	lua_settable(L, -3);
	lua_settable(L, -3);

	luaL_Reg lua_funcs_vars[] = {
		{ "get",   lua_vars_get   },
		{ "set",   lua_vars_set   },
		{ "unset", lua_vars_unset },
		{ NULL, NULL }
	};
	lua_pushstring(L, "vars");
	lua_newtable(L);
	luaL_setfuncs(L, lua_funcs_vars, 0);
	lua_settable(L, -3);

	lua_pushstring(L, "ipc");
	lua_newtable(L);
	lua_pushstring(L, "sourcetype");
	lua_newtable(L);
	push_to_table(L, "SOURCE_UNKNOWN", SOURCE_UNKNOWN);
	push_to_table(L, "SOURCE_WEBSERVER", SOURCE_WEBSERVER);
	push_to_table(L, "SOURCE_SURICATTA", SOURCE_SURICATTA);
	push_to_table(L, "SOURCE_DOWNLOADER", SOURCE_DOWNLOADER);
	push_to_table(L, "SOURCE_LOCAL", SOURCE_LOCAL);
	push_to_table(L, "SOURCE_CHUNKS_DOWNLOADER", SOURCE_CHUNKS_DOWNLOADER);
	lua_settable(L, -3);
	lua_pushstring(L, "RECOVERY_STATUS");
	lua_newtable(L);
	push_to_table(L, "IDLE", IDLE);
	push_to_table(L, "START", START);
	push_to_table(L, "RUN", RUN);
	push_to_table(L, "SUCCESS", SUCCESS);
	push_to_table(L, "FAILURE", FAILURE);
	push_to_table(L, "DOWNLOAD", DOWNLOAD);
	push_to_table(L, "DONE", DONE);
	push_to_table(L, "SUBPROCESS", SUBPROCESS);
	push_to_table(L, "PROGRESS", PROGRESS);
	lua_settable(L, -3);
	lua_pushstring(L, "progress_cause");
	lua_newtable(L);
	push_to_table(L, "CAUSE_NONE", CAUSE_NONE);
	push_to_table(L, "CAUSE_REBOOT_MODE", CAUSE_REBOOT_MODE);
	push_to_table(L, "CAUSE_DRY_RUN_MODE", CAUSE_DRY_RUN_MODE);
	lua_settable(L, -3);
	lua_settable(L, -3);

	lua_pushstring(L, "status");
	lua_newtable(L);
	push_to_table(L, "OK",                  SERVER_OK);
	push_to_table(L, "EERR",                SERVER_EERR);
	push_to_table(L, "EBADMSG",             SERVER_EBADMSG);
	push_to_table(L, "EINIT",               SERVER_EINIT);
	push_to_table(L, "EACCES",              SERVER_EACCES);
	push_to_table(L, "EAGAIN",              SERVER_EAGAIN);
	push_to_table(L, "UPDATE_AVAILABLE",    SERVER_UPDATE_AVAILABLE);
	push_to_table(L, "NO_UPDATE_AVAILABLE", SERVER_NO_UPDATE_AVAILABLE);
	push_to_table(L, "UPDATE_CANCELED",     SERVER_UPDATE_CANCELED);
	push_to_table(L, "ID_REQUESTED",        SERVER_ID_REQUESTED);
	lua_settable(L, -3);

	luaL_Reg lua_funcs_pstate[] = {
		{ "get",   lua_pstate_get   },
		{ "save",  lua_pstate_save  },
		{ NULL, NULL }
	};
	lua_pushstring(L, "pstate");
	lua_newtable(L);
	luaL_setfuncs(L, lua_funcs_pstate, 0);
	push_enum_to_table(L, "OK",            STATE_OK);
	push_enum_to_table(L, "INSTALLED",     STATE_INSTALLED);
	push_enum_to_table(L, "TESTING",       STATE_TESTING);
	push_enum_to_table(L, "FAILED",        STATE_FAILED);
	push_enum_to_table(L, "NOT_AVAILABLE", STATE_NOT_AVAILABLE);
	push_enum_to_table(L, "ERROR",         STATE_ERROR);
	push_enum_to_table(L, "WAIT",          STATE_WAIT);
	push_enum_to_table(L, "IN_PROGRESS",   STATE_IN_PROGRESS);
	lua_settable(L, -3);

	luaL_Reg lua_funcs_channel[] = {
		{ "open",  lua_channel_open },
		{ NULL, NULL }
	};
	lua_pushstring(L, "channel");
	lua_newtable(L);
	luaL_setfuncs(L, lua_funcs_channel, 0);

	lua_pushstring(L, "options");
	channel_push_options(L, &channel_data_defaults);
	lua_settable(L, -3);

	lua_pushstring(L, "USE_PROXY_ENV");
	lua_pushstring(L, "");
	lua_settable(L, -3);

	lua_pushstring(L, "content");
	lua_newtable(L);
	push_to_table(L, "RAW",  CHANNEL_PARSE_RAW);
	push_to_table(L, "JSON", CHANNEL_PARSE_JSON);
	push_to_table(L, "NONE", CHANNEL_PARSE_NONE);
	lua_settable(L, -3);

	lua_pushstring(L, "method");
	lua_newtable(L);
	push_to_table(L, "GET",   CHANNEL_GET);
	push_to_table(L, "POST",  CHANNEL_POST);
	push_to_table(L, "PUT",   CHANNEL_PUT);
	push_to_table(L, "PATCH", CHANNEL_PATCH);
	push_to_table(L, "DELETE",  CHANNEL_DELETE);
	push_to_table(L, "HEAD",  CHANNEL_HEAD);
	lua_settable(L, -3);

	lua_settable(L, -3);

	luaL_Reg lua_funcs_notify[] = {
		{ "error",    lua_notify_error    },
		{ "trace",    lua_notify_trace    },
		{ "info",     lua_notify_info     },
		{ "warn",     lua_notify_warn     },
		{ "debug",    lua_notify_debug    },
		{ "progress", lua_notify_progress },
		{ NULL, NULL }
	};
	lua_pushstring(L, "notify");
	lua_newtable(L);
	luaL_setfuncs(L, lua_funcs_notify, 0);
	lua_settable(L, -3);

#ifdef CONFIG_SSL_IMPL_OPENSSL
	suricatta_lua_crypto_register(L);
#endif

	return 1;
}


/**
 * @brief Unload and de-initialize Lua state and the Suricatta Lua module.
 */
static void suricatta_lua_destroy(void)
{
	if (!gL) {
		return;
	}
	for (int i = 0; i < SURICATTA_FUNC_LAST; i++) {
		luaL_unref(gL, LUA_REGISTRYINDEX, func_registry[i]);
		func_registry[i] = SURICATTA_FUNC_NULL;
	}
	gL_ipc = NULL;
	gL_progress = NULL;
	lua_close(gL);
	gL = NULL;
}


/**
 * @brief Helper function for Lua Table nil-indexing.
 *
 * Read-accessing an absent field in a Lua Table will invoke and return
 * the result of the __index metamethod, if defined, or, if not defined
 * as per default, return nil.
 * As a consequence, in nested Lua Tables, all intermediate Tables on a
 * "path" must exist as it is the case in the following example
 *    local tbl = { a = { b = { c = { d = 23 } } } }
 *    print(tbl.a.b.c.d)
 * or an "attempt to index a nil value" error is triggered, requiring
 * existence checks for every node in the "path" to be implemented.
 *
 * For convenience, on_nil_table_index() may be registered as __index
 * metamethod to nil returning zero results, i.e., nil, if a node in
 * the Table "path" is nil without triggering the "attempt to index
 * a nil value" error.
 *
 * @param  L     The Lua state.
 * @param  [Lua] The table in which the look-up failed.
 * @param  [Lua] The key name whose look-up failed.
 * @return 0, i.e., nil
 */
static int on_nil_table_index(lua_State *L)
{
	/* Pop table and key parameters. */
	lua_pop(L, 2);
	return 0;
}


/**
 * @brief Load and initialize Lua and the Suricatta Lua module.
 *
 * @return SERVER_OK, or, in case of errors, SERVER_EINIT.
 */
static server_op_res_t suricatta_lua_create(void)
{
	if (gL) {
		TRACE("[Lua suricatta] Lua state already initialized.");
		return SERVER_OK;
	}
	if (!(gL = luaL_newstate())) {
		ERROR("Unable to register Suricatta Lua module.");
		return SERVER_EINIT;
	}
	/*
	 * Dedicated Lua threads for concurrent IPC and progress offloading.
	 * `gL_ipc`'s lifetime is bound to `gL`. As installations are sequential,
	 * `gL_progress` is also global and its lifetime bound to `gL`.
	 * Both are anchored in the Lua registry so they're garbage collected
	 * by `lua_close()` in `suricatta_lua_destroy()`, but not before that.
	 */
	gL_ipc = lua_newthread(gL);
	(void)luaL_ref(gL, LUA_REGISTRYINDEX);
	gL_progress = lua_newthread(gL);
	(void)luaL_ref(gL, LUA_REGISTRYINDEX);
	luaL_openlibs(gL);
	luaL_requiref(gL, "suricatta", suricatta_lua_module, true);
	lua_pop(gL, 1);

	#if defined(CONFIG_EMBEDDED_SURICATTA_LUA)
	if ((luaL_loadbuffer(gL, EMBEDDED_SURICATTA_LUA_SOURCE_START,
			     EMBEDDED_SURICATTA_LUA_SOURCE_END -
				 EMBEDDED_SURICATTA_LUA_SOURCE_START,
			     "LuaSuricatta") ||
	     lua_pcall(gL, 0, LUA_MULTRET, 0)) != LUA_OK) {
		INFO("No compiled-in Suricatta Lua module(s) found.");
		TRACE("Lua exception:\n%s", lua_tostring(gL, -1));
		lua_pop(gL, 1);
		return SERVER_EINIT;
	}
	#else
	if (luaL_dostring(gL, "require (\"swupdate_suricatta\")") != LUA_OK) {
		ERROR("Error while executing require: %s", lua_tostring(gL, -1));
		WARN("No Suricatta Lua module(s) found.");
		if (luaL_dostring(gL, "return "
				      "package.path:gsub(';','\\n'):gsub('?','"
				      "swupdate_suricatta')") == 0) {
			lua_pop(gL, 1);
			TRACE("Suricatta Lua module search path:\n%s",
			      lua_tostring(gL, -1));
			lua_pop(gL, 1);
		}
		return SERVER_EINIT;
	}
	#endif

	#define MAP(x) #x,
	static const char *const function_names[] = { SURICATTA_FUNCS };
	#undef MAP
	for (int i = 0; i <= SURICATTA_FUNC_MANDATORY; i++) {
		if (func_registry[i] == SURICATTA_FUNC_NULL) {
			ERROR("Lua function for %s required but not registered.",
			      function_names[i]);
			return SERVER_EINIT;
		}
	}

	/* Assign __index metamethod to nil for convenient nil-indexing tables. */
	lua_pushnil(gL);
	lua_createtable(gL, 0, 1);
	lua_pushcfunction(gL, on_nil_table_index);
	lua_setfield(gL, -2, "__index");
	lua_setmetatable(gL, -2);
	lua_pop(gL, 1);

	return SERVER_OK;
}


/**
 * @brief Iterator over SWUpdate configuration section key-value pairs.
 *
 * @param  settings  Pointer to configuration section.
 * @param  data      The Lua state to pass through to callback.
 * @return 0
 */
static int config_section_to_table(void *setting, void *data)
{
	const char *name;
	const char *value;
	for (int i = 0; i < config_setting_length(setting); i++) {
		config_setting_t *entry = config_setting_get_elem(setting, i);
		switch (config_setting_type(entry)) {
		case CONFIG_TYPE_INT:
			push_to_table((lua_State *)data, entry->name,
				      config_setting_get_int(entry));
			break;
		case CONFIG_TYPE_INT64:
			push_to_table((lua_State *)data, entry->name,
				      config_setting_get_int64(entry));
			break;
		case CONFIG_TYPE_STRING:
			push_to_table((lua_State *)data, entry->name,
				      config_setting_get_string(entry));
			break;
		case CONFIG_TYPE_BOOL:
			push_to_table((lua_State *)data, entry->name,
				      (bool)config_setting_get_bool(entry));
			break;
		case CONFIG_TYPE_FLOAT:
			push_to_table((lua_State *)data, entry->name,
				      config_setting_get_float(entry));
			break;
		case CONFIG_TYPE_GROUP:
			if (config_setting_lookup_string(entry, "name", &name) == CONFIG_TRUE &&
			    config_setting_lookup_string(entry, "value", &value) == CONFIG_TRUE) {
				push_to_table((lua_State *)data, (char *)name, value);
			}
			break;
		}
	}

	return 0;
}


/**
 * @brief Helper actually starting the Suricatta Lua module.
 *
 * @param  fname  The configuration file to read additional configuration from.
 * @param  argc   The number of arguments.
 * @param  argv   The array of arguments.
 * @return SERVER_OK, or, in case of errors, SERVER_EINIT or SERVER_EERR.
 */
static server_op_res_t do_server_start(const char *fname, int argc, char *argv[])
{
	if (suricatta_lua_create() != SERVER_OK) {
		suricatta_lua_destroy();
		return SERVER_EINIT;
	}

	if (channel_curl_init() != CHANNEL_OK) {
		suricatta_lua_destroy();
		return SERVER_EINIT;
	}

	const int top = lua_gettop(gL);

	/* Prepare argument Table #1: Channel default options. */
	channel_push_options(gL, &channel_data_defaults);

	/* Prepare argument Table #2: Command line options. */
	lua_newtable(gL);
	for (char **pargv = argv + 1; pargv < argv + argc; pargv++) {
		lua_pushstring(gL, *pargv);
		lua_rawseti(gL, -2, (int)lua_rawlen(gL, -2) + 1);
	}

	/* Prepare argument Table #3: Configuration file options. */
	lua_newtable(gL);
	push_to_table(gL, "polldelay", CHANNEL_DEFAULT_POLLING_INTERVAL);
	if (fname) {
		swupdate_cfg_handle handle;
		swupdate_cfg_init(&handle);
		if (swupdate_cfg_read_file(&handle, fname) == 0) {
			read_module_settings(&handle, "suricatta", config_section_to_table, gL);
			read_module_settings(&handle, "wfx", config_section_to_table, gL);
			lua_pushstring(gL, "custom_http_headers");
			lua_newtable(gL);
			read_module_settings(&handle, "custom-http-headers",
					     config_section_to_table, gL);
			lua_settable(gL, -3);
		}
		swupdate_cfg_destroy(&handle);
	}
	server_op_res_t result = map_lua_result(
	    call_lua_func(gL, SURICATTA_FUNC_SERVER_START, 3));
	lua_settop(gL, top);
	return result;
}


/**
 * @brief Start the Suricatta Lua module.
 *
 * Note: Calls `do_server_start()` to do the actual work holding `gL_lock`.
 *
 * @param  fname  The configuration file to read additional configuration from.
 * @param  argc   The number of arguments.
 * @param  argv   The array of arguments.
 * @return SERVER_OK, or, in case of errors, SERVER_EINIT or SERVER_EERR.
 */
static server_op_res_t server_start(const char *fname, int argc, char *argv[])
{
	(void)pthread_mutex_lock(&gL_lock);
	server_op_res_t result = do_server_start(fname, argc, argv);
	(void)pthread_mutex_unlock(&gL_lock);
	return result;
}


/**
 * @brief Stop the Suricatta Lua module.
 *
 * @return SERVER_OK or, in case of errors, any other from server_op_res_t.
 */
static server_op_res_t server_stop(void)
{
	(void)pthread_mutex_lock(&gL_lock);
	server_op_res_t result = map_lua_result(
	    call_lua_func(gL, SURICATTA_FUNC_SERVER_STOP, 0));
	suricatta_lua_destroy();
	(void)pthread_mutex_unlock(&gL_lock);
	return result;
}


/**
 * @brief Print the Suricatta Lua module's help text.
 */
static void server_print_help(void)
{
	(void)pthread_mutex_lock(&gL_lock);
	if (suricatta_lua_create() != SERVER_OK) {
		fprintf(stderr, "Error loading Suricatta Lua module.\n");
		suricatta_lua_destroy();
		(void)pthread_mutex_unlock(&gL_lock);
		return;
	}
	channel_push_options(gL, &channel_data_defaults);
	push_to_table(gL, "polldelay", CHANNEL_DEFAULT_POLLING_INTERVAL);
	(void)call_lua_func(gL, SURICATTA_FUNC_PRINT_HELP, 1);
	suricatta_lua_destroy();
	(void)pthread_mutex_unlock(&gL_lock);
}


/**
 * @brief Get the polling interval.
 *
 * Note: The polling interval may be fetched from the remote server within
 * the Lua realm, set locally via IPC, or be calculated otherwise by the
 * Lua function implementing server_get_polling_interval().
 *
 * @return Polling interval in seconds.
 */
static unsigned int server_get_polling_interval(void)
{
	(void)pthread_mutex_lock(&gL_lock);
	int top = lua_gettop(gL);
	int result = call_lua_func(gL, SURICATTA_FUNC_GET_POLLING_INTERVAL, 0);
	lua_settop(gL, top);
	(void)pthread_mutex_unlock(&gL_lock);
	return result >= 0 ? (unsigned int)result : CHANNEL_DEFAULT_POLLING_INTERVAL;
}


/**
 * @brief Query the remote server for pending actions.
 *
 * @param  action_id  Action ID of the pending action.
 * @return SERVER_UPDATE_AVAILABLE and SERVER_ID_REQUESTED are handled
 *         in suricatta/suricatta.c, the others result in suricatta
 *         sleeping again.
 */
static server_op_res_t server_has_pending_action(int *action_id)
{
	(void)pthread_mutex_lock(&gL_lock);
	int top = lua_gettop(gL);
	lua_pushinteger(gL, *action_id);
	server_op_res_t result = map_lua_result(
	    call_lua_func(gL, SURICATTA_FUNC_HAS_PENDING_ACTION, 1));
	if ((lua_gettop(gL) > top) && (lua_isnumber(gL, -1))) {
		/*
		 * The Lua function may return action_id only in the non-error case,
		 * so don't strictly require it to be returned.
		 */
		*action_id = (int)lua_tointeger(gL, -1);
	}
	lua_settop(gL, top);
	(void)pthread_mutex_unlock(&gL_lock);
	return result;
}


/**
 * @brief Install an update.
 *
 * @return SERVER_OK or, in case of errors, any other from server_op_res_t.
 */
static server_op_res_t server_install_update(void)
{
	(void)pthread_mutex_lock(&gL_lock);
	int top = lua_gettop(gL);
	server_op_res_t result = map_lua_result(
		call_lua_func(gL, SURICATTA_FUNC_INSTALL_UPDATE, 0));
	lua_settop(gL, top);
	(void)pthread_mutex_unlock(&gL_lock);
	return result;
}


/**
 * @brief Send device configuration/data to remote server.
 *
 * @return SERVER_OK or, in case of errors, any other from server_op_res_t.
 */
static server_op_res_t server_send_target_data(void)
{
	(void)pthread_mutex_lock(&gL_lock);
	int top = lua_gettop(gL);
	server_op_res_t result = map_lua_result(
		call_lua_func(gL, SURICATTA_FUNC_SEND_TARGET_DATA, 0));
	lua_settop(gL, top);
	(void)pthread_mutex_unlock(&gL_lock);
	return result;
}


/**
 * @brief Helper actually handling IPC message sent to Suricatta Lua module.
 *
 * @param  msg  IPC message.
 * @return SERVER_OK or, in case of errors, any other from server_op_res_t.
 */
static server_op_res_t do_server_ipc(ipc_message *msg)
{
	if (!gL || !gL_ipc) {
		/*
		 * If the Suricatta Lua module has not been started or was shut
		 * down, NACK the IPC request. This may happen as the IPC thread
		 * is not synchronized to starting / stopping the Suricatta Lua
		 * module.
		 */
		msg->type = NACK;
		msg->data.procmsg.len = 0;
		return SERVER_EINIT;
	}
	lua_State *L = gL_ipc;
	int top = lua_gettop(L);
	lua_newtable(L);
	push_to_table(L, "magic",      msg->magic);
	push_to_table(L, "cmd",        msg->data.procmsg.cmd);
	lua_pushstring(L, "commands");
	lua_newtable(L);
	push_to_table(L, "CONFIG",     CMD_CONFIG);
	push_to_table(L, "ACTIVATION", CMD_ACTIVATION);
	push_to_table(L, "GET_STATUS", CMD_GET_STATUS);
	/* CMD_ENABLE is handled directly in suricatta/suricatta.c */
	lua_settable(L, -3);
	/* len and buf come from an IPC client */
	if (msg->data.procmsg.len >= sizeof(msg->data.procmsg.buf))
		msg->data.procmsg.len = sizeof(msg->data.procmsg.buf) - 1;
	msg->data.procmsg.buf[msg->data.procmsg.len] = '\0';
	lua_pushstring(L, "msg");
	lua_pushlstring(L, (char *)msg->data.procmsg.buf, msg->data.procmsg.len);
	lua_settable(L, -3);
	if (msg->data.procmsg.len > 0) {
		lua_pushstring(L, "json");
		struct json_object *json_root = json_tokener_parse(msg->data.procmsg.buf);
		if (!json_root || !json_to_table(L, json_root)) {
			ERROR("Error parsing JSON IPC string: %s\n", msg->data.procmsg.buf);
			lua_pushnil(L);
		}
		lua_settable(L, -3);
		if (json_root && json_object_put(json_root) != 1) {
			ERROR("JSON object should be freed but was not.");
		}
	}
	server_op_res_t result = map_lua_result(call_lua_func(L, SURICATTA_FUNC_IPC, 1));
	msg->type = result == SERVER_OK ? ACK : NACK;
	msg->data.procmsg.len = 0;
	if (lua_gettop(L) > top && lua_isstring(L, -1)) {
		/*
		 * Dancing here to not fail on alignment-sensitive architectures as
		 * *size_t has a different alignment requirement than *unsigned int.
		 */
		size_t len;
		(void)strncpy(msg->data.procmsg.buf, lua_tolstring(L, -1, &len),
			      sizeof(msg->data.procmsg.buf) - 1);
		msg->data.procmsg.buf[sizeof(msg->data.procmsg.buf)-1] = '\0';
		msg->data.procmsg.len = (unsigned int)min(len, sizeof(msg->data.procmsg.buf) - 1);
	}
	lua_settop(L, top);
	return result;
}


/**
 * @brief Handle IPC message sent to Suricatta Lua module.
 *
 * Note: Calls `do_server_ipc()` to do the actual work holding `gL_lock`.
 *
 * @param  msg  IPC message.
 * @return SERVER_OK or, in case of errors, any other from server_op_res_t.
 */
static server_op_res_t server_ipc(ipc_message *msg)
{
	(void)pthread_mutex_lock(&gL_lock);
	server_op_res_t result = do_server_ipc(msg);
	(void)pthread_mutex_unlock(&gL_lock);
	return result;
}

static server_t server = {
	.has_pending_action = &server_has_pending_action,
	.install_update = &server_install_update,
	.send_target_data = &server_send_target_data,
	.get_polling_interval = &server_get_polling_interval,
	.start = &server_start,
	.stop = &server_stop,
	.ipc = &server_ipc,
	.help = &server_print_help,
};

__attribute__((constructor))
static void register_server_lua(void)
{
	register_server("lua", &server);
}
