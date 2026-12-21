/*
 * SPDX-FileCopyrightText: 2026 Michael Glembotzki <Michael.Glembotzki@iris-sensing.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

/*
 * Only a completed upload may produce an HTTP 200 reply. After a recorded
 * write failure, timeout or disconnect, PART_END must only clean up.
 * A timeout must keep its HTTP 408 reply without appending HTTP 200.
 * EPIPE on the final chunk is consumed when the installer has finished.
 * Other failed writes consume zero bytes; temporary errors allow a retry.
 */
#define start_webserver test_start_webserver
#define webserver_print_help test_webserver_print_help
#define mongoose_upload_ok_reply test_mongoose_upload_ok_reply
#define global_auth_domain test_global_auth_domain
#define global_auth_file test_global_auth_file
#define multipart_upload_handler test_multipart_upload_handler
#include "../mongoose/mongoose_interface.c"

#include "../mongoose/mongoose_multipart.c"

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>

ssize_t __wrap_write(int fd, const void *buf, size_t count);
void __wrap_mg_http_reply(struct mg_connection *c, int status,
			  const char *headers, const char *fmt, ...);
void __wrap_ipc_end(int fd);
uint64_t __wrap_mg_millis(void);

static int replies, http_status, closes;
static int write_error;
static size_t write_limit;
static uint64_t now_ms;

ssize_t __wrap_write(int fd, const void *buf, size_t count)
{
	(void)buf;
	assert_int_equal(fd, 12345);
	errno = write_error;
	return write_error ? -1 : (ssize_t)(count < write_limit ? count : write_limit);
}

void __wrap_mg_http_reply(struct mg_connection *c, int status,
			  const char *headers, const char *fmt, ...)
{
	(void)headers; (void)fmt;
	c->pfn_data = NULL; /* Match the real mg_http_reply() side effect. */
	replies++;
	http_status = status;
}

void __wrap_ipc_end(int fd)
{
	assert_int_equal(fd, 12345);
	closes++;
}

uint64_t __wrap_mg_millis(void)
{
	return now_ms;
}

static struct file_upload_state *init_upload(struct mg_connection *c,
					   struct mg_http_multipart *mp)
{
	struct file_upload_state *fus = calloc(1, sizeof(*fus));

	assert_non_null(fus);
	fus->c = c;
	fus->fd = 12345;
	mp->user_data = fus;
	mp->part.filename = mg_str("test.swu");
	mp->part.body = mg_str("data");
	replies = http_status = closes = write_error = 0;
	write_limit = SIZE_MAX;
	now_ms = 2000;
	watchdog_conn = 0;
	return fus;
}

static void test_failed_writes_and_retry(void **state)
{
	/* EPIPE before the final chunk and EIO fail; temporary errors retry. */
	const int errors[] = {EPIPE, EIO, EINTR, EAGAIN};

	(void)state;
	for (size_t i = 0; i < sizeof(errors) / sizeof(errors[0]); i++) {
		for (int last_chunk = 0; last_chunk <= 1; last_chunk++) {
			/* EPIPE on the final chunk is covered separately below. */
			if (errors[i] == EPIPE && last_chunk)
				continue;

			struct mg_mgr mgr = {0};
			struct mg_connection c = {.mgr = &mgr};
			struct mg_http_multipart mp = {.len = last_chunk ? 4 : 100};
			struct file_upload_state *fus = init_upload(&c, &mp);
			bool temporary = errors[i] == EINTR || errors[i] == EAGAIN;

			write_error = errors[i];
			upload_handler(&c, MG_EV_HTTP_PART_DATA, &mp);
			assert_int_equal(mp.num_data_consumed, 0);
			assert_int_equal(fus->len, 0);
			assert_int_equal(c.is_draining, !temporary);
			write_error = 0;
			upload_handler(&c, MG_EV_HTTP_PART_DATA, &mp);
			assert_int_equal(fus->len, temporary ? 4 : 0);
			upload_handler(&c, MG_EV_HTTP_PART_END, &mp);
			assert_int_equal(replies, 1);
			assert_int_equal(http_status, temporary ? 200 : 500);
		}
	}
}

