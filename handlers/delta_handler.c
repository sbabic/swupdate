/*
 * (C) Copyright 2021
 * Stefano Babic, stefano.babic@swupdate.org.
 *
 * SPDX-License-Identifier:     GPL-2.0-only
 */

/*
 * This handler computes the difference between an artifact
 * and an image on the device, and download the missing chunks.
 * The resulting image is then passed to a chained handler for
 * installing.
 * The handler uses own properties and it shares th same
 * img struct with the chained handler. All other fields
 * in sw-description are reserved for the chain handler, that
 * works as if there is no delta handler in between.
 */

#include <stdbool.h>
#include <stdio.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdlib.h>
#include <errno.h>
#include <limits.h>
#include <string.h>
#include <handler.h>
#include <signal.h>
#include <zck.h>
#include <zlib.h>
#include <util.h>
#include <swupdate_crypto.h>
#include <pctl.h>
#include <pthread.h>
#include <fs_interface.h>
#include <sys/mman.h>
#include "delta_handler.h"
#include "multipart_parser.h"
#include "zchunk_range.h"
#include "handler_helpers.h"
#include "swupdate_image.h"
#include "swupdate_crypto.h"
#include "cpiohdr.h"		/* fill_buffer() */

#define DEFAULT_MAX_RANGES	10	/* Apache has default = 200 */
/*
 * A chunk download that fails is requested again from the first chunk not
 * yet written. Give up after this many failures in a row without a chunk
 * written in between. Both can be set with the properties max-retries and
 * retry-delay.
 */
#define DEFAULT_DWL_MAX_RETRIES		5
#define DEFAULT_DWL_RETRY_DELAY_S	5
#define BUFF_SIZE		16384

const char *handlername = "delta";
void delta_handler(void);

/*
 * Structure passed to callbacks
 */
/*
 * state machine when answer from
 * server is parsed.
 */
typedef enum {
	NOTRUNNING,
	WAITING_FOR_HEADERS,
	WAITING_FOR_BOUNDARY,
	WAITING_FOR_FIRST_DATA,
	WAITING_FOR_DATA,
	END_TRANSFER
} dwl_state_t;

/*
 * There are two kind of answer from an HTTP Range request:
 * - if just one range is selected, the server sends a
 *   content-range header with the delivered bytes as
 *   <start>-<end>/<totalbytes>
 * - if multiple ranges are requested, the server sends
 *   a multipart answer and sends a header with
 *   Content-Type: multipart/byteranges; boundary=<boundary>
 */
typedef enum {
	NONE_RANGE,	/* Range not found in Headers */
	SINGLE_RANGE,
	MULTIPART_RANGE
} range_type_t;

struct dwlchunk {
	unsigned char *buf;
	size_t chunksize;
	size_t nbytes;
	bool completed;
};

struct hnd_priv {
	/* Attributes retrieved from sw-descritpion */
	char *url;			/* URL to get full ZCK file */
	char *srcdev;			/* device as source for comparison */
	bool resume;			/* reuse chunks left on device by an interrupted update */
	char *chainhandler;		/* Handler to pass the decompressed image */
	struct chain_handler_data chain_handler_data;
	zck_log_type zckloglevel;	/* if found, set log level for ZCK to this */
	bool detectsrcsize;		/* if set, try to compute size of filesystem in srcdev */
	unsigned long long srcsize;	/* Size of source */
	unsigned long max_ranges;	/* Max allowed ranges (configured via sw-description) */
	unsigned int max_retries;	/* Max retries without progress (configured via sw-description) */
	unsigned int retry_delay;	/* Seconds before a retry (configured via sw-description) */
	/* Data to be transferred to chain handler */
	struct img_type img;
	int fdout;
	int fdsrc;
	zckCtx *tgt;
	/* Structures for downloading chunks */
	bool dwlrunning;
	range_type_t range_type;	/* Single or multipart */
	char boundary[SWUPDATE_GENERAL_STRING_SIZE];
	int pipetodwl;			/* pipe to downloader process */
	dwl_state_t dwlstate;		/* for internal state machine */
	range_answer_t *answer;			/* data from downloader */
	uint32_t reqid;			/* Current request id to downloader */
	struct dwlchunk current;	/* Structure to collect data for working chunk */
	zckChunk *chunk;		/* Current chunk to be processed */
	size_t rangelen;		/* Value from Content-range header */
	size_t rangestart;		/* Value from Content-range header */
	bool content_range_received;	/* Flag to indicate that last header is content-range */
	bool error_in_parser;		/* Flag to report if an error occurred */
	bool dwl_failed;		/* downloader answered RANGE_ERROR */
	long dwl_http_code;		/* HTTP status reported with RANGE_ERROR */
	zckChunk *retry_chunk;		/* first unwritten chunk at last failure */
	unsigned int dwl_retries;	/* failures in a row at retry_chunk */
	multipart_parser *parser;	/* pointer to parser, allocated at any download */
	/* Some nice statistics */
	size_t bytes_to_be_reused;
	size_t bytes_to_download;
	size_t totaldwlbytes;		/* bytes downloaded, including headers */
	/* flags to improve logging */
	bool debugchunks;
};

static bool copy_existing_chunks(zckChunk **dstChunk, struct hnd_priv *priv);

static int verify_chunk_hash(const unsigned char *buf, size_t len,
			     const unsigned char *expected)
{
	unsigned char md[64];
	unsigned int md_len = 0;
	void *dgst;
	int ret;

	dgst = swupdate_HASH_init(SHA_DEFAULT);
	if (!dgst)
		return -EFAULT;
	ret = swupdate_HASH_update(dgst, buf, len);
	if (ret >= 0)
		ret = swupdate_HASH_final(dgst, md, &md_len);
	swupdate_HASH_cleanup(dgst);
	if (ret < 0 || md_len != SHA256_HASH_LENGTH ||
	    swupdate_HASH_compare(expected, md))
		return -EFAULT;
	return 0;
}

/*
 * Callbacks for multipart parsing.
 */
