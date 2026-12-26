/*
 * SPDX-FileCopyrightText: 2026 Michael Glembotzki <Michael.Glembotzki@iris-sensing.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

/*
 * A multipart upload ends with "\r\n--XYZ--\r\n". These delimiter bytes
 * must not reach the installer, and "XYZ" inside the file is ordinary data.
 * The old parser searched for bare "XYZ" and assumed the delimiter was at
 * the end of the receive buffer, corrupting or prematurely ending uploads.
 *
 * Send the same binary file in two packets, trying every split position.
 * Check that the parser waits for the complete delimiter, delivers the file
 * unchanged, and leaves bytes after the delimiter in the receive buffer.
 * Start after the part headers; capture data events instead of installing.
 */
#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>

#define multipart_upload_handler test_multipart_upload_handler
#include "../mongoose/mongoose_multipart.c"

void __wrap_mg_call(struct mg_connection *c, int ev, void *ev_data);

static unsigned char received[128];
static size_t received_len;
static unsigned int ended;
static unsigned int begun;
static int end_status;
static size_t begin_len;
static int block_data;

void __wrap_mg_call(struct mg_connection *c, int ev, void *ev_data)
{
	struct mg_http_multipart *mp = ev_data;

	(void)c;
	if (ev == MG_EV_HTTP_PART_BEGIN) {
		begun++;
		begin_len = mp->len;
	} else if (ev == MG_EV_HTTP_PART_END) {
		ended++;
		end_status = mp->status;
	} else if (ev == MG_EV_HTTP_PART_DATA) {
		if (block_data) {
			mp->num_data_consumed = 0;
			return;
		}
		assert_true(received_len + mp->part.body.len <= sizeof(received));
		memcpy(received + received_len, mp->part.body.buf, mp->part.body.len);
		received_len += mp->part.body.len;
	}
}

static void feed(struct mg_connection *c, const void *data, size_t len)
{
	if (len)
		assert_int_equal(mg_iobuf_add(&c->recv, c->recv.len, data, len), len);
	mg_http_multipart_continue(c);
}

static void test_file_bytes_survive_every_packet_split(void **state)
{
	/* Include a NUL and boundary lookalikes that must remain file bytes. */
	const char file[] = "abc\0XYZ\r\n--XYZ!\r\n--XYZ--oops\r\nend";
	const char trailer[] = "\r\n--XYZ--\r\nepilogue";
	char wire[sizeof(file) + sizeof(trailer) - 2];
	size_t delimiter_end = sizeof(wire) - strlen("epilogue");

	(void)state;
	memcpy(wire, file, sizeof(file) - 1);
	memcpy(wire + sizeof(file) - 1, trailer, sizeof(trailer) - 1);
	for (size_t split = 0; split <= sizeof(wire); split++) {
		struct mg_connection c = {0};
		struct mg_http_multipart_stream *mp = calloc(1, sizeof(*mp));

		assert_non_null(mp);
		mp->boundary = mg_strdup(mg_str("XYZ"));
		assert_non_null(mp->boundary.buf);
		mp->state = MPS_WAITING_FOR_CHUNK;
		mp->remaining = delimiter_end;
		c.pfn_data = mp;
		c.recv.align = 64;
		received_len = ended = 0;

		feed(&c, wire, split);
		if (split < delimiter_end)
			assert_int_equal(ended, 0); /* No complete closing line yet. */
		feed(&c, wire + split, sizeof(wire) - split);
		assert_int_equal(ended, 1);
		assert_int_equal(end_status, 0);
		assert_null(c.pfn_data);
		assert_int_equal(received_len, sizeof(file) - 1);
		assert_memory_equal(received, file, received_len);
		assert_int_equal(c.recv.len, strlen("epilogue"));
		assert_memory_equal(c.recv.buf, "epilogue", c.recv.len);
		mg_iobuf_free(&c.recv);
	}
}

