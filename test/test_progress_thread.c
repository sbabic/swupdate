// SPDX-FileCopyrightText: 2026 Fabian Ritter <fabian.ritter@noxsystems.com>
//
// SPDX-License-Identifier: GPL-2.0-only

/*
 * Tests for core/progress_thread.c, the progress interface of SWUpdate.
 *
 * The real progress thread is started on a socket in a temporary
 * directory. The tests are its clients. The thread runs in the test
 * process, so its sockets count as open file descriptors of the test.
 */

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>

#include <errno.h>
#include <fcntl.h>
#include <json-c/json.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "network_utils.h"
#include "pctl.h"
#include "progress.h"
#include "progress_ipc.h"
#include "swupdate.h"
#include "util.h"

static char tmpdir[] = "/tmp/swupdate-test-progthr-XXXXXX";
static int idle_fd_count;

/* the limit of connected clients configured for the tests */
#define PROGTHR_MAX_CLIENTS	8

static long elapsed_ms(struct timespec *start)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return (now.tv_sec - start->tv_sec) * 1000 + (now.tv_nsec - start->tv_nsec) / 1000000;
}

static int count_open_fds(void)
{
	int fd, count = 0;

	for (fd = 0; fd < (int)sysconf(_SC_OPEN_MAX); fd++)
		if (fcntl(fd, F_GETFD) != -1)
			count++;
	return count;
}

/* the thread closes its socket for a client as soon as the client closes its end */
static void test_progthr_closed_client_dropped(void **state)
{
	struct timespec start;
	int clients[5];
	int before;
	unsigned int i;

	(void)state;
	before = count_open_fds();
	for (i = 0; i < ARRAY_SIZE(clients); i++) {
		clients[i] = progress_ipc_connect(false);
		assert_true(clients[i] >= 0);
	}
	/* one socket here and one in the thread per client */
	assert_int_equal(count_open_fds(), before + 2 * ARRAY_SIZE(clients));

	for (i = 0; i < ARRAY_SIZE(clients); i++)
		close(clients[i]);

	clock_gettime(CLOCK_MONOTONIC, &start);
	while (count_open_fds() != before && elapsed_ms(&start) < 5000)
		usleep(10000);
	assert_int_equal(count_open_fds(), before);
}

static volatile bool fail_next_send;

/* Fault injection is confined to the thread emitting the test message. */
static __thread unsigned int blocked_clients, retry_delays, send_calls;
static __thread bool partial_progress, recover_send;
static __thread int blocked_fds[2];

unsigned int __real_sleep(unsigned int seconds);
unsigned int __wrap_sleep(unsigned int seconds);
unsigned int __wrap_sleep(unsigned int seconds)
{
	if (blocked_clients) {
		retry_delays += seconds;
		return 0;
	}
	return __real_sleep(seconds);
}

/* Inject send failures and short writes, delegating normal sends to libc. */
extern ssize_t __real_send(int sockfd, const void *buf, size_t len, int flags);
ssize_t __wrap_send(int sockfd, const void *buf, size_t len, int flags);
ssize_t __wrap_send(int sockfd, const void *buf, size_t len, int flags)
{
	if (blocked_clients) {
		for (unsigned int i = 0; i < blocked_clients; i++) {
			if (blocked_fds[i] == -1)
				blocked_fds[i] = sockfd;
			if (blocked_fds[i] != sockfd)
				continue;
			send_calls++;
			if (recover_send && send_calls > 1)
				return __real_send(sockfd, buf, send_calls == 2 ? 1 : len, flags);
			/* Stop even a broken implementation after a finite trace. */
			if (send_calls > 16) {
				errno = EIO;
				return -1;
			}
			if (partial_progress && !(send_calls % 2))
				return __real_send(sockfd, buf, 1, flags);
			errno = EAGAIN;
			return -1;
		}
	}
	if (fail_next_send) {
		fail_next_send = false;
		errno = EIO;
		return -1;
	}
	return __real_send(sockfd, buf, len, flags);
}