static int network_process_data(multipart_parser* p, const char *at, size_t length)
{
	struct hnd_priv *priv = (struct hnd_priv *)multipart_parser_get_data(p);
	size_t nbytes = length;
	const char *bufSrc = at;
	int ret;

	/* Stop if previous error occurred */
	if (priv->error_in_parser)
		return -EFAULT;

	while (nbytes) {
		size_t to_be_filled = priv->current.chunksize - priv->current.nbytes;
		size_t tobecopied = min(nbytes, to_be_filled);
		memcpy(&priv->current.buf[priv->current.nbytes], bufSrc, tobecopied);
		priv->current.nbytes += tobecopied;
		nbytes -= tobecopied;
		bufSrc += tobecopied;
		/*
		 * Chunk complete, it must be copied
		 */
		if (priv->current.nbytes == priv->current.chunksize) {
			char *sha = zck_get_chunk_digest(priv->chunk);
			unsigned char hash[SHA256_HASH_LENGTH];	/* SHA-256 is 32 byte */
			ascii_to_hash(hash, sha);
			free(sha);

			if (priv->debugchunks)
				TRACE("Copying chunk %zd from NETWORK, size %zu",
					zck_get_chunk_number(priv->chunk),
					priv->current.chunksize);
			if (priv->current.chunksize != 0) {
				ret = verify_chunk_hash(priv->current.buf,
							priv->current.chunksize, hash);
				if (ret)
					ERROR("Chunk %zd: hash mismatch",
					      zck_get_chunk_number(priv->chunk));
				else {
					struct swupdate_copy copy = {
						.inbuf = priv->current.buf,
						.out = &priv->fdout,
						.nbytes = priv->current.chunksize,
						.compressed = COMPRESSED_ZSTD,
						.hash = hash,
					};
					ret = copyfile(&copy);
				}
			} else
				ret = 0; /* skipping, nothing to be copied */
			/* Buffer can be discarged */
			free(priv->current.buf);
			priv->current.buf = NULL;
			/*
			 * if an error occurred, stops
			 */
			if (ret) {
				ERROR("copyfile failed !");
				priv->error_in_parser = true;
				return -EFAULT;
			}
			/*
			 * Set the chunk as completed and switch to next one
			 */
			priv->chunk = zck_get_next_chunk(priv->chunk);
			if (!priv->chunk && nbytes > 0) {
				WARN("Still data in range, but no chunks anymore !");
				close(priv->fdout);
			}
			if (!priv->chunk)
				break;

			size_t current_chunk_size = zck_get_chunk_comp_size(priv->chunk);
			priv->current.buf = (unsigned char *)malloc(current_chunk_size);
			if (!priv->current.buf) {
				ERROR("OOM allocating new chunk %zu!", current_chunk_size);
				priv->error_in_parser = true;
				return -ENOMEM;
			}

			priv->current.nbytes = 0;
			priv->current.chunksize = current_chunk_size;
		}
	}
	return 0;
}

/*
 * This is called after headers are processed. Allocate a
 * buffer big enough to contain the next chunk to be processed
 */
static int multipart_data_complete(multipart_parser* p)
{
	struct hnd_priv *priv = (struct hnd_priv *)multipart_parser_get_data(p);
	size_t current_chunk_size;

	current_chunk_size = zck_get_chunk_comp_size(priv->chunk);
	priv->current.buf = (unsigned char *)malloc(current_chunk_size);
	priv->current.nbytes = 0;
	priv->current.chunksize = current_chunk_size;
	/*
	 * Buffer check should be done in each callback
	 */
	if (!priv->current.buf) {
		ERROR("OOM allocating new chunk !");
		return -ENOMEM;
	}

	return 0;
}

/*
 * This is called after a range is completed and before next range
 * is processed. Between two ranges, chunks are taken from SRC.
 * Checks which chunks should be copied and copy them until a chunk must
 * be retrieved from network
 */
static int multipart_data_end(multipart_parser* p)
{
	struct hnd_priv *priv = (struct hnd_priv *)multipart_parser_get_data(p);
	free(priv->current.buf);
	priv->current.buf = NULL;
	priv->content_range_received = true;
	if (!copy_existing_chunks(&priv->chunk, priv)) {
		priv->error_in_parser = true;
		return -EFAULT;
	}
	return 0;
}

/*
 * Set multipart parser callbacks.
 * No need at the moment to process multipart headers
 */
static multipart_parser_settings multipart_callbacks = {
	.on_part_data = network_process_data,
	.on_headers_complete = multipart_data_complete,
	.on_part_data_end = multipart_data_end
};

/*
 * Debug function to output all chunks and show if the chunk
 * can be copied from current software or must be downloaded
 */
static size_t get_total_size(zckCtx *zck, zckChunk *first, struct hnd_priv *priv) {
	zckChunk *iter = zck_get_first_chunk(zck);
	bool resumed = iter != first;
	size_t pos = 0;
	priv->bytes_to_be_reused = 0;
	priv->bytes_to_download = 0;
	if (priv->debugchunks)
		TRACE("Index        Typ HASH %*c START(chunk) SIZE(uncomp) Pos(Device) SIZE(comp)",
			(((int)zck_get_chunk_digest_size(zck) * 2) - (int)strlen("HASH")), ' '
		);
	while (iter) {
		if (iter == first)
			resumed = false;
		if (priv->debugchunks)
			TRACE("%12zd %s %s %12zd %12zd %12zu %12zd",
				zck_get_chunk_number(iter),
				zck_get_chunk_valid(iter) ? "SRC" : "DST",
				zck_get_chunk_digest_uncompressed(iter),
				zck_get_chunk_start(iter),
				zck_get_chunk_size(iter),
				pos,
				zck_get_chunk_comp_size(iter));

		pos += zck_get_chunk_size(iter);
		if (!resumed && !zck_get_chunk_valid(iter)) {
			priv->bytes_to_download += zck_get_chunk_comp_size(iter);
		} else if (!resumed) {
			priv->bytes_to_be_reused += zck_get_chunk_size(iter);
		}
		iter = zck_get_next_chunk(iter);
	}

	INFO("Total bytes to be reused     : %12zu\n", priv->bytes_to_be_reused);
	INFO("Total bytes to be downloaded : %12zu\n", priv->bytes_to_download);

	return pos;
}