/* A second file or form field must not start another installer request. */
static void test_first_delimiter_finishes_upload(void **state)
{
	const char *second_parts[] = {
		"Content-Disposition: form-data; name=\"file\"; filename=\"second.swu\"\r\n"
		"\r\nsecond\r\n--XYZ--\r\n",
		"Content-Disposition: form-data; name=\"field\"\r\n"
		"\r\nvalue\r\n--XYZ--\r\n",
	};
	const char first[] =
		"--XYZ\r\nContent-Disposition: form-data; name=\"file\"; filename=\"first.swu\"\r\n"
		"\r\nfirst\r\n--XYZ\r\n";
	char wire[512];

	(void)state;
	for (size_t part = 0; part < sizeof(second_parts) / sizeof(second_parts[0]); part++) {
		size_t wire_len = snprintf(wire, sizeof(wire), "%s%s", first, second_parts[part]);
		size_t expected_len = 0;

		assert_true(wire_len < sizeof(wire));
		for (size_t split = 0; split <= wire_len; split++) {
			struct mg_connection c = {0};
			struct mg_http_multipart_stream *mp = calloc(1, sizeof(*mp));

			assert_non_null(mp);
			mp->boundary = mg_strdup(mg_str("XYZ"));
			assert_non_null(mp->boundary.buf);
			mp->len = wire_len;
			mp->remaining = wire_len;
			c.pfn_data = mp;
			c.recv.align = 64;
			received_len = begun = ended = 0;

			feed(&c, wire, split);
			if (split < sizeof(first) - 1)
				assert_int_equal(ended, 0);
			feed(&c, wire + split, wire_len - split);
			assert_int_equal(begun, 1);
			/* Splitting the part headers must not change the estimated length. */
			if (split == 0) {
				expected_len = begin_len;
			}
			assert_int_equal(begin_len, expected_len);
			assert_int_equal(ended, 1);
			assert_int_equal(end_status, 0);
			assert_null(c.pfn_data);
			assert_int_equal(received_len, strlen("first"));
			assert_memory_equal(received, "first", received_len);
			assert_int_equal(c.recv.len, 0);
			mg_iobuf_free(&c.recv);
		}
	}
}

static void test_waits_for_declared_body_after_delimiter(void **state)
{
	const char first[] = "file\r\n--XYZ--\r\n";
	const char rest[] = "epilogueNEXT";
	struct mg_connection c = {0};
	struct mg_http_multipart_stream *mp = calloc(1, sizeof(*mp));

	(void)state;
	assert_non_null(mp);
	mp->boundary = mg_strdup(mg_str("XYZ"));
	mp->state = MPS_WAITING_FOR_CHUNK;
	mp->remaining = sizeof(first) - 1 + strlen("epilogue");
	c.pfn_data = mp;
	c.recv.align = 64;
	received_len = ended = 0;
	feed(&c, first, sizeof(first) - 1);
	assert_int_equal(ended, 0);
	feed(&c, rest, sizeof(rest) - 1);
	assert_int_equal(ended, 1);
	assert_int_equal(end_status, 0);
	assert_null(c.pfn_data);
	assert_int_equal(received_len, 4);
	assert_memory_equal(received, "file", 4);
	assert_int_equal(c.recv.len, 4);
	assert_memory_equal(c.recv.buf, "NEXT", 4);
	mg_iobuf_free(&c.recv);
}

static void test_delimiter_respects_content_length(void **state)
{
	const char received_data[] = "file\r\n--XYZ--\r\nNEXT";
	size_t body_len = sizeof(received_data) - 1 - strlen("NEXT");

	(void)state;
	/* Try every body limit and every split into two reads. */
	for (size_t declared = 0; declared <= body_len; declared++) {
		for (size_t split = 0; split <= sizeof(received_data) - 1; split++) {
			struct mg_connection c = {0};
			struct mg_http_multipart_stream *mp = calloc(1, sizeof(*mp));

			assert_non_null(mp);
			mp->boundary = mg_strdup(mg_str("XYZ"));
			assert_non_null(mp->boundary.buf);
			mp->state = MPS_WAITING_FOR_CHUNK;
			mp->remaining = declared;
			c.pfn_data = mp;
			c.recv.align = 64;
			received_len = ended = 0;
			/* Also retry once with the complete body buffered and IPC busy. */
			block_data = declared == body_len && split == sizeof(received_data) - 1;
			feed(&c, received_data, split);
			if (block_data) {
				assert_int_equal(ended, 0);
				block_data = 0;
				feed(&c, NULL, 0);
			}
			feed(&c, received_data + split, sizeof(received_data) - 1 - split);
			assert_int_equal(ended, 1);
			assert_int_equal(end_status, declared == body_len ? 0 : -1);
			assert_null(c.pfn_data);
			assert_true(received_len <= declared);
			if (declared == body_len) {
				assert_int_equal(received_len, 4);
				assert_memory_equal(received, "file", 4);
				assert_int_equal(c.recv.len, 4);
				assert_memory_equal(c.recv.buf, "NEXT", 4);
			}
			mg_iobuf_free(&c.recv);
			mg_iobuf_free(&c.send);
		}
	}
}

