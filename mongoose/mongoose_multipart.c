/*
 * Copyright (c) 2004-2013 Sergey Lyubka
 * Copyright (c) 2013-2020 Cesanta Software Limited
 * All rights reserved
 *
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * This software is dual-licensed: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation. For the terms of this
 * license, see <http://www.gnu.org/licenses/>.
 *
 * You are free to use this software under the terms of the GNU General
 * Public License, but WITHOUT ANY WARRANTY; without even the implied
 * warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details.
 *
 * Alternatively, you can license this software under a commercial
 * license, as set out in <https://www.cesanta.com/license>.
 */

#include "mongoose_multipart.h"
#include <strings.h>

enum mg_http_multipart_stream_state {
	MPS_BEGIN,
	MPS_WAITING_FOR_BOUNDARY,
	MPS_WAITING_FOR_CHUNK,
	MPS_GOT_BOUNDARY,
	MPS_WAITING_FOR_HTTP_BODY,
	MPS_FINALIZE,
	MPS_FINISHED
};

struct mg_http_multipart_stream {
	struct mg_http_part part;
	struct mg_str boundary;
	void *user_data;
	enum mg_http_multipart_stream_state state;
	int processing_part;
	int data_avail;
	int status;
	int closing;
	size_t len;
	size_t remaining; /* HTTP body bytes not yet removed from recv */
};

static void mg_http_free_proto_data_mp_stream(
		struct mg_http_multipart_stream *mp) {
	free((void *) mp->boundary.buf);
	free((void *) mp->part.name.buf);
	free((void *) mp->part.filename.buf);
	memset(mp, 0, sizeof(*mp));
}

static const char *mg_strstr(const struct mg_str haystack,
                      const struct mg_str needle) {
  size_t i;
  if (needle.len > haystack.len) return NULL;
  if (needle.len == 0) return haystack.buf;
  for (i = 0; i <= haystack.len - needle.len; i++) {
    if (memcmp(haystack.buf + i, needle.buf, needle.len) == 0) {
      return haystack.buf + i;
    }
  }
  return NULL;
}

static void mg_http_multipart_begin(struct mg_connection *c,
									struct mg_http_message *hm) {
	struct mg_http_multipart_stream *mp_stream;
	struct mg_str *ct;
	struct mg_iobuf *io = &c->recv;

	struct mg_str boundary;

	ct = mg_http_get_header(hm, "Content-Type");
	if (ct == NULL) {
		/* We need more data - or it isn't multipart message */
		return;
	}

	/* Content-type should start with "multipart" */
	if (ct->len < 9 || strncasecmp(ct->buf, "multipart", 9) != 0) {
		return;
	}
	if (mg_http_get_header(hm, "Content-Length") == NULL) {
		mg_http_reply(c, 400, "", "%s", "Content-Length required\n");
		c->is_draining = 1;
		return;
	}

	boundary = mg_http_get_header_var(*ct, mg_str_n("boundary", 8));
	if (boundary.len == 0) {
		/*
		 * Content type is multipart, but there is no boundary,
		 * probably malformed request
		 */
		c->is_draining = 1;
		MG_DEBUG(("invalid request"));
		return;
	}

	/* If we reach this place - that is multipart request */

	if (c->pfn_data != NULL) {
		/*
		 * Another streaming request was in progress,
		 * looks like protocol error
		 */
		c->is_draining = 1;
	} else {
		mp_stream = (struct mg_http_multipart_stream *) calloc(1, sizeof(struct mg_http_multipart_stream));
		if (mp_stream == NULL) {
			mg_http_reply(c, 500, "", "%s", "Out of memory\n");
			c->is_draining = 1;
			return;
		}
		mp_stream->state = MPS_BEGIN;
		mp_stream->boundary = mg_strdup(boundary);
		mp_stream->part.name.buf = mp_stream->part.filename.buf = NULL;
		mp_stream->part.name.len = mp_stream->part.filename.len = 0;
		mp_stream->len = hm->body.len;
		mp_stream->remaining = hm->body.len;
		c->pfn_data = mp_stream;
		mg_iobuf_del(io, 0, hm->head.len);
	}
}

#define CONTENT_DISPOSITION "Content-Disposition: "

