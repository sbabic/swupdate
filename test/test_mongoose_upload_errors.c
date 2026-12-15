/*
 * SPDX-FileCopyrightText: 2026 Michael Glembotzki <Michael.Glembotzki@iris-sensing.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

/*
 * Only a completed upload may produce an HTTP 200 reply. After a recorded
 * write failure, timeout or disconnect, PART_END must only clean up.
 * A timeout must keep its HTTP 408 reply without appending HTTP 200.
 */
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

void __wrap_mg_http_reply(struct mg_connection *c, int status,
			  const char *headers, const char *fmt, ...);
void __wrap_ipc_end(int fd);
uint64_t __wrap_mg_millis(void);

static int replies, http_status, closes;

void __wrap_mg_http_reply(struct mg_connection *c, int status,
			  const char *headers, const char *fmt, ...)
{
	(void)c; (void)headers; (void)fmt;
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
	return 2000;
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
	replies = http_status = closes = 0;
	return fus;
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

int main(void)
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_success_reply_only_for_completed_upload),
	};

	return cmocka_run_group_tests(tests, NULL, NULL);
}