static void test_file_length_with_part_headers(void **state)
{
	const char *extra_headers[] = { "", "Content-Type: application/octet-stream\r\n",
		"Content-Type: application/octet-stream\r\nX-Test: value\r\n" };
	char body[256];

	(void)state;
	for (size_t i = 0; i < sizeof(extra_headers) / sizeof(extra_headers[0]); i++) {
		size_t len = snprintf(body, sizeof(body),
			"--XYZ\r\nContent-Disposition: form-data; name=\"file\"; filename=\"a\"\r\n%s\r\nfile\r\n--XYZ--\r\n",
			extra_headers[i]);
		assert_true(len < sizeof(body));
		for (size_t split = 0; split <= len; split++) {
			struct mg_connection c = {0};
			struct mg_http_multipart_stream *mp = calloc(1, sizeof(*mp));

			assert_non_null(mp);
			mp->boundary = mg_strdup(mg_str("XYZ"));
			assert_non_null(mp->boundary.buf);
			mp->len = mp->remaining = len;
			c.pfn_data = mp;
			c.recv.align = 64;
			received_len = begun = ended = 0;
			feed(&c, body, split);
			feed(&c, body + split, len - split);
			assert_int_equal(begun, 1);
			assert_int_equal(ended, 1);
			assert_int_equal(begin_len, 4);
			assert_int_equal(received_len, 4);
			mg_iobuf_free(&c.recv);
		}
	}
}

static void test_reject_missing_content_length(void **state)
{
	const char request[] =
		"POST /upload HTTP/1.1\r\nContent-Type: multipart/form-data; boundary=XYZ\r\n\r\n";
	struct mg_connection c = {0};
	struct mg_http_message hm;

	(void)state;
	assert_true(mg_http_parse(request, strlen(request), &hm) > 0);
	test_multipart_upload_handler(&c, MG_EV_READ, &hm);
	assert_null(c.pfn_data);
	assert_int_equal(c.data[0], 'M');
	assert_true(c.is_draining);
	assert_true(c.send.len >= strlen("HTTP/1.1 400 "));
	assert_memory_equal(c.send.buf, "HTTP/1.1 400 ", strlen("HTTP/1.1 400 "));
	mg_iobuf_free(&c.send);
}

static void test_reject_unsupported_content_type(void **state)
{
	const char *requests[] = {
		"POST /upload HTTP/1.1\r\nContent-Type: application/octet-stream\r\nContent-Length: 0\r\n\r\n",
		"POST /upload HTTP/1.1\r\nContent-Length: 0\r\n\r\n",
	};

	(void)state;
	for (size_t i = 0; i < sizeof(requests) / sizeof(requests[0]); i++) {
		struct mg_connection c = {0};
		struct mg_http_message hm;

		assert_true(mg_http_parse(requests[i], strlen(requests[i]), &hm) > 0);
		test_multipart_upload_handler(&c, MG_EV_READ, &hm);
		assert_null(c.pfn_data);
		assert_true(c.is_draining);
		assert_true(c.send.len >= strlen("HTTP/1.1 415 "));
		assert_memory_equal(c.send.buf, "HTTP/1.1 415 ", strlen("HTTP/1.1 415 "));
		mg_iobuf_free(&c.send);
	}
}

static void test_multipart_content_type_case_insensitive(void **state)
{
	const char request[] = "POST /upload HTTP/1.1\r\n"
		"Content-Type: Multipart/Form-Data; boundary=XYZ\r\n"
		"Content-Length: 100\r\n\r\n";
	struct mg_connection c = {0};
	struct mg_http_message hm;

	(void)state;
	assert_int_equal(mg_iobuf_add(&c.recv, 0, request, strlen(request)), strlen(request));
	assert_true(mg_http_parse((char *)c.recv.buf, c.recv.len, &hm) > 0);
	test_multipart_upload_handler(&c, MG_EV_READ, &hm);
	assert_non_null(c.pfn_data);
	assert_false(c.is_draining);
	test_multipart_upload_handler(&c, MG_EV_CLOSE, NULL);
	mg_iobuf_free(&c.recv);
	mg_iobuf_free(&c.send);
}