static size_t mg_http_multipart_call_handler(struct mg_connection *c, int ev,
											 const char *data,
											 size_t data_len) {
	struct mg_http_multipart mp;
	struct mg_http_multipart_stream *mp_stream = c->pfn_data;
	memset(&mp, 0, sizeof(mp));

	mp.part.name = mp_stream->part.name;
	mp.part.filename = mp_stream->part.filename;
	mp.user_data = mp_stream->user_data;
	mp.part.body.buf = (char*) data;
	mp.part.body.len = data_len;
	mp.num_data_consumed = data_len;
	mp.len = mp_stream->len;
	mp.status = mp_stream->status;
	mp.closing = mp_stream->closing;
	mg_call(c, ev, &mp);
	/* mg_http_reply() clears pfn_data; keep the stream until finalization. */
	c->pfn_data = mp_stream;
	mp_stream->user_data = mp.user_data;
	mp_stream->data_avail = (mp.num_data_consumed != data_len);
	return mp.num_data_consumed;
}

static void mg_http_multipart_finalize(struct mg_connection *c) {
	struct mg_http_multipart_stream *mp_stream = c->pfn_data;

	mg_http_multipart_call_handler(c, MG_EV_HTTP_PART_END, NULL, 0);
	mg_http_free_proto_data_mp_stream(mp_stream);
	mp_stream->state = MPS_FINISHED;
	free(mp_stream);
	c->pfn_data = NULL;
	c->data[0] = '\0';
}

static int mg_http_multipart_wait_for_boundary(struct mg_connection *c) {
	const char *boundary;
	struct mg_iobuf *io = &c->recv;
	struct mg_http_multipart_stream *mp_stream = c->pfn_data;

	if (mp_stream->boundary.len == 0) {
		mp_stream->state = MPS_FINALIZE;
		MG_DEBUG(("Invalid request: boundary not initialized"));
		return 0;
	}

	if ((int) io->len < mp_stream->boundary.len + 2) {
		return 0;
	}

	boundary = mg_strstr(mg_str_n((char *) io->buf, io->len), mp_stream->boundary);
	if (boundary != NULL) {
		const char *boundary_end = (boundary + mp_stream->boundary.len);
		if (io->len - (boundary_end - (char *) io->buf) < 4) {
			return 0;
		}
		if (strncmp(boundary_end, "--\r\n", 4) == 0) {
			if (mp_stream->processing_part == 0) {
				mp_stream->status = -1;
				mg_http_reply(c, 400, "", "%s", "Missing multipart part\n");
				/* mg_http_reply clears pfn_data; finalization needs it. */
				c->pfn_data = mp_stream;
				c->is_draining = 1;
			}
			mp_stream->state = MPS_FINALIZE;
			mg_iobuf_del(io, 0, (boundary_end - (char *) io->buf) + 4);
		} else {
			mp_stream->state = MPS_GOT_BOUNDARY;
		}
	} else {
		return 0;
	}

	return 1;
}

static size_t mg_get_line_len(const char *buf, size_t buf_len) {
	size_t len = 0;
	while (len < buf_len && buf[len] != '\n') len++;
	return len == buf_len ? 0 : len + 1;
}

/*
 * The length of the body is estimated by subtracting the multipart
 * overhead: do not wrap around if the client sends wrong data.
 */
static void mg_http_multipart_sub_len(struct mg_http_multipart_stream *mp_stream,
				      size_t n)
{
	mp_stream->len = (mp_stream->len > n) ? mp_stream->len - n : 0;
}