/*
 * Get attributes from sw-description
 */
/*
 * Read an unsigned property, def is used if it is not set
 */
static int get_uint_property(struct img_type *img, const char *name,
			     unsigned int def, unsigned int *value)
{
	const char *s = dict_get_value(&img->properties, name);
	char *endp;
	unsigned long v;

	*value = def;
	if (!s)
		return 0;

	errno = 0;
	v = strtoul(s, &endp, 10);
	if (errno || endp == s || *endp != '\0' || v > UINT_MAX || strchr(s, '-')) {
		ERROR("Wrong value for %s: %s", name, s);
		return -EINVAL;
	}
	*value = v;

	return 0;
}

static int delta_retrieve_attributes(struct img_type *img, struct hnd_priv *priv) {
	if (!priv)
		return -EINVAL;

	priv->zckloglevel = ZCK_LOG_DDEBUG;
	priv->url = dict_get_value(&img->properties, "url");

	/*
	 * Check if URL is not set and must be retrieved from the global list
	 */
	if (!priv->url || !strcmp(priv->url, "dynamic")) {
		char *zckfile;
		zckfile = dict_get_value(&img->properties, "zckfile");
		if (!zckfile) {
			ERROR("External URL is not set neither in sw-description nor passed as URL");
			return -EINVAL;
		}
		priv->url = dict_get_value(img->urls, zckfile);
		if (priv->url) {
			TRACE("ZCK Url set to " URL_FMT, URL_LOG(priv->url));
		}
	}

	priv->srcdev = dict_get_value(&img->properties, "source");
	priv->chainhandler = dict_get_value(&img->properties, "chain");

	if (!priv->url || !priv->srcdev ||
		!priv->chainhandler || !strcmp(priv->chainhandler, handlername)) {
		ERROR("Wrong Attributes in sw-description: url=%s source=%s, handler=%s",
			priv->url, priv->srcdev, priv->chainhandler);
		return -EINVAL;
	}

	if (strtobool(dict_get_value(&img->properties, "resume"))) {
		if (!strcmp(priv->chainhandler, "raw"))
			priv->resume = true;
		else
			WARN("resume requires chain = raw, %s is not resumed",
			     priv->chainhandler);
	}

	errno = 0;
	if (dict_get_value(&img->properties, "max-ranges"))
		priv->max_ranges = strtoul(dict_get_value(&img->properties, "max-ranges"), NULL, 10);
	if (errno || priv->max_ranges == 0)
		priv->max_ranges = DEFAULT_MAX_RANGES;

	if (get_uint_property(img, "max-retries", DEFAULT_DWL_MAX_RETRIES, &priv->max_retries) ||
	    get_uint_property(img, "retry-delay", DEFAULT_DWL_RETRY_DELAY_S, &priv->retry_delay))
		return -EINVAL;

	char *srcsize;
	srcsize = dict_get_value(&img->properties, "source-size");
	if (srcsize) {
		if (!strcmp(srcsize, "detect")) {
			priv->detectsrcsize = true;
		} else {
			priv->srcsize = ustrtoull(srcsize, NULL, 10);
			if (errno)
				WARN("source-size %s: ustrotull failed", srcsize);
		}
	}

	char *zckloglevel = dict_get_value(&img->properties, "zckloglevel");
	if (!zckloglevel)
		return 0;
	if (!strcmp(zckloglevel, "debug"))
		priv->zckloglevel = ZCK_LOG_DEBUG;
	else if (!strcmp(zckloglevel, "info"))
		priv->zckloglevel = ZCK_LOG_INFO;
	else if (!strcmp(zckloglevel, "warn"))
		priv->zckloglevel = ZCK_LOG_WARNING;
	else if (!strcmp(zckloglevel, "error"))
		priv->zckloglevel = ZCK_LOG_ERROR;
	else if (!strcmp(zckloglevel, "none"))
		priv->zckloglevel = ZCK_LOG_NONE;

	char *debug = dict_get_value(&img->properties, "debug-chunks");
	if (debug) {
		priv->debugchunks = true;
	}

	return 0;
}

/*
 * Prepare a request for the chunk downloader process
 * It fills a range_request structure with data for the
 * connection
 */

static range_request_t *prepare_range_request(const char *url, const char *range, size_t *len)
{
	range_request_t *req = NULL;

	if (!url || !len)
		return NULL;

	if (strlen(range) > RANGE_PAYLOAD_SIZE - 1) {
		ERROR("RANGE request too long !");
		return NULL;
	}
	req = (range_request_t *)calloc(1, sizeof(*req));
	if (req) {
		req->id = rand();
		req->type = RANGE_GET;
		req->urllen = strlen(url);
		req->rangelen = strlen(range);
		if (req->urllen + req->rangelen > RANGE_PAYLOAD_SIZE - 2) {
			ERROR("Range exceeds maximum %d bytes !", RANGE_PAYLOAD_SIZE - 1);
			free(req);
			return NULL;
		}
		strcpy(req->data, url);
		strcpy(&req->data[strlen(url) + 1], range);
	} else {
		ERROR("OOM preparing internal IPC !");
		return NULL;
	}

	return req;
}

/*
 * ZCK and SWUpdate have different levels for logging
 * so map them
 */
static zck_log_type map_swupdate_to_zck_loglevel(LOGLEVEL level) {

	switch (level) {
	case OFF:
		return ZCK_LOG_NONE;
	case ERRORLEVEL:
		return ZCK_LOG_ERROR;
	case WARNLEVEL:
		return ZCK_LOG_WARNING;
	case INFOLEVEL:
		return ZCK_LOG_INFO;
	case TRACELEVEL:
		return ZCK_LOG_DEBUG;
	case DEBUGLEVEL:
		return ZCK_LOG_DDEBUG;
	}
	return ZCK_LOG_ERROR;
}