static void test_reject_closing_boundary_without_part(void **state)
{
	const char body[] = "data\r\n--XYZ--\r\n";
	(void)state;
	for (size_t split = 0; split < sizeof(body); split++) {
		struct mg_connection c = {0};
		struct mg_http_multipart_stream *mp = calloc(1, sizeof(*mp));

		assert_non_null(mp);
		mp->boundary = mg_strdup(mg_str("XYZ"));
		mp->len = mp->remaining = sizeof(body) - 1;
		c.pfn_data = mp;
		c.recv.align = 64;
		begun = ended = 0;
		feed(&c, body, split);
		feed(&c, body + split, sizeof(body) - 1 - split);
		assert_int_equal(begun, 0);
		assert_int_equal(ended, 1);
		assert_int_equal(end_status, -1);
		assert_null(c.pfn_data);
		assert_true(c.is_draining);
		assert_true(c.send.len >= strlen("HTTP/1.1 400 "));
		assert_memory_equal(c.send.buf, "HTTP/1.1 400 ", strlen("HTTP/1.1 400 "));
		mg_iobuf_free(&c.recv);
		mg_iobuf_free(&c.send);
	}
}

/*
 * The boundary and the part headers are parsed when they are complete.
 * If they fill the receive buffer, mongoose stops reading and the upload
 * cannot make progress: it must be rejected instead of waiting forever.
 */
static void test_reject_headers_filling_receive_buffer(void **state)
{
	static const char *const start[] = { "", "--XYZ\r\n" };
	/* feed blocks like a socket read: the parser rescans the buffer each time */
	static char filler[4096];
	(void)state;
	for (size_t i = 0; i < sizeof(filler); i += 64) {
		memset(filler + i, 'a', 62);
		memcpy(filler + i + 62, "\r\n", 2);
	}
	for (size_t i = 0; i < sizeof(start) / sizeof(start[0]); i++) {
		struct mg_connection c = {0};
		struct mg_http_multipart_stream *mp = calloc(1, sizeof(*mp));

		assert_non_null(mp);
		mp->boundary = mg_strdup(mg_str("XYZ"));
		mp->len = mp->remaining = 100000000;
		c.pfn_data = mp;
		c.recv.align = 64;
		begun = ended = 0;
		feed(&c, start[i], strlen(start[i]));
		while (c.recv.len < MG_MAX_RECV_SIZE) {
			assert_false(c.is_draining);
			feed(&c, filler, sizeof(filler));
		}
		assert_int_equal(begun, 0);
		assert_true(c.is_draining);
		assert_true(c.send.len >= strlen("HTTP/1.1 413 "));
		assert_memory_equal(c.send.buf, "HTTP/1.1 413 ", strlen("HTTP/1.1 413 "));
		/* the stream is kept for the finalization at close */
		assert_ptr_equal(c.pfn_data, mp);
		test_multipart_upload_handler(&c, MG_EV_CLOSE, NULL);
		assert_int_equal(ended, 1);
		assert_true(end_status < 0);
		assert_null(c.pfn_data);
		mg_iobuf_free(&c.recv);
		mg_iobuf_free(&c.send);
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
		cmocka_unit_test(test_file_bytes_survive_every_packet_split),
		cmocka_unit_test(test_first_delimiter_finishes_upload),
		cmocka_unit_test(test_waits_for_declared_body_after_delimiter),
		cmocka_unit_test(test_delimiter_respects_content_length),
		cmocka_unit_test(test_file_length_with_part_headers),
		cmocka_unit_test(test_reject_missing_content_length),
		cmocka_unit_test(test_reject_unsupported_content_type),
		cmocka_unit_test(test_multipart_content_type_case_insensitive),
		cmocka_unit_test(test_reject_closing_boundary_without_part),
		cmocka_unit_test(test_reject_headers_filling_receive_buffer),
		cmocka_unit_test(test_disconnect_reports_error_and_frees_stream),
	};

	return cmocka_run_group_tests(tests, NULL, NULL);
}
