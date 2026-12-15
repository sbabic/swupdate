/*
 * SPDX-FileCopyrightText: 2026 Michael Glembotzki <Michael.Glembotzki@iris-sensing.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>

#define multipart_upload_handler test_multipart_upload_handler
#include "../mongoose/mongoose_multipart.c"

void __wrap_mg_call(struct mg_connection *c, int ev, void *ev_data);

static unsigned int ended;
static int end_status;

void __wrap_mg_call(struct mg_connection *c, int ev, void *ev_data)
{
	struct mg_http_multipart *mp = ev_data;

	(void)c;
	if (ev == MG_EV_HTTP_PART_END) {
		ended++;
		end_status = mp->status;
	}
}

/* A disconnect must report an aborted part, even if initialization failed. */
static void test_disconnect_reports_error_and_frees_stream(void **state)
{
	(void)state;
	for (int initialized = 0; initialized <= 1; initialized++) {
		struct mg_connection c = {0};
		struct mg_http_multipart_stream *mp = calloc(1, sizeof(*mp));

		assert_non_null(mp);
		if (initialized)
			mp->boundary = mg_strdup(mg_str("XYZ"));
		c.pfn_data = mp;
		ended = 0;
		test_multipart_upload_handler(&c, MG_EV_CLOSE, NULL);
		assert_int_equal(ended, 1);
		assert_true(end_status < 0);
		assert_null(c.pfn_data);
	}
}

int main(void)
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_disconnect_reports_error_and_frees_stream),
	};

	return cmocka_run_group_tests(tests, NULL, NULL);
}