static LOGLEVEL map_zck_to_swupdate_loglevel(zck_log_type lt) {
	switch (lt) {
	case ZCK_LOG_NONE:
		return OFF;
	case ZCK_LOG_ERROR:
		return ERRORLEVEL;
	case ZCK_LOG_WARNING:
		return WARNLEVEL;
	case ZCK_LOG_INFO:
		return INFOLEVEL;
	case ZCK_LOG_DEBUG:
		return TRACELEVEL;
	case ZCK_LOG_DDEBUG:
		return DEBUGLEVEL;
	}
	return loglevel;
}

/*
 * Callback for ZCK to send ZCK logs to SWUpdate instead of writing
 * into a file
 */
static void zck_log_toswupdate(const char *function, zck_log_type lt,
				const char *format, va_list args) {
	LOGLEVEL l = map_zck_to_swupdate_loglevel(lt);
	char buf[NOTIFY_BUF_SIZE];
	int pos;

	pos = snprintf(buf, NOTIFY_BUF_SIZE - 1, "(%s) ", function);
	vsnprintf(buf + pos, NOTIFY_BUF_SIZE - 1 - pos, format, args);

	switch(l) {
	case ERRORLEVEL:
		ERROR("%s", buf);
		return;
	case WARNLEVEL:
		WARN("%s", buf);
		return;
	case INFOLEVEL:
		INFO("%s", buf);
		return;
	case TRACELEVEL:
		TRACE("%s", buf);
		return;
	case DEBUGLEVEL:
		TRACE("%s", buf);
		return;
	default:
		return;
	}
}

/*
 * Create a zck Index from a file
 *
 * If maxbytes has been set, it acts as a limit for the input data.
 * If not (i.e. maxbytes==0), all the file/dev available data is used.
 */
static bool create_zckindex(zckCtx *zck, int fd, unsigned long long maxbytes)
{
	size_t bufsize = BUFF_SIZE;
	char *buf = malloc(BUFF_SIZE);
	ssize_t n = 0;
	unsigned long long count = 0;
	bool rstatus = true;

	if (!buf) {
		ERROR("OOM creating temporary buffer");
		return false;
	}
	while ((n = read(fd, buf, bufsize)) > 0) {
		if (zck_write(zck, buf, n) < 0) {
			ERROR("ZCK returns %s", zck_get_error(zck));
			free(buf);
			return false;
		}

		if(maxbytes) {
			/* Keep count only if maxbytes has been set and it's significant*/
			count += n;

			/* Stop if limit is reached*/
			if (count >= maxbytes)
				break;

			/* Be sure read up to maxbytes limit next time */
			if (BUFF_SIZE > (maxbytes - count))
				bufsize = maxbytes - count;
		}
	}

	free(buf);
	if (zck_end_chunk(zck) < 0) {
		ERROR("ZCK failed to create chunk boundary: %s", zck_get_error(zck));
		return false;
	}

	if(n < 0) {
		ERROR("Error occurred while reading data : %s", strerror(errno));
		rstatus = false;
	}

	return rstatus;
}


/*
 * Chunks must be retrieved from network, prepare an send
 * a request for the downloader
 */
static bool trigger_download(struct hnd_priv *priv)
{
	range_request_t *req = NULL;
	zckCtx *tgt = priv->tgt;
	size_t reqlen;
	zck_range *range;
	char *http_range;
	bool status = true;


	priv->boundary[0] = '\0';
	priv->dwl_failed = false;

	range = zchunk_get_missing_range(tgt, priv->chunk, priv->max_ranges);
	if (!range)
		return false;
	http_range = zchunk_get_range_char(range);
	TRACE("Range request : %s", http_range);

	req = prepare_range_request(priv->url, http_range, &reqlen);
	if (!req) {
		ERROR(" Internal chunk request cannot be prepared");
		free(range);
		free(http_range);
		return false;
	}

	/* Store request id to compare later */
	priv->reqid = req->id;
	priv->range_type = NONE_RANGE;

	if (write(priv->pipetodwl, req, sizeof(*req)) != sizeof(*req)) {
		ERROR("Cannot write all bytes to pipe");
		status = false;
	}

	free(req);
	free(range);
	free(http_range);
	priv->dwlrunning = true;
	return status;
}

/*
 * drop all temporary data collected during download
 */
static void dwl_cleanup(struct hnd_priv *priv)
{
	multipart_parser_free(priv->parser);
	priv->parser = NULL;
}

/*
 * An answer is larger than PIPE_BUF and can be received in more parts:
 * read exactly one answer.
 */
static bool read_answer(int fd, range_answer_t *answer)
{
	char *buf = (char *)answer;
	size_t nbytes = sizeof(*answer);

	while (nbytes > 0) {
		ssize_t ret = read(fd, buf, nbytes);

		if (ret < 0) {
			if (errno == EINTR)
				continue;
			ERROR("Cannot read from downloader: %s", strerror(errno));
			return false;
		}
		if (ret == 0) {
			ERROR("Downloader closed the connection");
			return false;
		}
		buf += ret;
		nbytes -= ret;
	}

	return true;
}

static bool read_and_validate_package(struct hnd_priv *priv)
{
	range_answer_t *answer = priv->answer;
	uint32_t crc;

	for (;;) {
		if (!read_answer(priv->pipetodwl, answer))
			return false;
		if (answer->id == priv->reqid)
			break;
		DEBUG("id does not match in IPC, skipping..");
	}

	/* parse_headers() terminates the payload */
	if (answer->len > RANGE_PAYLOAD_SIZE ||
	    (answer->type == RANGE_HEADERS && answer->len >= RANGE_PAYLOAD_SIZE)) {
		ERROR("Wrong length %zu in answer from downloader", answer->len);
		return false;
	}

	if (answer->type == RANGE_ERROR) {
	    /* reported by retry_network_chunks() if it gives up */
	    priv->dwl_failed = true;
	    priv->dwl_http_code = answer->http_code;
	    priv->dwlrunning = false;
	    dwl_cleanup(priv);
	    return false;
	}

	if (answer->type == RANGE_DATA) {
		crc = crc32(0, (unsigned char *)answer->data, answer->len);
		if (crc != answer->crc) {
			ERROR("Corrupted package received !");
			return false;
		}
	}

	priv->totaldwlbytes += answer->len;

	return true;
}