/* The installer can close IPC after finishing before the last write. */
static void test_epipe_on_final_chunk_is_consumed(void **state)
{
	const size_t previous_lengths[] = {0, 8};

	(void)state;
	for (size_t i = 0; i < sizeof(previous_lengths) / sizeof(previous_lengths[0]); i++) {
		struct mg_mgr mgr = {0};
		struct mg_connection c = {.mgr = &mgr};
		struct mg_http_multipart mp = {.len = previous_lengths[i] + 4};
		struct file_upload_state *fus = init_upload(&c, &mp);

		fus->len = previous_lengths[i];
		write_error = EPIPE;
		upload_handler(&c, MG_EV_HTTP_PART_DATA, &mp);
		assert_int_equal(mp.num_data_consumed, 4);
		assert_int_equal(fus->len, mp.len);
		assert_false(fus->error_report);
		assert_false(c.is_draining);
		assert_int_equal(replies, 0);
		upload_handler(&c, MG_EV_HTTP_PART_END, &mp);
		assert_null(mp.user_data);
		assert_int_equal(closes, 1);
		assert_int_equal(replies, 1);
		assert_int_equal(http_status, 200);
	}
}

static void test_success_reply_only_for_completed_upload(void **state)
{
	enum { COMPLETE, DISCONNECTED, WRITE_FAILED, TIMED_OUT };

	(void)state;
	for (int reason = COMPLETE; reason <= TIMED_OUT; reason++) {
		struct mg_mgr mgr = {0};
		struct mg_connection c = {.mgr = &mgr};
		struct mg_http_multipart mp = {.status = reason == DISCONNECTED ? -1 : 0};
		struct file_upload_state *fus = init_upload(&c, &mp);
		int expected_status = reason == COMPLETE ? 200 :
				      reason == TIMED_OUT ? 408 : 0;

		fus->error_report = reason == WRITE_FAILED;
		if (reason == TIMED_OUT) {
			watchdog_conn = 1;
			timer_ev_handler(fus);
			assert_true(c.is_draining);
		}
		upload_handler(&c, MG_EV_HTTP_PART_END, &mp);
		assert_null(mp.user_data);
		assert_int_equal(closes, 1);
		assert_int_equal(replies, expected_status != 0);
		assert_int_equal(http_status, expected_status);
	}
}

static void test_error_reply_preserves_stream_for_cleanup(void **state)
{
	(void)state;
	for (int timeout = 0; timeout <= 1; timeout++) {
		struct mg_mgr mgr = {0};
		struct mg_connection c = {.mgr = &mgr, .pfn = upload_handler};
		struct mg_http_multipart mp = {0};
		struct file_upload_state *fus = init_upload(&c, &mp);
		struct mg_http_multipart_stream *stream = calloc(1, sizeof(*stream));

		assert_non_null(stream);
		stream->boundary = mg_strdup(mg_str("XYZ"));
		assert_non_null(stream->boundary.buf);
		stream->user_data = fus;
		c.pfn_data = stream;
		watchdog_conn = 1;
		fus->timer = mg_timer_add(&mgr, 1000, MG_TIMER_REPEAT, timer_ev_handler, fus);
		assert_non_null(fus->timer);
		if (timeout) {
			timer_ev_handler(fus);
		} else {
			write_error = EPIPE;
			assert_int_equal(mg_http_multipart_call_handler(&c,
				MG_EV_HTTP_PART_DATA, "data", 4), 0);
		}
		assert_ptr_equal(c.pfn_data, stream);
		assert_true(c.is_draining);
		assert_int_equal(http_status, timeout ? 408 : 500);
		test_multipart_upload_handler(&c, MG_EV_CLOSE, NULL);
		assert_null(c.pfn_data);
		assert_null(mgr.timers);
		assert_int_equal(closes, 1);
		assert_int_equal(replies, 1);
	}
}