static void check_delivery_retries(unsigned int blocked, bool partial, bool recover)
{
	struct progress_msg msg;
	struct timespec start;
	int clients[3];

	/* Stale clients could reorder new entries when the thread removes them. */
	clock_gettime(CLOCK_MONOTONIC, &start);
	while (count_open_fds() != idle_fd_count && elapsed_ms(&start) < 5000)
		usleep(10000);
	assert_int_equal(count_open_fds(), idle_fd_count);
	for (unsigned int i = 0; i <= blocked; i++) {
		clients[i] = progress_ipc_connect(false);
		assert_true(clients[i] >= 0);
	}
	blocked_fds[0] = blocked_fds[1] = -1;
	retry_delays = send_calls = 0;
	partial_progress = partial;
	recover_send = recover;
	blocked_clients = blocked;
	swupdate_progress_init(1);
	blocked_clients = 0;

	alarm(10);
	assert_int_equal(progress_ipc_receive(&clients[blocked], &msg), sizeof(msg));
	assert_int_equal(msg.status, START);
	if (recover) {
		assert_int_equal(progress_ipc_receive(&clients[0], &msg), sizeof(msg));
		assert_int_equal(msg.status, START);
	} else {
		/* A truncated frame must end at EOF, never merge into the next one. */
		for (unsigned int i = 0; i < blocked; i++) {
			ssize_t n;
			do {
				n = recv(clients[i], &msg, sizeof(msg), 0);
			} while (n > 0);
			assert_int_equal(n, 0);
		}
	}
	alarm(0);
	for (unsigned int i = 0; i <= blocked; i++)
		close(clients[i]);
	assert_int_equal(retry_delays, recover ? 1 : 5);
}

static void test_progthr_shared_retry_budget(void **state)
{
	(void)state;
	check_delivery_retries(2, false, false);
}

static void test_progthr_partial_write_retry_budget(void **state)
{
	(void)state;
	check_delivery_retries(1, true, false);
}

static void test_progthr_retry_and_short_write_recover(void **state)
{
	(void)state;
	check_delivery_retries(1, false, true);
}

/* a failed ACK is logged as an error without blocking on the progress lock */
static void test_progthr_ack_failure(void **state)
{
	int fd;

	(void)state;
	fail_next_send = true;
	alarm(20);
	assert_int_equal(progress_ipc_connect(false), -1);
	/* the thread still serves the next client */
	fd = progress_ipc_connect(false);
	assert_true(fd >= 0);
	alarm(0);
	close(fd);
}

/* a message reaches every client, also one that only shut down its write half */
static void test_progthr_message(void **state)
{
	struct progress_msg msg;
	int client, reader;

	(void)state;
	client = progress_ipc_connect(false);
	assert_true(client >= 0);
	reader = progress_ipc_connect(false);
	assert_true(reader >= 0);
	assert_int_equal(shutdown(reader, SHUT_WR), 0);
	/* time for a wrong server to drop the reader */
	usleep(100000);

	swupdate_progress_init(1);
	alarm(10);
	assert_int_equal(progress_ipc_receive(&client, &msg), sizeof(msg));
	assert_int_equal(msg.status, START);
	assert_int_equal(progress_ipc_receive(&reader, &msg), sizeof(msg));
	assert_int_equal(msg.status, START);
	alarm(0);
	close(client);
	close(reader);
}

static void check_failure_errors(const char *const *errors, size_t count,
				const char *const *expected, size_t expected_count)
{
	struct progress_msg msg;
	struct json_tokener *tok;
	struct json_object *root, *array;
	int client;

	client = progress_ipc_connect(false);
	assert_true(client >= 0);
	alarm(10);
	swupdate_progress_init(1);
	assert_int_equal(progress_ipc_receive(&client, &msg), sizeof(msg));
	assert_int_equal(msg.status, START);

	for (size_t i = 0; i < count; i++)
		swupdate_progress_store_err(errors[i]);
	swupdate_progress_end(FAILURE);
	assert_int_equal(progress_ipc_receive(&client, &msg), sizeof(msg));
	alarm(0);
	close(client);

	assert_int_equal(msg.status, FAILURE);
	assert_true(msg.infolen < sizeof(msg.info));
	assert_int_equal(strnlen(msg.info, sizeof(msg.info)), msg.infolen);
	tok = json_tokener_new();
	assert_non_null(tok);
	json_tokener_set_flags(tok, JSON_TOKENER_VALIDATE_UTF8);
	root = json_tokener_parse_ex(tok, msg.info, msg.infolen + 1);
	assert_int_equal(json_tokener_get_error(tok), json_tokener_success);
	json_tokener_free(tok);
	assert_non_null(root);
	assert_true(json_object_is_type(root, json_type_object));
	assert_true(json_object_object_get_ex(root, "errors", &array));
	assert_true(json_object_is_type(array, json_type_array));
	assert_int_equal(json_object_array_length(array), expected_count);
	for (size_t i = 0; i < expected_count; i++) {
		struct json_object *error = json_object_array_get_idx(array, i);

		assert_true(json_object_is_type(error, json_type_string));
		assert_string_equal(json_object_get_string(error), expected[i]);
	}
	json_object_put(root);
}