/*
 * This is called to parse the HTTP headers
 * It searches for content-ranges and select a SINGLE or
 * MULTIPARTS answer.
 */
static bool parse_headers(struct hnd_priv *priv)
{
	int nconv;
	char *header = NULL, *value = NULL, *boundary_string = NULL;
	char **pair;
	int cnt;

	range_answer_t *answer = priv->answer;
	bool ret = true;
	answer->data[answer->len] = '\0';

	/* Check for multipart */
	nconv = sscanf(answer->data, "%ms %ms %ms", &header, &value, &boundary_string);

	if (nconv == 3) {
		if (!strncasecmp(header, "content-type", strlen("content-type")) &&
			!strncasecmp(boundary_string, "boundary", strlen("boundary"))) {
			pair = string_split(boundary_string, '=');
			cnt = count_string_array((const char **)pair);
			if (cnt == 2) {
				memset(priv->boundary, '-', 2);
				strlcpy(&priv->boundary[2], pair[1], sizeof(priv->boundary) - 2);
				priv->range_type = MULTIPART_RANGE;
			}
			free_string_array(pair);
		}

		if (!strncasecmp(header, "content-range", strlen("content-range")) &&
		    !strncasecmp(value, "bytes", strlen("bytes"))) {
			/* Content-Range: bytes <start>-<end>/<size> */
			pair = string_split(boundary_string, '-');
			if (!pair || count_string_array((const char **)pair) != 2) {
				ERROR("Malformed Content-Range: %s", boundary_string);
				ret = false;
			} else {
				char *endp_start, *endp_end;
				size_t start, end;

				errno = 0;
				start = strtoul(pair[0], &endp_start, 10);
				end = strtoul(pair[1], &endp_end, 10);
				if (errno || endp_start == pair[0] || *endp_start != '\0' ||
				    endp_end == pair[1] || end < start) {
					ERROR("Malformed Content-Range: %s", boundary_string);
					ret = false;
				} else {
					priv->range_type = SINGLE_RANGE;
					priv->rangestart = start;
					priv->rangelen = end - start;
				}
			}
			free_string_array(pair);
		}
		free(header);
		free(value);
		free(boundary_string);
	} else if (nconv == 1) {
		free(header);
	} else if (nconv == 2) {
		free(header);
		free(value);
	}

	return ret;
}

static bool search_boundary_in_body(struct hnd_priv *priv)
{
	char *s;
	range_answer_t *answer = priv->answer;
	size_t i;

	if (priv->range_type == NONE_RANGE) {
		ERROR("Malformed body, no boundary found");
		return false;
	}

	if (priv->range_type == SINGLE_RANGE) {
		/* Body contains just one range, it is data, do nothing */
		return true;
	}
	size_t blen = strlen(priv->boundary);

	if (blen > answer->len)
		return false;

	s = answer->data;
	for (i = 0; i + blen <= answer->len; i++, s++) {
		if (!strncasecmp(s, priv->boundary, blen)) {
			DEBUG("Boundary found in body");
			/* Reset buffer to start from here, areas overlap */
			if (i != 0)
				memmove(answer->data, s, answer->len - i);
			answer->len -=i;
			return true;
		}
	}

	return false;
}

static bool fill_buffers_list(struct hnd_priv *priv)
{
	range_answer_t *answer = priv->answer;
	/*
	 * If there is a single range, all chunks
	 * are consecutive. Same processing can be done
	 * as with multipart and data is received.
	 */
	if (priv->range_type == SINGLE_RANGE) {
		return network_process_data(priv->parser, answer->data, answer->len) == 0;
	}

	multipart_parser_execute(priv->parser, answer->data, answer->len);

	return !priv->error_in_parser;
}

/*
 * The downloader reported a failed transfer (the link dropped). Everything
 * up to priv->chunk has been written, so drop the partial chunk and let the
 * caller go on from priv->chunk: it copies any chunks from the source and
 * requests the ranges still missing. A failure that is not the transfer's
 * (bad hash, IPC) is not retried.
 */
static bool retry_network_chunks(zckChunk **dstChunk, struct hnd_priv *priv)
{
	/*
	 * The error is logged only when the handler gives up, so that a drop
	 * that is recovered does not show up as a failed transfer.
	 */
	if (!priv->dwl_failed)
		return false;
	if (priv->error_in_parser) {
		ERROR("Transfer was unsuccessful, aborting...");
		return false;
	}

	free(priv->current.buf);
	priv->current.buf = NULL;
	priv->current.nbytes = 0;
	priv->dwl_failed = false;
	priv->dwlstate = NOTRUNNING;

	/*
	 * A client error or a server ignoring the range does not change
	 * with a new request. 408 and 429 are temporary.
	 */
	if ((priv->dwl_http_code >= 400 && priv->dwl_http_code < 500 &&
	     priv->dwl_http_code != 408 && priv->dwl_http_code != 429) ||
	    (priv->dwl_http_code >= 200 && priv->dwl_http_code < 300 &&
	     priv->dwl_http_code != 206)) {
		ERROR("Server answered with HTTP status %ld, aborting...",
		      priv->dwl_http_code);
		return false;
	}

	/* The drop came after the last chunk was written: nothing is missing */
	if (!priv->chunk) {
		*dstChunk = NULL;
		return true;
	}

	if (priv->chunk != priv->retry_chunk) {
		priv->retry_chunk = priv->chunk;
		priv->dwl_retries = 0;
	}
	if (++priv->dwl_retries > priv->max_retries) {
		ERROR("Transfer was unsuccessful, aborting...");
		return false;
	}

	WARN("Chunk download interrupted, requesting the missing chunks again from chunk %ld in %u s (retry %u of %u)",
	     (long)zck_get_chunk_number(priv->chunk),
	     priv->retry_delay, priv->dwl_retries, priv->max_retries);

	sleep(priv->retry_delay);

	*dstChunk = priv->chunk;
	return true;
}