static int mg_http_multipart_process_boundary(struct mg_connection *c) {
	size_t data_size;
	const char *boundary, *block_begin;
	struct mg_iobuf *io = &c->recv;
	struct mg_http_multipart_stream *mp_stream = c->pfn_data;
	size_t line_len;
	size_t original_len = mp_stream->len;
	boundary = mg_strstr(mg_str_n((char *) io->buf, io->len), mp_stream->boundary);
	block_begin = boundary + mp_stream->boundary.len + 2;
	data_size = io->len - (block_begin - (char *) io->buf);
	/* Opening and closing delimiter lines, including their CRLFs. */
	mg_http_multipart_sub_len(mp_stream, (2 * mp_stream->boundary.len) + 12);

	while (data_size > 0 &&
		   (line_len = mg_get_line_len(block_begin, data_size)) != 0) {
		if (memchr(block_begin, '\0', line_len)) {
			mp_stream->status = -1;
			mg_http_reply(c, 400, "", "%s", "Invalid multipart header\n");
			c->pfn_data = mp_stream;
			c->is_draining = 1;
			mp_stream->state = MPS_FINALIZE;
			return 1;
		}
		mg_http_multipart_sub_len(mp_stream, line_len);
		if (line_len > sizeof(CONTENT_DISPOSITION) &&
			strncasecmp(block_begin, CONTENT_DISPOSITION,
						sizeof(CONTENT_DISPOSITION) - 1) == 0) {
			struct mg_str header;

			header.buf = (char*) (block_begin + sizeof(CONTENT_DISPOSITION) - 1);
			header.len = line_len - sizeof(CONTENT_DISPOSITION) - 1;

			/* A part can have more Content-Disposition headers, drop previous values */
			free((void *) mp_stream->part.name.buf);
			free((void *) mp_stream->part.filename.buf);
			mp_stream->part.name = mg_strdup(mg_http_get_header_var(header, mg_str_n("name", 4)));
			mp_stream->part.filename = mg_strdup(mg_http_get_header_var(header, mg_str_n("filename", 8)));

			block_begin += line_len;
			data_size -= line_len;

			continue;
		}

		if (line_len == 2 && strncasecmp(block_begin, "\r\n", 2) == 0) {
			if (mp_stream->processing_part != 0) {
				mg_http_multipart_call_handler(c, MG_EV_HTTP_PART_END, NULL, 0);
			}

			mg_http_multipart_call_handler(c, MG_EV_HTTP_PART_BEGIN, NULL, 0);
			mp_stream->state = MPS_WAITING_FOR_CHUNK;
			mp_stream->processing_part++;

			mg_iobuf_del(io, 0, block_begin - (char *) io->buf + 2);
			return 1;
		}

		block_begin += line_len;
		data_size -= line_len;
	}

	/* Incomplete headers will be parsed again with the next read. */
	mp_stream->len = original_len;
	mp_stream->state = MPS_WAITING_FOR_BOUNDARY;

	return 0;
}

static int mg_http_multipart_continue_wait_for_chunk(struct mg_connection *c) {
	struct mg_http_multipart_stream *mp_stream = c->pfn_data;
	struct mg_iobuf *io = &c->recv;
	size_t marker_len = mp_stream->boundary.len + 4; /* \r\n--boundary */
	size_t delimiter_len = 0;
	size_t data_len;

	/* Keep enough bytes for a closing delimiter split across reads. */
	data_len = io->len > marker_len + 3 ? io->len - (marker_len + 3) : 0;
	for (size_t i = 0; i + marker_len + 2 <= io->len; i++) {
		const char *tail = (char *) io->buf + i + marker_len;

		if (memcmp(io->buf + i, "\r\n--", 4) != 0 ||
		    memcmp(io->buf + i + 4, mp_stream->boundary.buf,
			   mp_stream->boundary.len) != 0)
			continue;

		if (memcmp(tail, "\r\n", 2) == 0) {
			delimiter_len = marker_len + 2;
		} else if (i + marker_len + 4 <= io->len &&
			   memcmp(tail, "--\r\n", 4) == 0) {
			delimiter_len = marker_len + 4;
		} else
			continue;
		data_len = i;
		break;
	}

	if (data_len > 0) {
		size_t consumed = mg_http_multipart_call_handler(c, MG_EV_HTTP_PART_DATA,
				 (char *) io->buf, data_len);
		mg_iobuf_del(io, 0, consumed);
		if (consumed != data_len)
			return 0;
	}
	if (delimiter_len == 0)
		return 0;

	mg_iobuf_del(io, 0, delimiter_len);
	/* Finish the first file, but wait for the complete declared HTTP body. */
	mp_stream->state = MPS_WAITING_FOR_HTTP_BODY;
	return 1;
}

/*
 * Boundary and part headers are parsed when they are completely in the receive
 * buffer. If it is full before that, no progress is possible: reject the upload.
 */
static void mg_http_multipart_reject_if_full(struct mg_connection *c) {
	struct mg_http_multipart_stream *mp_stream = c->pfn_data;

	if (c->recv.len < MG_MAX_RECV_SIZE || c->is_draining)
		return;
	mg_http_reply(c, 413, "", "%s", "Multipart headers too large\n");
	/* mg_http_reply clears pfn_data; finalization needs it. */
	c->pfn_data = mp_stream;
	c->is_draining = 1;
}