static void test_progthr_failure_no_errors(void **state)
{
	(void)state;
	check_failure_errors(NULL, 0, NULL, 0);
}

static void test_progthr_failure_escaped_errors(void **state)
{
	const char *errors[] = { "", "quote \" and backslash \\",
		"line\nreturn\rtab\tbackspace\bformfeed\f\001\037", "UTF-8: \xc3\xa4\xe2\x82\xac\xf0\x9f\x98\x80" };

	(void)state;
	check_failure_errors(errors, ARRAY_SIZE(errors), errors, ARRAY_SIZE(errors));
}

/* Preserve complete entries, including one that exactly fills the JSON buffer. */
static void test_progthr_failure_error_boundaries(void **state)
{
	char error[PRINFOSIZE];
	const char *errors[] = { error };
	size_t max_length = sizeof(error) - sizeof("{ \"errors\": [\"\"]}");

	(void)state;
	for (size_t len = max_length - 1; len <= max_length + 1; len++) {
		memset(error, 'a', len);
		error[len] = '\0';
		check_failure_errors(errors, 1, errors, len <= max_length ? 1 : 0);
	}
}

/* An oversized entry must not prevent a later, smaller error from being sent. */
static void test_progthr_failure_oversized_error(void **state)
{
	char error[2 * PRINFOSIZE];
	const char *errors[] = { error, "short error" };

	(void)state;
	memset(error, 'a', sizeof(error) - 1);
	error[sizeof(error) - 1] = '\0';
	check_failure_errors(errors, ARRAY_SIZE(errors), &errors[1], 1);
}

static void test_progthr_failure_errors_exceed_buffer(void **state)
{
	char older[1400], newer[1400];
	const char *errors[] = { older, newer, "last error" };
	const char *expected[] = { newer, "last error" };

	(void)state;
	memset(older, 'a', sizeof(older) - 1);
	older[sizeof(older) - 1] = '\0';
	memset(newer, 'b', sizeof(newer) - 1);
	newer[sizeof(newer) - 1] = '\0';
	check_failure_errors(errors, ARRAY_SIZE(errors), expected, ARRAY_SIZE(expected));
}

/* Escaping expands these messages beyond the buffer even though the input fits. */
static void test_progthr_failure_escaped_error_limit(void **state)
{
	char error[PRINFOSIZE / 2];
	const char *errors[] = { error, "short error" };
	const unsigned char chars[] = { '\"', '\\', '\n', '\001' };

	(void)state;
	for (size_t i = 0; i < ARRAY_SIZE(chars); i++) {
		memset(error, chars[i], sizeof(error) - 1);
		error[sizeof(error) - 1] = '\0';
		check_failure_errors(errors, ARRAY_SIZE(errors), &errors[1], 1);
	}
}

/* Empty messages must consume budget and eventually evict an older error. */
static void test_progthr_failure_empty_error_budget(void **state)
{
	const char *errors[PRINFOSIZE + 1];
	size_t capacity = (PRINFOSIZE - sizeof("{ \"errors\": []}") + 1) / 3;

	(void)state;
	errors[0] = "older diagnostic";
	for (size_t i = 1; i < ARRAY_SIZE(errors); i++)
		errors[i] = "";
	check_failure_errors(errors, ARRAY_SIZE(errors), &errors[1], capacity);
}

static volatile bool stop_logging;

/* the notifiers take the progress lock for every progress event */
static void *log_progress_events(void __attribute__ ((__unused__)) *data)
{
	while (!stop_logging) {
		notify(PROGRESS, 0, TRACELEVEL, "test");
		/* let the progress thread get the locks too */
		usleep(100);
	}
	return NULL;
}