/*
 * copy_network_chunk() retrieves chunks from network and triggers
 * a network transfer if no one is running.
 * It collects data in a buffer until the chunk is fully
 * downloaded, and then copies to the pipe to the installer thread
 * starting the chained handler.
 */
static bool copy_network_chunks(zckChunk **dstChunk, struct hnd_priv *priv)
{
	range_answer_t *answer;

	priv->chunk = *dstChunk;
	priv->error_in_parser = false;
	while (1) {
		switch (priv->dwlstate) {
		case NOTRUNNING:
			if (!trigger_download(priv))
				return false;
			priv->dwlstate = WAITING_FOR_HEADERS;
			break;
		case WAITING_FOR_HEADERS:
			if (!read_and_validate_package(priv))
				return retry_network_chunks(dstChunk, priv);
			answer = priv->answer;
			if (answer->type == RANGE_HEADERS) {
				if (!parse_headers(priv)) {
					return false;
				}
			}
			if (answer->type == RANGE_DATA) {
				priv->dwlstate = WAITING_FOR_BOUNDARY;
			}
			break;
		case WAITING_FOR_BOUNDARY:
			/*
			 * Not needed to read data because package
			 * was already written as last step in WAITING_FOR_HEADERS
			 */
			if (!search_boundary_in_body(priv))
				return false;
			priv->parser = multipart_parser_init(priv->boundary,
							     &multipart_callbacks);
			multipart_parser_set_data(priv->parser, priv);
			priv->dwlstate = WAITING_FOR_FIRST_DATA;
			break;
		case WAITING_FOR_FIRST_DATA:
			if (priv->range_type == SINGLE_RANGE &&
				multipart_data_complete(priv->parser) != 0)
				return false;

			if (!fill_buffers_list(priv))
				return false;
			priv->dwlstate = WAITING_FOR_DATA;
			break;
		case WAITING_FOR_DATA:
			if (!read_and_validate_package(priv))
				return retry_network_chunks(dstChunk, priv);
			answer = priv->answer;
			if (answer->type == RANGE_COMPLETED) {
				priv->dwlstate = END_TRANSFER;
			} else if (!fill_buffers_list(priv))
				return false;
			break;
		case END_TRANSFER:
			if (priv->range_type == SINGLE_RANGE)
				multipart_data_end(priv->parser);
			dwl_cleanup(priv);
			priv->dwlstate = NOTRUNNING;
			*dstChunk = priv->chunk;
			return !priv->error_in_parser;
		}
	}

	return !priv->error_in_parser;
}

/*
 * This writes a chunk from an existing copy on the source path
 * The chunk to be copied is retrieved via zck_get_src_chunk()
 */
static bool copy_existing_chunks(zckChunk **dstChunk, struct hnd_priv *priv)
{
	uint64_t offset = 0;
	uint32_t checksum;
	int ret;
	unsigned char hash[SHA256_HASH_LENGTH];

	while (*dstChunk && zck_get_chunk_valid(*dstChunk)) {
		zckChunk *chunk	= zck_get_src_chunk(*dstChunk);
		size_t len = zck_get_chunk_size(chunk);
		size_t start = zck_get_chunk_start(chunk);
		char *sha = zck_get_chunk_digest_uncompressed(chunk);
		if (!len) {
			*dstChunk = zck_get_next_chunk(*dstChunk);
			continue;
		}
		if (!sha) {
			ERROR("Cannot get hash for chunk %zd", zck_get_chunk_number(chunk));
			return false;
		}
		if (lseek(priv->fdsrc, start, SEEK_SET) < 0) {
			ERROR("Seeking source file at %zu", start);
			free(sha);
			return false;
		}

		ascii_to_hash(hash, sha);

		if (priv->debugchunks)
			TRACE("Copying chunk %zd from SRC %zd, start %zu size %zu",
				zck_get_chunk_number(*dstChunk),
				zck_get_chunk_number(chunk),
				start,
				len);
		struct swupdate_copy copy = {
			.fdin = priv->fdsrc,
			.out = &priv->fdout,
			.nbytes = len,
			.offs = &offset,
			.checksum = &checksum,
			.hash = hash,
		};
		ret = copyfile(&copy);

		free(sha);
		if (ret)
			return false;

		*dstChunk = zck_get_next_chunk(*dstChunk);
	}
	return true;
}

/*
 * Chunks are written in order, so an interrupted update leaves a prefix
 * of the new image on the destination. Return the size of the prefix up
 * to the first chunk that does not match; the chained handler skips it,
 * the rest is taken from source and network.
 */
static size_t find_resumed_chunks(zckChunk **dstChunk, int fd,
				  struct hnd_priv *priv, const char *device)
{
	unsigned char hash[SHA256_HASH_LENGTH];
	unsigned char md[SHA256_HASH_LENGTH];
	unsigned int md_len;
	size_t resumed = 0;
	bool match = true;
	ssize_t maxlen = 0;
	unsigned char *buf;

	if (fd < 0)
		return 0;

	for (zckChunk *c = *dstChunk; c; c = zck_get_next_chunk(c))
		maxlen = max(maxlen, zck_get_chunk_size(c));
	if (!maxlen)
		return 0;
	buf = malloc(maxlen);
	if (!buf) {
		WARN("OOM allocating chunk buffer %zd, no chunks are resumed", maxlen);
		return 0;
	}

