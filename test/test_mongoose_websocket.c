// SPDX-FileCopyrightText: 2026 Michael Glembotzki <Michael.Glembotzki@iris-sensing.com>
//
// SPDX-License-Identifier: GPL-2.0-only

#define start_webserver test_start_webserver
#define webserver_print_help test_webserver_print_help
#define mongoose_upload_ok_reply test_mongoose_upload_ok_reply
#define global_auth_domain test_global_auth_domain
#define global_auth_file test_global_auth_file
#include "../mongoose/mongoose_interface.c"

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>

static void test_frame_boundaries(void **state)
{
	const size_t lengths[] = {125, 126, 65535, 65536};
	char *payload = calloc(1, lengths[ARRAY_SIZE(lengths) - 1]);

	(void)state;
	assert_non_null(payload);
	for (size_t i = 0; i < ARRAY_SIZE(lengths); i++) {
		size_t len = lengths[i];
		for (int delta = -1; delta <= 1; delta++) {
			struct mg_connection c = {.send.align = 512};
			size_t queued = WS_MAX_SEND_BUFFER - len - (len < 126 ? 2 : len < 65536 ? 4 : 10);

			queued = delta < 0 ? queued - 1 : queued + delta;
			assert_int_equal(mg_iobuf_add(&c.send, 0, NULL, queued), queued);
			websocket_send(&c, payload, len, WEBSOCKET_OP_TEXT);
			assert_int_equal(c.is_closing, delta > 0);
			assert_false(c.is_draining);
			assert_int_equal(c.send.len, delta > 0 ? queued : WS_MAX_SEND_BUFFER + delta);
			mg_iobuf_free(&c.send);
		}
	}
	free(payload);
}

static void test_rejected_lengths(void **state)
{
	const size_t lengths[] = {WS_MAX_SEND_BUFFER, SIZE_MAX};

	(void)state;
	for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++) {
		struct mg_connection c = {0};

		websocket_send(&c, "", lengths[i], WEBSOCKET_OP_TEXT);
		assert_true(c.is_closing);
		assert_false(c.is_draining);
		assert_int_equal(c.send.len, 0);
		assert_null(c.send.buf);
		websocket_send(&c, "x", 1, WEBSOCKET_OP_TEXT);
		assert_int_equal(c.send.len, 0);
	}
}

static void check_client_isolation(bool heartbeat)
{
	struct mg_str message = mg_str("x");
	struct mg_mgr mgr = {0};
	struct mg_connection http = {.mgr = &mgr};
	struct mg_connection upload = {.mgr = &mgr, .next = &http};
	struct mg_connection normal = {.mgr = &mgr, .next = &upload, .send.align = 512};
	struct mg_connection slow = {.mgr = &mgr, .next = &normal, .send.align = 512};
	uint64_t now = mg_millis() + 20001;

	mgr.conns = &slow;
	slow.data[0] = normal.data[0] = 'W';
	upload.data[0] = 'M';
	assert_int_equal(mg_iobuf_add(&slow.send, 0, NULL, WS_MAX_SEND_BUFFER), WS_MAX_SEND_BUFFER);
	ev_handler(&http, heartbeat ? MG_EV_POLL : MG_EV_WAKEUP,
		   heartbeat ? (void *)&now : (void *)&message);
	assert_true(slow.is_closing);
	assert_false(slow.is_draining);
	assert_int_equal(slow.send.len, WS_MAX_SEND_BUFFER);
	assert_false(normal.is_closing);
	assert_memory_equal(normal.send.buf, heartbeat ? "\x89\x00" : "\x81\x01x", heartbeat ? 2 : 3);
	assert_int_equal(normal.send.len, heartbeat ? 2 : 3);
	assert_false(http.is_closing || upload.is_closing);
	assert_int_equal(http.send.len + upload.send.len, 0);
	mg_iobuf_free(&normal.send);
	mg_iobuf_free(&slow.send);
}

static void test_broadcast_client_isolation(void **state)
{
	(void)state;
	check_client_isolation(false);
}

static void test_heartbeat_client_isolation(void **state)
{
	(void)state;
	check_client_isolation(true);
}

int main(void)
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_frame_boundaries),
		cmocka_unit_test(test_rejected_lengths),
		cmocka_unit_test(test_broadcast_client_isolation),
		cmocka_unit_test(test_heartbeat_client_isolation),
	};

	return cmocka_run_group_tests_name("mongoose_websocket", tests, NULL, NULL);
}