/* Installer backpressure must not be reported as a lost client. */
static void test_busy_installer_does_not_time_out(void **state)
{
	const struct {
		int error;
		size_t limit;
	} cases[] = {
		{EAGAIN, SIZE_MAX},
		{EWOULDBLOCK, SIZE_MAX},
		{EINTR, SIZE_MAX},
		{0, 0},
		{0, 1},
	};

	(void)state;
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		struct mg_mgr mgr = {0};
		struct mg_connection c = {.mgr = &mgr};
		struct mg_http_multipart mp = {.len = 100};
		struct file_upload_state *fus = init_upload(&c, &mp);

		watchdog_conn = 1;
		fus->last_io_time = 1000;
		write_error = cases[i].error;
		write_limit = cases[i].limit;
		for (now_ms = 2000; now_ms <= 10000; now_ms += 2000) {
			upload_handler(&c, MG_EV_HTTP_PART_DATA, &mp);
			assert_int_equal(mp.num_data_consumed, cases[i].error ? 0 : cases[i].limit);
			timer_ev_handler(fus);
			assert_false(c.is_draining);
			assert_false(fus->error_report);
			assert_int_equal(replies, 0);
		}

		/* Resume forwarding, then stop receiving data from the client. */
		write_error = 0;
		write_limit = SIZE_MAX;
		upload_handler(&c, MG_EV_HTTP_PART_DATA, &mp);
		assert_int_equal(mp.num_data_consumed, 4);
		now_ms += 1000;
		timer_ev_handler(fus);
		assert_false(c.is_draining);
		now_ms++;
		timer_ev_handler(fus);
		assert_true(c.is_draining);
		assert_int_equal(http_status, 408);
		upload_handler(&c, MG_EV_HTTP_PART_END, &mp);
		assert_null(mp.user_data);
		assert_int_equal(closes, 1);
		assert_int_equal(replies, 1);
	}
}

static void test_rejected_multipart_ignores_later_read(void **state)
{
	struct mg_connection c = {0};
	size_t bytes_read = 1;

	(void)state;
	c.data[0] = 'M';
	c.is_draining = 1;
	replies = 0;
	ev_handler(&c, MG_EV_READ, &bytes_read);
	assert_int_equal(replies, 0);
	assert_null(c.pfn_data);
}

static void test_upgrade_accepts_legacy_and_arbitrary_paths(void **state)
{
	const char *paths[] = {
		"/ws", "/wss", "/swupdate/wss", "/dashboard/ws",
		"/swupdate/ws?client=progress", "/upload", "/restart", "/unrelated",
	};

	(void)state;
	for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
		char request[512];
		struct mg_http_message hm;
		int len = snprintf(request, sizeof(request),
			"GET %s HTTP/1.1\r\nHost: localhost\r\n"
			"Upgrade: websocket\r\nConnection: Upgrade\r\n"
			"Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
			"Sec-WebSocket-Version: 13\r\n\r\n", paths[i]);

		assert_true(len > 0 && (size_t)len < sizeof(request));
		assert_true(mg_http_parse(request, len, &hm) > 0);
		/* URI choice must not affect an otherwise valid upgrade. */
		assert_true(websocket_request_valid(&hm));
		/* Preserving URI compatibility must not permit invalid methods. */
		hm.method = mg_str("POST");
		assert_false(websocket_request_valid(&hm));
	}
}

int main(void)
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_failed_writes_and_retry),
		cmocka_unit_test(test_epipe_on_final_chunk_is_consumed),
		cmocka_unit_test(test_busy_installer_does_not_time_out),
		cmocka_unit_test(test_success_reply_only_for_completed_upload),
		cmocka_unit_test(test_error_reply_preserves_stream_for_cleanup),
		cmocka_unit_test(test_rejected_multipart_ignores_later_read),
		cmocka_unit_test(test_upgrade_accepts_legacy_and_arbitrary_paths),
	};

	return cmocka_run_group_tests(tests, NULL, NULL);
}