	while (*dstChunk && match) {
		ssize_t len = zck_get_chunk_size(*dstChunk);
		char *sha;
		void *dgst;

		if (!len) {
			*dstChunk = zck_get_next_chunk(*dstChunk);
			continue;
		}
		if (len < 0) {
			WARN("Invalid size for chunk %zd, stop resuming",
			     zck_get_chunk_number(*dstChunk));
			break;
		}
		sha = zck_get_chunk_digest_uncompressed(*dstChunk);
		dgst = swupdate_HASH_init(SHA_DEFAULT);
		if (!sha || !dgst || ascii_to_hash(hash, sha)) {
			TRACE("No digest for chunk %zd, stop resuming",
			      zck_get_chunk_number(*dstChunk));
			match = false;
		} else if (fill_buffer(fd, buf, len) != (int)len) {
			TRACE("Cannot read chunk %zd from %s, stop resuming",
			      zck_get_chunk_number(*dstChunk), device);
			match = false;
		} else if (swupdate_HASH_update(dgst, buf, len) ||
			   swupdate_HASH_final(dgst, md, &md_len) ||
			   md_len != SHA256_HASH_LENGTH) {
			TRACE("Cannot hash chunk %zd, stop resuming",
			      zck_get_chunk_number(*dstChunk));
			match = false;
		} else if (swupdate_HASH_compare(hash, md)) {
			TRACE("Chunk %zd does not match, stop resuming",
			      zck_get_chunk_number(*dstChunk));
			match = false;
		}
		if (dgst)
			swupdate_HASH_cleanup(dgst);
		free(sha);
		if (match) {
			if (priv->debugchunks)
				TRACE("Resuming chunk %zd, size %zd",
				      zck_get_chunk_number(*dstChunk), len);
			resumed += len;
			*dstChunk = zck_get_next_chunk(*dstChunk);
		}
	}
	free(buf);

	INFO("Resumed %zu bytes from %s", resumed, device);
	return resumed;
}

#define PIPE_READ  0
#define PIPE_WRITE 1
/*
 * Handler entry point
 */