static void mg_http_multipart_continue_inner(struct mg_connection *c) {
	struct mg_http_multipart_stream *mp_stream = c->pfn_data;

	if(mp_stream == NULL) {
		return;
	}

	while (1) {
		switch (mp_stream->state) {
			case MPS_BEGIN: {
				mp_stream->state = MPS_WAITING_FOR_BOUNDARY;
				break;
			}
			case MPS_WAITING_FOR_BOUNDARY: {
				if (mg_http_multipart_wait_for_boundary(c) == 0) {
					mg_http_multipart_reject_if_full(c);
					return;
				}
				break;
			}
			case MPS_GOT_BOUNDARY: {
				if (mg_http_multipart_process_boundary(c) == 0) {
					mg_http_multipart_reject_if_full(c);
					return;
				}
				break;
			}
			case MPS_WAITING_FOR_CHUNK: {
				if (mg_http_multipart_continue_wait_for_chunk(c) == 0) {
					return;
				}
				break;
			}
			case MPS_WAITING_FOR_HTTP_BODY:
				/* Ignore the remaining parts, leaving later requests untouched. */
				mg_iobuf_del(&c->recv, 0, c->recv.len);
				return;
			case MPS_FINALIZE: {
				mg_http_multipart_finalize(c);
				return;
			}
			case MPS_FINISHED: {
				return;
			}
		}
	}
}

static void mg_http_multipart_continue(struct mg_connection *c) {
	struct mg_http_multipart_stream *mp = c->pfn_data;
	struct mg_iobuf *io = &c->recv;
	size_t visible, tail, consumed;
	bool body_complete;

	if (mp == NULL) {
		return;
	}

	/* Limit the parser to bytes within the declared HTTP body. */
	body_complete = io->len >= mp->remaining;
	visible = body_complete ? mp->remaining : io->len;
	tail = io->len - visible;
	io->len = visible;

	mg_http_multipart_continue_inner(c);
	consumed = visible - io->len;

	/* Preserve any bytes buffered after the HTTP body. */
	if (tail) {
		memmove(io->buf + io->len, io->buf + visible, tail);
	}
	io->len += tail;

	if (c->pfn_data != mp) {
		return;
	}
	mp->remaining -= consumed;

	if (mp->state == MPS_WAITING_FOR_HTTP_BODY) {
		if (body_complete) {
			mp->state = MPS_FINALIZE;
			mg_http_multipart_continue_inner(c);
		}
		return;
	}

	if (body_complete && !mp->data_avail && !c->is_draining) {
		mp->status = -1;
		mg_http_reply(c, 400, "", "%s", "Incomplete multipart body\n");
		c->pfn_data = mp;
		c->is_draining = 1;
		mp->state = MPS_FINALIZE;
		mg_http_multipart_continue_inner(c);
	}
}

void multipart_upload_handler(struct mg_connection *c, int ev, void *ev_data)
{
	struct mg_http_message *hm = (struct mg_http_message *) ev_data;
	struct mg_http_multipart_stream *mp_stream = c->pfn_data;
	struct mg_str *s;

	if (mp_stream != NULL) {
		if (ev == MG_EV_CLOSE) {
			/*
			 * The connection is closed, but data that the peer sent
			 * before can still wait in the receive buffer, because
			 * the handler did not consume it (a busy installer).
			 * Parse it a last time: the handler is told to take all
			 * of it, and a request that turns out to be complete is
			 * finished as such.
			 */
			mp_stream->closing = 1;
			mg_http_multipart_continue(c);
			/* Finalizing frees the stream and clears pfn_data. */
			if (c->pfn_data == mp_stream) {
				/*
				 * Multipart message is still in progress.
				 * Finish part and request with an error flag.
				 */
				mp_stream->status = -1;
				mp_stream->state = MPS_FINALIZE;
				mg_http_multipart_continue(c);
			}
		} else if (mp_stream->boundary.len != 0 &&
			   (ev == MG_EV_READ || ev == MG_EV_HTTP_MSG ||
			    (ev == MG_EV_POLL && mp_stream->data_avail))) {
			mg_http_multipart_continue(c);
		}
		return;
	}

	if (ev == MG_EV_READ || ev == MG_EV_HTTP_MSG) {
		if(mg_strcasecmp(hm->method, mg_str("POST")) != 0) {
			if (mg_strcasecmp(hm->method, mg_str("HEAD")) == 0)
				mg_printf(c, "HTTP/1.1 405 Method Not Allowed\r\nAllow: POST\r\n\r\n");
			else
				mg_http_reply(c, 405, "Allow: POST\r\n", "%s", "Method Not Allowed\n");
			c->is_draining = 1;
			return;
		}
		s = mg_http_get_header(hm, "Content-Type");
		if (s != NULL && s->len >= 9 && strncasecmp(s->buf, "multipart", 9) == 0) {
			/* New request - new proto data */
			c->data[0] = 'M';

			mg_http_multipart_begin(c, hm);
			mg_http_multipart_continue(c);
			return;
		}
		mg_http_reply(c, 415, "", "%s", "Unsupported Media Type\n");
		c->is_draining = 1;
	}
}