/* clients are dropped while another thread logs progress events */
static void test_progthr_drop_while_logging(void **state)
{
	pthread_t logger;
	int fd;
	unsigned int i;

	(void)state;
	stop_logging = false;
	assert_int_equal(pthread_create(&logger, NULL, log_progress_events, NULL), 0);
	alarm(60);
	for (i = 0; i < 100; i++) {
		fd = progress_ipc_connect(false);
		assert_true(fd >= 0);
		close(fd);
	}
	alarm(0);
	stop_logging = true;
	pthread_join(logger, NULL);
}

/* a connection is closed without an ACK once the configured number of clients is connected */
static void test_progthr_client_limit(void **state)
{
	struct timespec start;
	int clients[PROGTHR_MAX_CLIENTS];
	unsigned int i;

	(void)state;
	for (i = 0; i < ARRAY_SIZE(clients); i++) {
		clients[i] = progress_ipc_connect(false);
		assert_true(clients[i] >= 0);
	}
	assert_int_equal(progress_ipc_connect(false), -1);

	/* a slot is free again as soon as a client leaves */
	close(clients[0]);
	clock_gettime(CLOCK_MONOTONIC, &start);
	do {
		clients[0] = progress_ipc_connect(false);
	} while (clients[0] < 0 && elapsed_ms(&start) < 5000);
	assert_true(clients[0] >= 0);

	for (i = 0; i < ARRAY_SIZE(clients); i++)
		close(clients[i]);
}

/* the socket gets the configured permissions */
static void test_progthr_socket_mode(void **state)
{
	struct stat st;

	(void)state;
	assert_int_equal(stat(get_prog_socket(), &st), 0);
	assert_int_equal(st.st_mode & 07777, 0600);
}

static int progthr_group_setup(void **state)
{
	struct swupdate_cfg *cfg;

	(void)state;
	if (!mkdtemp(tmpdir))
		return -1;
	/* the progress socket is created in TMPDIR */
	setenv("TMPDIR", tmpdir, 1);
	unsetenv("RUNTIME_DIRECTORY");

	/*
	 * A socket path configured at compile time (CONFIG_SOCKET_PROGRESS_PATH)
	 * overrides $TMPDIR. In a build environment that path is usually not
	 * writable, so force the progress socket into the temporary directory.
	 */
	if (asprintf(&SOCKET_PROGRESS_PATH, "%s/%s", tmpdir, "swupdateprog") < 0)
		return -1;

	/* configuration as set up by SWUpdate at startup */
	cfg = get_swupdate_cfg();
	cfg->progress_socket_mode = 0600;
	cfg->progress_socket_gid = (gid_t)-1;
	cfg->progress_max_clients = PROGTHR_MAX_CLIENTS;

	/* as at startup: notifiers and the sockets to remove at exit */
	notify_init();
	if (init_socket_unlink_handler())
		return -1;

	start_thread(progress_bar_thread, NULL);
	wait_threads_ready();
	idle_fd_count = count_open_fds();
	return 0;
}

static int progthr_group_teardown(void **state)
{
	(void)state;
	/* the server keeps running until the test exits */
	unlink(get_prog_socket());
	return rmdir(tmpdir);
}

int main(void)
{
	static const struct CMUnitTest tests[] = {
		/* first, as the baseline of open file descriptors must be clean */
		cmocka_unit_test(test_progthr_closed_client_dropped),
		cmocka_unit_test(test_progthr_ack_failure),
		cmocka_unit_test(test_progthr_message),
		cmocka_unit_test(test_progthr_shared_retry_budget),
		cmocka_unit_test(test_progthr_partial_write_retry_budget),
		cmocka_unit_test(test_progthr_retry_and_short_write_recover),
		cmocka_unit_test(test_progthr_drop_while_logging),
		cmocka_unit_test(test_progthr_client_limit),
		cmocka_unit_test(test_progthr_socket_mode),
		cmocka_unit_test(test_progthr_failure_no_errors),
		cmocka_unit_test(test_progthr_failure_escaped_errors),
		cmocka_unit_test(test_progthr_failure_error_boundaries),
		cmocka_unit_test(test_progthr_failure_oversized_error),
		cmocka_unit_test(test_progthr_failure_errors_exceed_buffer),
		cmocka_unit_test(test_progthr_failure_escaped_error_limit),
		cmocka_unit_test(test_progthr_failure_empty_error_budget),
	};
	return cmocka_run_group_tests_name("progress_thread", tests, progthr_group_setup,
					   progthr_group_teardown);
}