static int install_delta(struct img_type *img,
	void __attribute__ ((__unused__)) *data)
{
	struct hnd_priv *priv;
	int ret = -1;
	int dst_fd = -1, in_fd = -1, mem_fd = -1, resume_fd = -1;
	zckChunk *iter;
	zckCtx *zckSrc = NULL, *zckDst = NULL;
	char *FIFO = NULL;
	pthread_t chain_handler_thread_id;
	int pipes[2];

	/*
	 * No streaming allowed
	 */
	if (img->install_directly) {
		ERROR("Do not set installed-directly with delta, the header cannot be streamed");
		return -EINVAL;
	}

	/*
	 * Initialize handler data
	 */
	priv = (struct hnd_priv *)calloc(1, sizeof(*priv));
	if (!priv) {
		ERROR("OOM when allocating handler data !");
		return -ENOMEM;
	}
	priv->answer = (range_answer_t *)malloc(sizeof(*priv->answer));
	if (!priv->answer) {
		ERROR("OOM when allocating buffer !");
		free(priv);
		return -ENOMEM;
	}

	/*
	 * Read setup from sw-description
	 */
	if (delta_retrieve_attributes(img, priv)) {
		ret = -EINVAL;
		goto cleanup;
	}


	priv->pipetodwl = pctl_getfd_from_type(SOURCE_CHUNKS_DOWNLOADER);

	if (priv->pipetodwl < 0) {
		ERROR("Chunks dowbnloader is not running, delta update not available !");
		ret = -EINVAL;
		goto cleanup;
	}

	if (pipe(pipes) < 0) {
		ERROR("Could not create pipes for chained handler, existing...");
		ret = -EFAULT;
		goto cleanup;
	}
	/*
	 * Open files
	 */
	dst_fd = open("/dev/null", O_TRUNC | O_WRONLY | O_CREAT, 0666);
	if (dst_fd < 0) {
		ERROR("/dev/null not present or cannot be opened, aborting...");
		goto cleanup;
	}

	if (priv->detectsrcsize) {
#if defined(CONFIG_DISKFORMAT)
		char *filesystem = diskformat_fs_detect(priv->srcdev);
		if (filesystem) {
			char* DATADST_DIR;

			DATADST_DIR = swupdate_temporary_mount(MNT_DATA, priv->srcdev, filesystem);
			if (DATADST_DIR) {
					struct statvfs vfs;
					if (!statvfs(DATADST_DIR, &vfs)) {
						TRACE("Detected filesystem %s, block size : %lu, %llu blocks =  %llu size",
						       filesystem, vfs.f_frsize,
						       (unsigned long long)vfs.f_blocks,
						       (unsigned long long)vfs.f_frsize * vfs.f_blocks);
						priv->srcsize = (unsigned long long)vfs.f_frsize *
								vfs.f_blocks;
					}
					swupdate_temporary_umount(DATADST_DIR);
			}
			free(filesystem);
		}
#else
		WARN("SWUPdate not compiled with DISKFORMAT, skipping size detection..");
#endif
	}

	in_fd = open(priv->srcdev, O_RDONLY);
	if(in_fd < 0) {
		ERROR("Unable to open Source : %s for reading", priv->srcdev);
		goto cleanup;
	}

	if (priv->resume) {
		resume_fd = open(img->device, O_RDONLY);
		if (resume_fd >= 0 && lseek(resume_fd, img->seek, SEEK_SET) < 0) {
			int err = errno;

			close(resume_fd);
			resume_fd = -1;
			errno = err;
		}
		if (resume_fd < 0)
			WARN("Unable to read %s, no chunks are resumed: %s",
			     img->device, strerror(errno));
	}

	/*
	 * Set ZCK log level
	 */
	zck_set_log_level(priv->zckloglevel >= 0 ?
				priv->zckloglevel : map_swupdate_to_zck_loglevel(loglevel));
	zck_set_log_callback(zck_log_toswupdate);

	/*
	 * Initialize zck context for source and destination
	 * source : device / file of current software
	 * dst : final software to be installed
	 */
	zckSrc = zck_create();
	if (!zckSrc) {
		ERROR("Cannot create ZCK Source %s",  zck_get_error(NULL));
		zck_clear_error(NULL);
		goto cleanup;
	}
	zckDst = zck_create();
	if (!zckDst) {
		ERROR("Cannot create ZCK Destination %s",  zck_get_error(NULL));
		zck_clear_error(NULL);
		goto cleanup;
	}

	/*
	 * Prepare zckSrc for writing: the ZCK header must be computed from
	 * the running source
	 */
	if(!zck_init_write(zckSrc, dst_fd)) {
		ERROR("Cannot initialize ZCK for writing (%s), aborting..",
			zck_get_error(zckSrc));
		goto cleanup;
	}

	mem_fd = memfd_create("zchunk header", 0);
	if (mem_fd == -1) {
		ERROR("Cannot create memory file: %s", strerror(errno));
		goto cleanup;
	}

	/* "offset" is for the chained handler, the header starts at 0 */
	unsigned long long seek = img->seek;
	img->seek = 0;
	ret = copyimage(&mem_fd, img, NULL /* default write callback */);
	img->seek = seek;

	if (ret != 0) {
		ERROR("Error %d copying zchunk header, aborting.", ret);
		goto cleanup;
	}
	ret = -1;

	if (lseek(mem_fd, 0, SEEK_SET) < 0) {
		ERROR("Seeking start of memory file");
		goto cleanup;
	}

	if (!zck_init_read(zckDst, mem_fd)) {
		ERROR("Unable to read ZCK header from %s : %s",
			img->fname,
			zck_get_error(zckDst));
		goto cleanup;
	}

	TRACE("ZCK Header read successfully from SWU, creating header from %s",
		priv->srcdev);
	/*
	 * Now read completely source and generate the index file
	 * with hashes for the uncompressed data
	 */
	if (!zck_set_ioption(zckSrc, ZCK_UNCOMP_HEADER, 1)) {
		ERROR("%s\n", zck_get_error(zckSrc));
		goto cleanup;
	}
	if (!zck_set_ioption(zckSrc, ZCK_COMP_TYPE, ZCK_COMP_NONE)) {
		ERROR("Error setting ZCK_COMP_NONE %s\n", zck_get_error(zckSrc));
		goto cleanup;
	}
	if (!zck_set_ioption(zckSrc, ZCK_HASH_CHUNK_TYPE, ZCK_HASH_SHA256)) {
		ERROR("Error setting HASH Type %s\n", zck_get_error(zckSrc));
		goto cleanup;
	}
	if (!zck_set_ioption(zckSrc, ZCK_NO_WRITE, 1)) {
		WARN("ZCK does not support NO Write, use huge amount of RAM %s\n", zck_get_error(zckSrc));
	}

	if (!create_zckindex(zckSrc, in_fd, priv->srcsize)) {
		WARN("ZCK Header form %s cannot be created, fallback to full download",
			priv->srcdev);
	} else {
		zck_generate_hashdb(zckSrc);
		zck_find_matching_chunks(zckSrc, zckDst);
	}

	iter = zck_get_first_chunk(zckDst);
	size_t resumed = find_resumed_chunks(&iter, resume_fd, priv, img->device);
	size_t uncompressed_size = get_total_size(zckDst, iter, priv);
	INFO("Size of artifact to be installed : %zu", uncompressed_size);

	/*
	 * Everything checked: now starts to combine
	 * source data and ranges from server
	 */


	/* Overwrite some parameters for chained handler */
	struct chain_handler_data *priv_hnd;
	priv_hnd = &priv->chain_handler_data;
	memcpy(&priv_hnd->img, img, sizeof(*img));
	priv_hnd->img.compressed = COMPRESSED_FALSE;
	priv_hnd->img.size = uncompressed_size;
	memset(priv_hnd->img.sha256, 0, SHA256_HASH_LENGTH);
	strlcpy(priv_hnd->img.type, priv->chainhandler, sizeof(priv_hnd->img.type));
	priv_hnd->img.fdin = pipes[PIPE_READ];
	/* zchunk files are not encrypted, CBC is not suitable for range download */
	priv_hnd->img.is_encrypted = false;

	priv_hnd->img.seek += resumed;
	priv_hnd->img.size -= resumed;

	signal(SIGPIPE, SIG_IGN);

	chain_handler_thread_id = start_thread(chain_handler_thread, priv_hnd);
	wait_threads_ready();

	priv->fdout = pipes[PIPE_WRITE];

	ret = 0;

	bool success = true;
	priv->tgt = zckDst;
	priv->fdsrc = in_fd;
	while (iter) {
		if (zck_get_chunk_valid(iter)) {
			success = copy_existing_chunks(&iter, priv);
		} else {
			success = copy_network_chunks(&iter, priv);
		}
		if (!success) {
			ERROR("Delta Update fails : aborting");
			break;
		}
	}

	/*
	 * Close the pipe in any case: the chained handler gets EOF and
	 * terminates, it must be joined before priv is freed.
	 */
	close(priv->fdout);

	void *status;
	if (pthread_join(chain_handler_thread_id, &status)) {
		ERROR("Cannot join chained handler thread");
		ret = -1;
		goto cleanup;
	}
	if (!success) {
		ret = -1;
		goto cleanup;
	}

	INFO("Total downloaded data : %zu bytes", priv->totaldwlbytes);

	ret = (unsigned long)status;
	TRACE("Chained handler returned %d", ret);

cleanup:
	if (zckSrc) zck_free(&zckSrc);
	if (zckDst) zck_free(&zckDst);
	if (dst_fd >= 0) close(dst_fd);
	if (in_fd >= 0) close(in_fd);
	if (resume_fd >= 0) close(resume_fd);
	if (mem_fd >= 0) close(mem_fd);
	if (FIFO) {
		unlink(FIFO);
		free(FIFO);
	}
	if (priv->answer) free(priv->answer);
	free(priv);
	return ret;
}

__attribute__((constructor))
void delta_handler(void)
{
	register_handler(handlername, install_delta,
				IMAGE_HANDLER | FILE_HANDLER, NULL);
}
