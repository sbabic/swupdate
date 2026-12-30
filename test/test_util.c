// SPDX-FileCopyrightText: 2022 Kyle Russell <bkylerussell@gmail.com>
// SPDX-FileCopyrightText: 2026 Michael Glembotzki <Michael.Glembotzki@iris-sensing.com>
//
// SPDX-License-Identifier: GPL-2.0-or-later

#include <errno.h>
#include <ftw.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#if defined(__FreeBSD__)
#include <sys/mount.h>
#else
#include <sys/statvfs.h>
#endif
#include <unistd.h>
#include <setjmp.h>
#include <cmocka.h>
#include "swupdate_image.h"
#include "swupdate_status.h"
#include "util.h"

#if defined(__FreeBSD__)
typedef struct statfs space_stat;
#else
typedef struct statvfs space_stat;
#endif

static char tmpdir[] = "/tmp/swupdate-test-util-XXXXXX";

/* Inject short reads and errors only at the POSIX read boundary. */
enum read_behavior { READ_NORMAL, READ_SHORT, READ_EOF, READ_ERROR, READ_EINTR_ONCE };
static enum read_behavior read_behavior;
static unsigned int read_injections, stat_injections;
static bool clobber_close_errno;
static bool stat_size_enabled;
static off_t supplied_file_size;
static int supplied_stat_error;
static const char *denied_directory;
enum allocation_type { ALLOC_NONE, ALLOC_MALLOC, ALLOC_CALLOC, ALLOC_STRDUP };
static enum allocation_type failed_allocation;
static unsigned int allocation_calls, fail_allocation_at;
static bool track_allocations;
static void *allocations[64];
static unsigned int allocation_live;
static bool parallel_split;
#define SPLIT_TIMEOUT_SECONDS 5
struct split_barrier {
	pthread_mutex_t lock;
	pthread_cond_t ready;
	unsigned int arrived;
	bool failed;
};
static struct split_barrier split_tokens_ready = {
	.lock = PTHREAD_MUTEX_INITIALIZER, .ready = PTHREAD_COND_INITIALIZER,
};
static struct split_barrier split_sources_done = {
	.lock = PTHREAD_MUTEX_INITIALIZER, .ready = PTHREAD_COND_INITIALIZER,
};

/* A missed wrapper must fail the test instead of leaving a thread blocked. */
static void split_barrier_wait(struct split_barrier *barrier)
{
	struct timespec deadline;

	clock_gettime(CLOCK_REALTIME, &deadline);
	deadline.tv_sec += SPLIT_TIMEOUT_SECONDS;
	pthread_mutex_lock(&barrier->lock);
	barrier->arrived++;
	pthread_cond_broadcast(&barrier->ready);
	while (barrier->arrived < 2 && !barrier->failed) {
		if (pthread_cond_timedwait(&barrier->ready, &barrier->lock, &deadline)) {
			barrier->failed = true;
			pthread_cond_broadcast(&barrier->ready);
		}
	}
	pthread_mutex_unlock(&barrier->lock);
}

static void *split_sources[2];
static int space_fd = -1;
static unsigned long space_blocks = 2;
static unsigned long available_blocks = 2;
static unsigned long space_block_size = 4096;
static uid_t supplied_euid = (uid_t)-1;
static unsigned int space_queries;

ssize_t __real_read(int fd, void *buf, size_t count);
ssize_t __wrap_read(int fd, void *buf, size_t count);

ssize_t __wrap_read(int fd, void *buf, size_t count)
{
	if (read_behavior != READ_NORMAL)
		read_injections++;
	if (read_behavior == READ_EINTR_ONCE) {
		read_behavior = READ_NORMAL;
		errno = EINTR;
		return -1;
	}
	if (read_behavior == READ_ERROR) {
		errno = EIO;
		return -1;
	}
	if (read_behavior == READ_EOF)
		return 0;
	if (read_behavior == READ_SHORT && count > 3)
		count = 3;
	return __real_read(fd, buf, count);
}

#if defined(__GLIBC__)
ssize_t __real___read_chk(int fd, void *buf, size_t count, size_t buflen);
ssize_t __wrap___read_chk(int fd, void *buf, size_t count, size_t buflen);

ssize_t __wrap___read_chk(int fd, void *buf, size_t count, size_t buflen)
{
	/* Preserve Fortify's bounds failure before applying any fault injection. */
	if (count > buflen)
		return __real___read_chk(fd, buf, count, buflen);
	return __wrap_read(fd, buf, count);
}
#endif

int __real_close(int fd);
int __wrap_close(int fd);
int __real_fstat(int fd, struct stat *st);
int __wrap_fstat(int fd, struct stat *st);
int __real_mkdir(const char *directory, mode_t mode);
int __wrap_mkdir(const char *directory, mode_t mode);
uid_t __real_geteuid(void);
uid_t __wrap_geteuid(void);
void *__real_malloc(size_t size);
void *__wrap_malloc(size_t size);
void *__real_calloc(size_t count, size_t size);
void *__wrap_calloc(size_t count, size_t size);
char *__real_strdup(const char *text);
char *__wrap_strdup(const char *text);
void __real_free(void *ptr);
void __wrap_free(void *ptr);

int __wrap_close(int fd)
{
	int ret = __real_close(fd);

	if (clobber_close_errno)
		errno = EBADF;
	return ret;
}

int __wrap_fstat(int fd, struct stat *st)
{
	int ret;

	if (supplied_stat_error || stat_size_enabled)
		stat_injections++;
	if (supplied_stat_error) {
		errno = supplied_stat_error;
		return -1;
	}
	ret = __real_fstat(fd, st);
	if (!ret && stat_size_enabled)
		st->st_size = supplied_file_size;
	return ret;
}

#if defined(__GLIBC__) && defined(__USE_LARGEFILE64)
int __real_fstat64(int fd, struct stat64 *st);
int __wrap_fstat64(int fd, struct stat64 *st);

int __wrap_fstat64(int fd, struct stat64 *st)
{
	int ret;

	if (supplied_stat_error || stat_size_enabled)
		stat_injections++;
	if (supplied_stat_error) {
		errno = supplied_stat_error;
		return -1;
	}
	ret = __real_fstat64(fd, st);
	if (!ret && stat_size_enabled)
		st->st_size = supplied_file_size;
	return ret;
}
#endif

int __wrap_mkdir(const char *directory, mode_t mode)
{
	if (denied_directory && !strcmp(directory, denied_directory)) {
		errno = EACCES;
		return -1;
	}
	return __real_mkdir(directory, mode);
}

uid_t __wrap_geteuid(void)
{
	return supplied_euid == (uid_t)-1 ? __real_geteuid() : supplied_euid;
}

static bool allocation_fails(enum allocation_type type)
{
	if (failed_allocation == type && ++allocation_calls == fail_allocation_at) {
		errno = ENOMEM;
		return true;
	}
	return false;
}

static void *remember_allocation(void *ptr)
{
	if (ptr && track_allocations) {
		for (size_t i = 0; i < ARRAY_SIZE(allocations); i++) {
			if (!allocations[i]) {
				allocations[i] = ptr;
				allocation_live++;
				break;
			}
		}
	}
	return ptr;
}

void *__wrap_malloc(size_t size)
{
	return allocation_fails(ALLOC_MALLOC) ? NULL : remember_allocation(__real_malloc(size));
}

void *__wrap_calloc(size_t count, size_t size)
{
	return allocation_fails(ALLOC_CALLOC) ? NULL : remember_allocation(__real_calloc(count, size));
}

char *__wrap_strdup(const char *text)
{
	char *copy;

	if (allocation_fails(ALLOC_STRDUP))
		return NULL;
	copy = remember_allocation(__real_strdup(text));
	if (copy && parallel_split) {
		if (!strcmp(text, "left0:left1:left2"))
			split_sources[0] = copy;
		else if (!strcmp(text, "right0:right1:right2"))
			split_sources[1] = copy;
		/* Interleave the real token copies while keeping both source buffers alive. */
		if (!strcmp(text, "left0") || !strcmp(text, "right0"))
			split_barrier_wait(&split_tokens_ready);
	}
	return copy;
}

void __wrap_free(void *ptr)
{
	if (parallel_split && ptr && (ptr == split_sources[0] || ptr == split_sources[1]))
		split_barrier_wait(&split_sources_done);
	if (ptr && allocation_live) {
		for (size_t i = 0; i < ARRAY_SIZE(allocations); i++) {
			if (allocations[i] == ptr) {
				allocations[i] = NULL;
				allocation_live--;
				break;
			}
		}
	}
	__real_free(ptr);
}

static bool supplied_space(int fd, space_stat *st)
{
	if (space_fd < 0 || fd != space_fd)
		return false;
	space_queries++;
	memset(st, 0, sizeof(*st));
	st->f_bsize = space_block_size;
#if !defined(__FreeBSD__)
	st->f_frsize = 4096;
#endif
	st->f_bfree = space_blocks;
	st->f_bavail = available_blocks < space_blocks ? available_blocks : space_blocks;
	return true;
}

#if defined(__FreeBSD__)
int __real_fstatfs(int fd, struct statfs *st);
int __wrap_fstatfs(int fd, struct statfs *st);

int __wrap_fstatfs(int fd, struct statfs *st)
{
	return supplied_space(fd, st) ? 0 : __real_fstatfs(fd, st);
}
#else
int __real_fstatvfs(int fd, struct statvfs *st);
int __wrap_fstatvfs(int fd, struct statvfs *st);

int __wrap_fstatvfs(int fd, struct statvfs *st)
{
	return supplied_space(fd, st) ? 0 : __real_fstatvfs(fd, st);
}

#if defined(__GLIBC__) && defined(__USE_LARGEFILE64)
int __real_fstatvfs64(int fd, struct statvfs64 *st);
int __wrap_fstatvfs64(int fd, struct statvfs64 *st);

int __wrap_fstatvfs64(int fd, struct statvfs64 *st)
{
	space_stat supplied;

	if (!supplied_space(fd, &supplied))
		return __real_fstatvfs64(fd, st);
	memset(st, 0, sizeof(*st));
	st->f_bsize = supplied.f_bsize;
	st->f_frsize = supplied.f_frsize;
	st->f_bfree = supplied.f_bfree;
	st->f_bavail = supplied.f_bavail;
	return 0;
}
#endif
#endif

static const char *path(const char *name)
{
	static char paths[4][512];
	static unsigned int index;

	index = (index + 1) % ARRAY_SIZE(paths);
	snprintf(paths[index], sizeof(paths[index]), "%s/%s", tmpdir, name);
	return paths[index];
}

static int create_file(const char *name, const void *data, size_t size)
{
	int fd = open(path(name), O_CREAT | O_TRUNC | O_RDWR, 0600);

	assert_true(fd >= 0);
	assert_int_equal(write(fd, data, size), size);
	assert_int_equal(lseek(fd, 0, SEEK_SET), 0);
	return fd;
}

static int util_setup(void **state)
{
	(void)state;
	if (!mkdtemp(tmpdir))
		return -1;
	if (setenv("TMPDIR", tmpdir, 1))
		return -1;
	return 0;
}

static int remove_fixture(const char *name, const struct stat *st,
			  int type, struct FTW *walk)
{
	(void)st;
	(void)type;
	(void)walk;
	return remove(name);
}

static int util_teardown(void **state)
{
	(void)state;
	/* Cmocka still runs group teardown after an assertion aborts a test. */
	return nftw(tmpdir, remove_fixture, 16, FTW_DEPTH | FTW_PHYS);
}

static void test_util_snescape_json(void **state)
{
	(void)state;
	char escaped[128];
	char short_buffer[7];
	const char *input = "\"\\\n\r\t\b\f\001\037";
	const char *expected = "\\\"\\\\\\u000a\\u000d\\u0009\\u0008\\u000c\\u0001\\u001f";

	assert_int_equal(snescape(escaped, sizeof(escaped), input), strlen(expected));
	assert_string_equal(escaped, expected);
	assert_int_equal(snescape(short_buffer, sizeof(short_buffer), "a\nb"), 8);
	assert_string_equal(short_buffer, "a");
	assert_int_equal(snescape(short_buffer, 3, "a\xc3\xa4"), 3);
	assert_string_equal(short_buffer, "a");
	assert_int_equal(snescape(short_buffer, 4, "a\xc3\xa4"), 3);
	assert_string_equal(short_buffer, "a\xc3\xa4");
	assert_int_equal(snescape(short_buffer, 4, "a\xe2\x82\xac"), 4);
	assert_string_equal(short_buffer, "a");
	assert_int_equal(snescape(short_buffer, 5, "a\xe2\x82\xac"), 4);
	assert_string_equal(short_buffer, "a\xe2\x82\xac");
	assert_int_equal(snescape(short_buffer, 5, "a\xf0\x9f\x98\x80"), 5);
	assert_string_equal(short_buffer, "a");
	assert_int_equal(snescape(short_buffer, 6, "a\xf0\x9f\x98\x80"), 5);
	assert_string_equal(short_buffer, "a\xf0\x9f\x98\x80");
	assert_int_equal(snescape(short_buffer, 6, "\"\xe2\x82\xac"), 5);
	assert_string_equal(short_buffer, "\\\"\xe2\x82\xac");
	assert_int_equal(snescape(short_buffer, 5, "\"\xe2\x82\xac"), 5);
	assert_string_equal(short_buffer, "\\\"");
}

static void test_util_snescape_utf8(void **state)
{
	(void)state;
	const struct {
		const char *input;
		size_t size;
		const char *expected;
		size_t length;
	} cases[] = {
		{ "a\xf0", 4, "a\xf0", 2 },
		{ "a\xe0\xa0\x80", 4, "a", 4 },
		{ "a\xe0\xa0\x80", 5, "a\xe0\xa0\x80", 4 },
		{ "a\xed\x9f\xbf", 4, "a", 4 },
		{ "a\xed\x9f\xbf", 5, "a\xed\x9f\xbf", 4 },
		{ "a\xf4\x8f\xbf\xbf", 5, "a", 5 },
		{ "a\xf4\x8f\xbf\xbf", 6, "a\xf4\x8f\xbf\xbf", 5 },
		{ "a\xc3", 3, "a\xc3", 2 },
		{ "a\xe2", 3, "a\xe2", 2 },
		{ "a\xe2\x82", 4, "a\xe2\x82", 3 },
		{ "a\xf0\x9f", 4, "a\xf0\x9f", 3 },
		{ "a\xf0\x9f\x98", 4, "a\xf0\x9f", 4 },
		{ "a\xc3\n", 4, "a\xc3", 8 },
		{ "a\xe2\x82\n", 5, "a\xe2\x82", 9 },
		{ "a\xf0\x9f\x98\n", 6, "a\xf0\x9f\x98", 10 },
		{ "a\xe2\"z", 4, "a\xe2", 5 },
		{ "a\xf0z", 4, "a\xf0z", 3 },
		{ "abcd\xf0", 3, "ab", 5 },
		{ "\x80\xbf\xff", 4, "\x80\xbf\xff", 3 },
		{ "a\xc0\x80", 3, "a\xc0", 3 },
		{ "a\xe0\x80\x80", 4, "a\xe0\x80", 4 },
		{ "a\xed\xa0\x80", 4, "a\xed\xa0", 4 },
		{ "a\xf0\x80\x80\x80", 5, "a\xf0\x80\x80", 5 },
		{ "a\xf4\x90\x80\x80", 5, "a\xf4\x90\x80", 5 },
		{ "a\xf5\x80\x80\x80", 5, "a\xf5\x80\x80", 5 },
	};
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		/* Keep the terminator at the allocation boundary for ASan. */
		char *input = strdup(cases[i].input);
		char *escaped = malloc(cases[i].size);

		assert_non_null(input);
		assert_non_null(escaped);
		assert_int_equal(snescape(escaped, cases[i].size, input), cases[i].length);
		assert_string_equal(escaped, cases[i].expected);
		free(escaped);
		free(input);
	}
}

static void test_util_size_delimiter_match(void **state)
{
	(void)state;
	assert_int_equal(size_delimiter_match("1024G, some fancy things"), 1);
	assert_int_equal(size_delimiter_match("2048KiB"), 1);
	assert_int_equal(size_delimiter_match("1073741824"), 0);
}

static void test_util_ustrtoull(void **state)
{
	(void)state;
	char *suffix = NULL;
	uint64_t size = ustrtoull("1024M, some fancy things", &suffix, 10);
	assert_int_equal(errno, 0);
	assert_int_equal(size, 1073741824);
	assert_string_equal(suffix, ", some fancy things");
}

static void test_util_is_filename_valid(void **state)
{
	(void)state;
	assert_true(is_filename_valid("a.swu"));
	assert_true(is_filename_valid( "sub/d.swu"));
	assert_false(is_filename_valid("/c.swu"));
	assert_false(is_filename_valid("../b.swu"));
	assert_false(is_filename_valid("sub/../e.swu"));
	assert_false(is_filename_valid(".."));
	assert_false(is_filename_valid("foo/.."));
	assert_false(is_filename_valid("foo/bar/.."));
	assert_false(is_filename_valid("foo//.."));
	assert_false(is_filename_valid(NULL));
	/* only a ".." component is rejected, not dots in a name */
	assert_true(is_filename_valid("..swu"));
	assert_true(is_filename_valid("a..b/c.."));
	assert_true(is_filename_valid("./x.swu"));
}

static void test_status_known_values(void **state)
{
	(void)state;
	assert_string_equal(get_status_string(IDLE),       "IDLE");
	assert_string_equal(get_status_string(START),      "START");
	assert_string_equal(get_status_string(RUN),        "RUN");
	assert_string_equal(get_status_string(SUCCESS),    "SUCCESS");
	assert_string_equal(get_status_string(FAILURE),    "FAILURE");
	assert_string_equal(get_status_string(DOWNLOAD),   "DOWNLOAD");
	assert_string_equal(get_status_string(DONE),       "DONE");
	assert_string_equal(get_status_string(SUBPROCESS), "SUBPROCESS");
}

static void test_status_out_of_range(void **state)
{
	(void)state;
	/* PROGRESS is intentionally absent from the string table */
	assert_string_equal(get_status_string(PROGRESS), "UNKNOWN");
	assert_string_equal(get_status_string(9999),      "UNKNOWN");
}

static void test_source_known_values(void **state)
{
	(void)state;
	assert_string_equal(get_source_string(SOURCE_UNKNOWN),    "UNKNOWN");
	assert_string_equal(get_source_string(SOURCE_WEBSERVER),  "WEBSERVER");
	assert_string_equal(get_source_string(SOURCE_SURICATTA),  "SURICATTA");
	assert_string_equal(get_source_string(SOURCE_DOWNLOADER), "DOWNLOADER");
	assert_string_equal(get_source_string(SOURCE_LOCAL),      "LOCAL");
}

static void test_source_out_of_range(void **state)
{
	(void)state;
	/* SOURCE_CHUNKS_DOWNLOADER is intentionally absent from the string table */
	assert_string_equal(get_source_string(SOURCE_CHUNKS_DOWNLOADER), "UNKNOWN");
	assert_string_equal(get_source_string(9999),                     "UNKNOWN");
}

static void test_util_substring(void **state)
{
	(void)state;
	char *s;

	s = substring("abcdef", 0, 3);
	assert_string_equal(s, "abc");
	free(s);
	s = substring("abcdef", 2, 3);
	assert_string_equal(s, "cde");
	free(s);
	/* the length is limited to the end of the string */
	s = substring("abcdef", 4, 10);
	assert_string_equal(s, "ef");
	free(s);
	s = substring("abcdef", 6, 1);
	assert_string_equal(s, "");
	free(s);
	assert_null(substring("abcdef", 7, 1));
	assert_null(substring("abcdef", -1, 1));
}

static void test_util_compare_versions(void **state)
{
	(void)state;
	/* numbering schema: up to 4 fields, missing fields are 0 */
	assert_int_equal(compare_versions("1.2.3.4", "1.2.3.4"), 0);
	assert_int_equal(compare_versions("1.2", "1.2.0.0"), 0);
	assert_int_equal(compare_versions("1.2.3", "1.2.10"), -1);
	assert_int_equal(compare_versions("2.0", "1.65535.65535.65535"), 1);
	/* fields after the 4th are not considered, see documentation */
	assert_int_equal(compare_versions("1.2.3.4", "1.2.3.4.5"), 0);
	/* semantic versions */
	assert_int_equal(compare_versions("1.2.3-rc1", "1.2.3"), -1);
	assert_int_equal(compare_versions("1.10.0+build", "1.9.0"), 1);
	/* anything else is compared as string */
	assert_true(compare_versions("abc", "abd") < 0);
}

static void test_level_known(void **state)
{
	(void)state;
	assert_int_equal(level_to_rfc_5424(ERRORLEVEL), 3);
	assert_int_equal(level_to_rfc_5424(WARNLEVEL), 4);
	assert_int_equal(level_to_rfc_5424(INFOLEVEL), 6);
	assert_int_equal(level_to_rfc_5424(TRACELEVEL), 7);
	assert_int_equal(level_to_rfc_5424(DEBUGLEVEL), 7);
}

static void test_level_unknown(void **state)
{
	(void)state;
	assert_int_equal(level_to_rfc_5424(OFF),  7);
	assert_int_equal(level_to_rfc_5424(-1),   7);
	assert_int_equal(level_to_rfc_5424(9999), 7);
}

static void test_util_output_size(void **state)
{
	(void)state;
	struct img_type img = { 0 };
	const enum compression_type compression[] = {
		COMPRESSED_ZLIB, COMPRESSED_XZ, COMPRESSED_ZSTD, COMPRESSED_LZ4,
	};

	assert_int_equal(get_output_size(&img, true), 0);
	img.size = 4294967313LL;
	assert_int_equal(get_output_size(&img, false), 4294967313LL);
	assert_int_equal(get_output_size(&img, true), 4294967313LL);

	img.is_encrypted = true;
	assert_int_equal(get_output_size(&img, false), 4294967313LL);
	assert_int_equal(get_output_size(&img, true), -ENOENT);
	assert_int_equal(dict_set_value(&img.properties, "decrypted-size", "2KiB"), 0);
	assert_int_equal(get_output_size(&img, true), 2048);

	/* With compression and encryption the required output is decompressed data. */
	for (size_t i = 0; i < ARRAY_SIZE(compression); i++) {
		img.compressed = compression[i];
		assert_int_equal(get_output_size(&img, false), 4294967313LL);
		assert_int_equal(get_output_size(&img, true), -ENOENT);
	}
	assert_int_equal(dict_set_value(&img.properties, "decompressed-size", "0x1000"), 0);
	assert_int_equal(get_output_size(&img, true), 4096);
	img.is_encrypted = false;
	assert_int_equal(get_output_size(&img, true), 4096);
	dict_drop_db(&img.properties);
}

static void test_util_output_size_invalid_properties(void **state)
{
	(void)state;
	const char *invalid[] = { "", "0", "-1", "unknown", "12XB", "18446744073709551616" };
	const char *properties[] = { "decrypted-size", "decompressed-size" };

	for (size_t p = 0; p < ARRAY_SIZE(properties); p++) {
		struct img_type img = { .size = 123, .is_encrypted = p == 0,
			.compressed = p == 1 ? COMPRESSED_ZLIB : COMPRESSED_FALSE };

		for (size_t i = 0; i < ARRAY_SIZE(invalid); i++) {
			assert_int_equal(dict_set_value(&img.properties, properties[p], invalid[i]), 0);
			assert_true(get_output_size(&img, true) < 0);
			assert_true(get_output_size(&img, false) < 0);
		}
		dict_drop_db(&img.properties);
	}
}

static void test_util_hex_conversion(void **state)
{
	(void)state;
	unsigned char guarded[] = { 0xa5, 0xa5, 0xa5, 0xa5, 0xa5 };
	const unsigned char expected[] = { 0xa5, 0x00, 0xab, 0xff, 0xa5 };
	const char *invalid_lengths[] = { "", "0", "00", "001", "0011223", "00112233" };

	assert_int_equal(ascii_to_bin(guarded + 1, 3, "00aBfF"), 0);
	assert_memory_equal(guarded, expected, sizeof(expected));
	for (size_t i = 0; i < ARRAY_SIZE(invalid_lengths); i++) {
		assert_int_equal(ascii_to_bin(guarded + 1, 3, invalid_lengths[i]), -EINVAL);
		assert_memory_equal(guarded, expected, sizeof(expected));
	}
	/* An omitted value is accepted and leaves the destination unchanged. */
	assert_int_equal(ascii_to_bin(guarded + 1, 3, NULL), 0);
	assert_memory_equal(guarded, expected, sizeof(expected));
}

static void test_util_hash_conversion(void **state)
{
	(void)state;
	const char *text = "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";
	const unsigned char expected[SHA256_HASH_LENGTH] = {
		0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
		0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
		0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
		0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f,
	};
	unsigned char hash[SHA256_HASH_LENGTH] = { 0 };
	char output[2 * SHA256_HASH_LENGTH + 2];

	assert_false(IsValidHash(NULL));
	assert_false(IsValidHash(hash));
	hash[sizeof(hash) - 1] = 1;
	assert_true(IsValidHash(hash));
	assert_int_equal(ascii_to_hash(hash, text), 0);
	assert_memory_equal(hash, expected, sizeof(hash));
	memset(output, '!', sizeof(output));
	hash_to_ascii(expected, output);
	assert_string_equal(output, text);
	assert_int_equal(output[sizeof(output) - 1], '!');
	assert_int_equal(ascii_to_hash(hash, "00"), -EINVAL);
	assert_memory_equal(hash, expected, sizeof(hash));
}

static void test_util_hex_validation(void **state)
{
	(void)state;
	const char *invalid[] = { NULL, "", "0x12", "ab gh", "ab:cd", "-12", "12\n", "zz" };

	assert_true(is_hex_str("0123456789abcdefABCDEF"));
	/* This validates characters; byte-length validation belongs to ascii_to_bin(). */
	assert_true(is_hex_str("f"));
	for (size_t i = 0; i < ARRAY_SIZE(invalid); i++)
		assert_false(is_hex_str(invalid[i]));
}

static void test_util_compression_names(void **state)
{
	(void)state;
	const struct { const char *name; int type; } cases[] = {
		{ "zlib", COMPRESSED_ZLIB }, { "xz", COMPRESSED_XZ },
		{ "zstd", COMPRESSED_ZSTD }, { "lz4", COMPRESSED_LZ4 },
	};
	int type;

	for (size_t i = 0; i < ARRAY_SIZE(cases); i++) {
		type = -1;
		assert_int_equal(compressed_string_to_type(cases[i].name, &type), 0);
		assert_int_equal(type, cases[i].type);
	}
	type = -1;
	assert_int_equal(compressed_string_to_type("unsupported", &type), -1);
	assert_int_equal(type, -1);
	assert_int_equal(compressed_string_to_type("", &type), -1);
}

static void test_util_size_conversion_boundaries(void **state)
{
	(void)state;
	const struct { const char *text; unsigned long long value; } valid[] = {
		{ "0", 0 }, { "1K", 1024 }, { "2KiB", 2048 },
		{ "3m", 3145728 }, { "4G", 4294967296ULL }, { "0x1000", 4096 },
		{ "18446744073709551615", ULLONG_MAX },
	};
	const struct { const char *text; int error; } invalid[] = {
		{ "unknown", ERANGE }, { "18446744073709551616", ERANGE }, { "12XB", EINVAL },
	};
	char *end;

	for (size_t i = 0; i < ARRAY_SIZE(valid); i++) {
		errno = EIO;
		assert_int_equal(ustrtoull(valid[i].text, &end, 0), valid[i].value);
		assert_int_equal(errno, 0);
		assert_string_equal(end, "");
	}
	for (size_t i = 0; i < ARRAY_SIZE(invalid); i++) {
		assert_int_equal(ustrtoull(invalid[i].text, NULL, 0), 0);
		assert_int_equal(errno, invalid[i].error);
	}
}

static void test_util_size_unit_overflow(void **state)
{
	(void)state;
	const struct { const char *text; unsigned long long value; } limits[] = {
		{ "18014398509481983K", 18446744073709550592ULL },
		{ "17592186044415M", 18446744073708503040ULL },
		{ "17179869183G", 18446744072635809792ULL },
	};
	const char *overflow[] = {
		"18014398509481984K", "18014398509481985KiB",
		"17592186044416M", "17179869184G",
	};
	char *end;

	for (size_t i = 0; i < ARRAY_SIZE(limits); i++) {
		assert_int_equal(ustrtoull(limits[i].text, &end, 0), limits[i].value);
		assert_int_equal(errno, 0);
		assert_string_equal(end, "");
	}
	for (size_t i = 0; i < ARRAY_SIZE(overflow); i++) {
		assert_int_equal(ustrtoull(overflow[i], &end, 0), 0);
		assert_int_equal(errno, ERANGE);
		assert_string_equal(end, "");
	}
}

static void test_util_hardware_revision_match(void **state)
{
	(void)state;
	assert_int_equal(hwid_match("board-1.0", "board-1.0"), 0);
	assert_int_not_equal(hwid_match("board-1.0", "board-1.1"), 0);
	assert_int_equal(hwid_match("#RE:^board-[12]\\.[0-9]+$", "board-2.17"), 0);
	assert_int_not_equal(hwid_match("#RE:^board-[12]\\.[0-9]+$", "board-3.1"), 0);
	assert_int_not_equal(hwid_match("#RE:^board-[12]\\.[0-9]+$", "prefix-board-1.0"), 0);
	assert_int_not_equal(hwid_match("#RE:[", "board-1.0"), 0);
}

static void check_split_allocation_failure(enum allocation_type type, unsigned int fail_at)
{
	char **parts;
	unsigned int leaked;
	int error;
	bool returned_parts;

	failed_allocation = type;
	allocation_calls = 0;
	fail_allocation_at = fail_at;
	track_allocations = true;
	parts = string_split("one:two:three", ':');
	error = errno;
	failed_allocation = ALLOC_NONE;
	returned_parts = parts != NULL;
	free_string_array(parts);
	track_allocations = false;
	leaked = allocation_live;
	/* Keep a failing regression run isolated from the remaining tests. */
	for (size_t i = 0; i < ARRAY_SIZE(allocations); i++) {
		if (allocations[i])
			__wrap_free(allocations[i]);
	}
	assert_false(returned_parts);
	assert_int_equal(error, ENOMEM);
	assert_int_equal(leaked, 0);
}

static void test_util_string_split_allocation_failures(void **state)
{
	(void)state;
	check_split_allocation_failure(ALLOC_MALLOC, 1);
	for (unsigned int i = 1; i <= 4; i++)
		check_split_allocation_failure(ALLOC_STRDUP, i);
}

static void test_util_string_split_empty_and_delimiters(void **state)
{
	(void)state;
	const char *empty[] = { "", ":", ":::" };
	char **parts;

	for (size_t i = 0; i < ARRAY_SIZE(empty); i++) {
		parts = string_split(empty[i], ':');
		assert_non_null(parts);
		assert_int_equal(count_string_array((const char **)parts), 0);
		free_string_array(parts);
	}
	parts = string_split(":one::two:", ':');
	assert_non_null(parts);
	assert_int_equal(count_string_array((const char **)parts), 2);
	assert_string_equal(parts[0], "one");
	assert_string_equal(parts[1], "two");
	free_string_array(parts);
}

struct split_thread {
	const char *input;
	char **parts;
};

static void *split_in_thread(void *argument)
{
	struct split_thread *data = argument;

	data->parts = string_split(data->input, ':');
	return NULL;
}

static void test_util_string_split_concurrent(void **state)
{
	(void)state;
	struct split_thread data[] = {
		{ .input = "left0:left1:left2" }, { .input = "right0:right1:right2" },
	};
	pthread_t threads[2];
	bool correct[2];
	const char *expected[][3] = { { "left0", "left1", "left2" }, { "right0", "right1", "right2" } };

	split_tokens_ready.arrived = split_sources_done.arrived = 0;
	split_tokens_ready.failed = split_sources_done.failed = false;
	split_sources[0] = split_sources[1] = NULL;
	parallel_split = true;
	for (size_t i = 0; i < ARRAY_SIZE(threads); i++)
		assert_int_equal(pthread_create(&threads[i], NULL, split_in_thread, &data[i]), 0);
	for (size_t i = 0; i < ARRAY_SIZE(threads); i++)
		assert_int_equal(pthread_join(threads[i], NULL), 0);
	parallel_split = false;

	for (size_t i = 0; i < ARRAY_SIZE(data); i++) {
		correct[i] = data[i].parts && count_string_array((const char **)data[i].parts) == 3;
		for (size_t j = 0; correct[i] && j < 3; j++)
			correct[i] = !strcmp(data[i].parts[j], expected[i][j]);
		free_string_array(data[i].parts);
	}
	assert_false(split_tokens_ready.failed || split_sources_done.failed);
	assert_int_equal(split_tokens_ready.arrived, 2);
	assert_int_equal(split_sources_done.arrived, 2);
	assert_non_null(split_sources[0]);
	assert_non_null(split_sources[1]);
	assert_true(correct[0]);
	assert_true(correct[1]);
}

static void test_util_read_file_binary_and_empty(void **state)
{
	(void)state;
	const unsigned char payload[] = { 'a', 0, 'b', 0xff, '\n' };
	unsigned char *buffer = NULL;
	size_t len = 99;
	int fd = create_file("binary", payload, sizeof(payload));

	close(fd);
	assert_int_equal(read_file_into_buf(path("binary"), &buffer, &len), 0);
	assert_int_equal(len, sizeof(payload));
	assert_memory_equal(buffer, payload, sizeof(payload));
	assert_int_equal(buffer[len], '\0');
	free(buffer);
	unlink(path("binary"));
	fd = create_file("empty", "", 0);
	close(fd);
	assert_int_equal(read_file_into_buf(path("empty"), &buffer, &len), 0);
	assert_non_null(buffer);
	assert_int_equal(len, 0);
	assert_int_equal(buffer[0], '\0');
	free(buffer);
	unlink(path("empty"));
}

static void test_util_read_file_short_reads_and_errors(void **state)
{
	(void)state;
	const char payload[] = "a file delivered in several short reads";
	unsigned char sentinel = 0xa5, *buffer = &sentinel;
	size_t len = 99;
	int ret, fd = create_file("read-errors", payload, sizeof(payload) - 1);

	close(fd);
	read_injections = 0;
	read_behavior = READ_SHORT;
	ret = read_file_into_buf(path("read-errors"), &buffer, &len);
	read_behavior = READ_NORMAL;
	assert_true(read_injections > 1);
	assert_int_equal(ret, 0);
	assert_int_equal(len, sizeof(payload) - 1);
	assert_memory_equal(buffer, payload, sizeof(payload));
	free(buffer);
	for (enum read_behavior mode = READ_EOF; mode <= READ_ERROR; mode++) {
		buffer = &sentinel;
		len = 99;
		read_injections = 0;
		read_behavior = mode;
		ret = read_file_into_buf(path("read-errors"), &buffer, &len);
		read_behavior = READ_NORMAL;
		assert_int_equal(read_injections, 1);
		assert_int_equal(ret, mode == READ_EOF ? -EMSGSIZE : -EIO);
		assert_ptr_equal(buffer, &sentinel);
		assert_int_equal(len, 99);
	}
	assert_int_equal(read_file_into_buf(path("read-errors"), NULL, &len), -EINVAL);
	assert_int_equal(read_file_into_buf(path("read-errors"), &buffer, NULL), -EINVAL);
	assert_int_equal(read_file_into_buf(path("missing"), &buffer, &len), -ENOENT);
	assert_ptr_equal(buffer, &sentinel);
	assert_int_equal(len, 99);
	unlink(path("read-errors"));
}

static void test_util_read_file_interruption_and_original_errno(void **state)
{
	(void)state;
	const char payload[] = "retry an interrupted read";
	unsigned char marker, *buffer = &marker;
	size_t len = 99;
	int ret, fd = create_file("interrupted", payload, sizeof(payload));

	close(fd);
	read_injections = 0;
	read_behavior = READ_EINTR_ONCE;
	ret = read_file_into_buf(path("interrupted"), &buffer, &len);
	read_behavior = READ_NORMAL;
	assert_int_equal(read_injections, 1);
	assert_int_equal(ret, 0);
	assert_int_equal(len, sizeof(payload));
	assert_memory_equal(buffer, payload, sizeof(payload));
	free(buffer);
	buffer = &marker;
	len = 99;
	read_injections = 0;
	read_behavior = READ_ERROR;
	clobber_close_errno = true;
	ret = read_file_into_buf(path("interrupted"), &buffer, &len);
	read_behavior = READ_NORMAL;
	clobber_close_errno = false;
	assert_int_equal(read_injections, 1);
	assert_int_equal(ret, -EIO);
	assert_ptr_equal(buffer, &marker);
	assert_int_equal(len, 99);
	stat_injections = 0;
	supplied_stat_error = EOVERFLOW;
	clobber_close_errno = true;
	ret = read_file_into_buf(path("interrupted"), &buffer, &len);
	supplied_stat_error = 0;
	clobber_close_errno = false;
	assert_int_equal(stat_injections, 1);
	assert_int_equal(ret, -EOVERFLOW);
	assert_ptr_equal(buffer, &marker);
	unlink(path("interrupted"));
}

static void test_util_read_file_large_size_and_no_memory(void **state)
{
	(void)state;
	unsigned char marker, *buffer = &marker;
	size_t len = 99;
	int ret, fd = create_file("large-size", "", 0);

	close(fd);
	/* Simulate a huge stat result without allocating or creating a huge file. */
	stat_injections = 0;
	stat_size_enabled = true;
	supplied_file_size = sizeof(off_t) >= 8 ? INT64_MAX : INT32_MAX;
	if ((uintmax_t)supplied_file_size >= SIZE_MAX)
		supplied_file_size = (off_t)(SIZE_MAX - 1);
	failed_allocation = ALLOC_CALLOC;
	fail_allocation_at = 1;
	allocation_calls = 0;
	ret = read_file_into_buf(path("large-size"), &buffer, &len);
	failed_allocation = ALLOC_NONE;
	stat_size_enabled = false;
	assert_int_equal(stat_injections, 1);
	assert_int_equal(ret, -ENOMEM);
	assert_int_equal(allocation_calls, 1);
	assert_ptr_equal(buffer, &marker);
	assert_int_equal(len, 99);
#if SIZE_MAX < INT64_MAX
	/* This boundary is representable only with size_t narrower than off_t. */
	if (sizeof(off_t) > sizeof(size_t)) {
		stat_injections = 0;
		stat_size_enabled = true;
		supplied_file_size = (off_t)SIZE_MAX;
		failed_allocation = ALLOC_CALLOC;
		allocation_calls = 0;
		ret = read_file_into_buf(path("large-size"), &buffer, &len);
		failed_allocation = ALLOC_NONE;
		stat_size_enabled = false;
		assert_int_equal(stat_injections, 1);
		assert_int_equal(ret, -EOVERFLOW);
		assert_int_equal(allocation_calls, 0);
		assert_ptr_equal(buffer, &marker);
	}
#endif
	unlink(path("large-size"));
}

static void test_util_output_file_and_same_file(void **state)
{
	(void)state;
	struct stat st;
	int original = create_file("output", "old contents", 12);
	int output = openfileoutput(path("output"));
	int other = create_file("other", "", 0);
	int hardlink_fd;

	assert_true(output >= 0);
	assert_int_equal(fstat(original, &st), 0);
	assert_int_equal(st.st_size, 0);
	assert_true(check_same_file(original, output));
	assert_false(check_same_file(original, other));
	assert_false(check_same_file(-1, output));
	assert_false(check_same_file(original, -1));
	assert_int_equal(link(path("output"), path("hardlink")), 0);
	hardlink_fd = open(path("hardlink"), O_RDONLY);
	assert_true(hardlink_fd >= 0);
	assert_true(check_same_file(original, hardlink_fd));
	close(hardlink_fd);
	close(original);
	close(output);
	close(other);
	unlink(path("output"));
	unlink(path("other"));
	unlink(path("hardlink"));
	output = openfileoutput(path("new-output"));
	assert_true(output >= 0);
	assert_int_equal(fstat(output, &st), 0);
	assert_int_equal(st.st_mode & 0777, 0600);
	close(output);
	unlink(path("new-output"));
	assert_true(openfileoutput(path("missing/output")) < 0);
}

static void test_util_output_file_follows_symlinks(void **state)
{
	(void)state;
	struct stat st;
	char buffer[8];
	int target = create_file("symlink-target", "old", 3);
	int untouched = create_file("untouched", "keep", 4);
	int fd;

	assert_int_equal(symlink(path("symlink-target"), path("output-link")), 0);
	/* This is the current POSIX-open contract, not protection against symlinks. */
	fd = openfileoutput(path("output-link"));
	assert_true(fd >= 0);
	assert_true(check_same_file(fd, target));
	assert_int_equal(fstat(target, &st), 0);
	assert_int_equal(st.st_size, 0);
	assert_int_equal(read(untouched, buffer, sizeof(buffer)), 4);
	assert_memory_equal(buffer, "keep", 4);
	close(fd);
	close(target);
	close(untouched);
	unlink(path("output-link"));
	unlink(path("symlink-target"));
	unlink(path("untouched"));
	assert_int_equal(mkdir(path("real-directory"), 0700), 0);
	assert_int_equal(symlink(path("real-directory"), path("directory-link")), 0);
	fd = openfileoutput(path("directory-link/new-file"));
	assert_true(fd >= 0);
	close(fd);
	assert_int_equal(access(path("real-directory/new-file"), F_OK), 0);
	unlink(path("real-directory/new-file"));
	unlink(path("directory-link"));
	rmdir(path("real-directory"));
}

static void test_util_directory_creation_and_removal(void **state)
{
	(void)state;
	char nested[512];
	char root[] = "/";
	struct stat st;
	int fd;

	snprintf(nested, sizeof(nested), "%s/tree/sub/leaf", tmpdir);
	assert_int_equal(mkpath(nested, 0700), 0);
	assert_int_equal(mkpath(nested, 0700), 0);
	assert_int_equal(stat(nested, &st), 0);
	assert_true(S_ISDIR(st.st_mode));
	assert_int_equal(st.st_mode & 0777, 0700);
	assert_int_equal(mkpath(NULL, 0700), -EINVAL);
	assert_int_equal(mkpath(root, 0700), 0);
	fd = create_file("keep", "outside tree", 12);
	close(fd);
	/* Removing a tree must remove the symlink, without following its target. */
	assert_int_equal(symlink(path("keep"), path("tree/sub/link")), 0);
	fd = create_file("tree/sub/leaf/data", "data", 4);
	close(fd);
	assert_int_equal(swupdate_remove_directory("tree"), 0);
	assert_int_equal(access(path("tree"), F_OK), -1);
	assert_int_equal(access(path("keep"), F_OK), 0);
	assert_int_equal(swupdate_remove_directory("tree"), 0);
	assert_int_equal(swupdate_remove_directory("keep"), -ENODEV);
	snprintf(nested, sizeof(nested), "%s/keep/child", tmpdir);
	assert_int_equal(mkpath(nested, 0700), -ENOTDIR);
	unlink(path("keep"));
}

static void test_util_mkpath_existing_file_and_parent_error(void **state)
{
	(void)state;
	char filename[512], parent[512], child[512], dot[] = ".";
	int ret, fd = create_file("not-a-directory", "keep", 4);

	close(fd);
	snprintf(filename, sizeof(filename), "%s/not-a-directory", tmpdir);
	ret = mkpath(filename, 0700);
	unlink(filename);
	assert_int_equal(ret, -ENOTDIR);
	assert_int_equal(mkpath(dot, 0700), 0);
	snprintf(parent, sizeof(parent), "%s/denied", tmpdir);
	snprintf(child, sizeof(child), "%s/denied/child", tmpdir);
	denied_directory = parent;
	ret = mkpath(child, 0700);
	denied_directory = NULL;
	assert_int_equal(ret, -EACCES);
	assert_int_equal(access(child, F_OK), -1);
}

static void test_util_free_space_boundaries(void **state)
{
	(void)state;
	int fd = open(tmpdir, O_RDONLY | O_DIRECTORY);

	assert_true(fd >= 0);
	space_fd = fd;
	space_blocks = 2;
	assert_true(check_free_space(fd, 0, "image"));
	assert_true(check_free_space(fd, 8191, "image"));
	assert_true(check_free_space(fd, 8192, "image"));
	assert_false(check_free_space(fd, 8193, "image"));
	space_blocks = 0;
	assert_false(check_free_space(fd, 1, "image"));
	/* The multiplication of block count and block size must retain 64 bits. */
	space_blocks = 1048576;
	available_blocks = space_blocks;
	assert_true(check_free_space(fd, 4294967296LL, "image"));
	assert_false(check_free_space(fd, 4294967297LL, "image"));
	space_fd = -1;
	available_blocks = 2;
	/* If the OS cannot report capacity, the documented policy is to skip the check. */
	assert_true(check_free_space(-1, 8193, "image"));
	close(fd);
}

static void test_util_image_free_space(void **state)
{
	(void)state;
	struct img_type img = { .size = 8192 };
	int fd = open(tmpdir, O_RDONLY | O_DIRECTORY);

	assert_true(fd >= 0);
	space_fd = fd;
	space_blocks = 2;
	assert_true(img_check_free_space(&img, fd));
	img.size = 8193;
	errno = 0;
	assert_false(img_check_free_space(&img, fd));
	assert_int_equal(errno, ENOSPC);
	img.size = 64;
	img.is_encrypted = true;
	assert_int_equal(dict_set_value(&img.properties, "decrypted-size", "8193"), 0);
	assert_false(img_check_free_space(&img, fd));
	assert_int_equal(dict_set_value(&img.properties, "decrypted-size", "8192"), 0);
	assert_true(img_check_free_space(&img, fd));
	img.compressed = COMPRESSED_ZLIB;
	assert_int_equal(dict_set_value(&img.properties, "decompressed-size", "8193"), 0);
	assert_false(img_check_free_space(&img, fd));
	dict_drop_db(&img.properties);
	/* Missing optional size properties fall back to the stored archive size. */
	assert_true(img_check_free_space(&img, fd));
	img.size = 0;
	space_queries = 0;
	assert_true(img_check_free_space(&img, fd));
	img.size = -1;
	assert_false(img_check_free_space(&img, fd));
	assert_int_equal(space_queries, 0);
	space_fd = -1;
	close(fd);
}

static void test_util_free_space_reserved_blocks_and_units(void **state)
{
	(void)state;
	int fd = open(tmpdir, O_RDONLY | O_DIRECTORY);
	bool unprivileged, root, exact, too_large;

	assert_true(fd >= 0);
	space_fd = fd;
	space_blocks = 3;
	available_blocks = 1;
	supplied_euid = 1000;
	unprivileged = check_free_space(fd, 8192, "image");
	supplied_euid = 0;
	root = check_free_space(fd, 8192, "image");
#if !defined(__FreeBSD__)
	space_block_size = 8192;
#endif
	exact = check_free_space(fd, 12288, "image");
	too_large = check_free_space(fd, 12289, "image");
	supplied_euid = (uid_t)-1;
	space_fd = -1;
	space_blocks = available_blocks = 2;
	space_block_size = 4096;
	close(fd);
	assert_false(unprivileged);
	assert_true(root);
	assert_true(exact);
	assert_false(too_large);
}

static void test_util_image_free_space_invalid_properties(void **state)
{
	(void)state;
	const char *invalid[] = { "0", "-1", "bad", "17179869184G" };
	const char *properties[] = { "decrypted-size", "decompressed-size" };
	int fd = open(tmpdir, O_RDONLY | O_DIRECTORY);

	assert_true(fd >= 0);
	space_fd = fd;
	space_blocks = available_blocks = 2;
	for (size_t p = 0; p < ARRAY_SIZE(properties); p++) {
		struct img_type img = { .size = 64, .is_encrypted = p == 0,
			.compressed = p == 1 ? COMPRESSED_ZLIB : COMPRESSED_FALSE };

		for (size_t i = 0; i < ARRAY_SIZE(invalid); i++) {
			assert_int_equal(dict_set_value(&img.properties, properties[p], invalid[i]), 0);
			space_queries = 0;
			errno = 0;
			assert_false(img_check_free_space(&img, fd));
			assert_int_equal(errno, EINVAL);
			assert_int_equal(space_queries, 0);
		}
		dict_drop_db(&img.properties);
	}
	space_fd = -1;
	close(fd);
}

static void test_util_read_lines_fragmented_and_binary(void **state)
{
	(void)state;
	int fds[2], offset = 0;
	char buffer[64] = { 0 };
	const unsigned char binary[] = { 'a', 0, 'b', '\n' };

	assert_int_equal(pipe(fds), 0);
	assert_int_equal(write(fds[1], "first\npart", 10), 10);
	assert_int_equal(read_lines_notify(fds[0], buffer, sizeof(buffer), &offset, TRACELEVEL), 6);
	assert_int_equal(offset, 4);
	assert_string_equal(buffer, "part");
	assert_int_equal(write(fds[1], "ial\nlast\n", 9), 9);
	assert_int_equal(read_lines_notify(fds[0], buffer, sizeof(buffer), &offset, TRACELEVEL), 13);
	assert_int_equal(offset, 0);
	assert_string_equal(buffer, "partial\nlast\n");
	assert_int_equal(write(fds[1], binary, sizeof(binary)), sizeof(binary));
	assert_int_equal(read_lines_notify(fds[0], buffer, sizeof(buffer), &offset, TRACELEVEL), 4);
	assert_int_equal(offset, 0);
	assert_string_equal(buffer, "a@b\n");
	close(fds[1]);
	errno = 0;
	assert_int_equal(read_lines_notify(fds[0], buffer, sizeof(buffer), &offset, TRACELEVEL), 0);
	close(fds[0]);
}

static void test_util_read_lines_full_buffer(void **state)
{
	(void)state;
	int fds[2], offset = 0;
	char buffer[8] = { 0 };

	assert_int_equal(pipe(fds), 0);
	/* An overlong line must make progress even without a newline. */
	assert_int_equal(write(fds[1], "abcdefghij\n", 11), 11);
	assert_int_equal(read_lines_notify(fds[0], buffer, sizeof(buffer), &offset, TRACELEVEL), 7);
	assert_int_equal(offset, 0);
	assert_string_equal(buffer, "abcdefg");
	assert_int_equal(read_lines_notify(fds[0], buffer, sizeof(buffer), &offset, TRACELEVEL), 4);
	assert_int_equal(offset, 0);
	assert_string_equal(buffer, "hij\n");
	/* EOF leaves an unfinished line available to the caller. */
	assert_int_equal(write(fds[1], "tail", 4), 4);
	assert_int_equal(read_lines_notify(fds[0], buffer, sizeof(buffer), &offset, TRACELEVEL), 0);
	assert_int_equal(offset, 4);
	close(fds[1]);
	errno = 0;
	assert_int_equal(read_lines_notify(fds[0], buffer, sizeof(buffer), &offset, TRACELEVEL), 0);
	assert_int_equal(offset, 4);
	assert_string_equal(buffer, "tail");
	close(fds[0]);
}

static void test_util_nonblocking_and_read_line_errors(void **state)
{
	(void)state;
	int fds[2], flags, offset = 0;
	char buffer[8] = "keep";

	assert_int_equal(pipe(fds), 0);
	flags = fcntl(fds[0], F_GETFL);
	assert_true(flags >= 0);
	assert_int_equal(swupdate_file_setnonblock(fds[0], true), 0);
	assert_int_equal(fcntl(fds[0], F_GETFL), flags | O_NONBLOCK);
	assert_int_equal(read_lines_notify(fds[0], buffer, sizeof(buffer), &offset, TRACELEVEL), -EAGAIN);
	assert_int_equal(offset, 0);
	assert_string_equal(buffer, "keep");
	assert_int_equal(swupdate_file_setnonblock(fds[0], false), 0);
	assert_int_equal(fcntl(fds[0], F_GETFL), flags);
	assert_int_equal(swupdate_file_setnonblock(-1, true), -EFAULT);
	assert_int_equal(read_lines_notify(-1, buffer, sizeof(buffer), &offset, TRACELEVEL), -EBADF);
	assert_int_equal(offset, 0);
	assert_string_equal(buffer, "keep");
	close(fds[0]);
	close(fds[1]);
}

static void test_util_read_lines_eof_after_wouldblock(void **state)
{
	(void)state;
	int fds[2], offset = 0;
	char buffer[8] = "keep";

	assert_int_equal(pipe(fds), 0);
	assert_int_equal(swupdate_file_setnonblock(fds[0], true), 0);
	assert_int_equal(read_lines_notify(fds[0], buffer, sizeof(buffer), &offset, TRACELEVEL), -EAGAIN);
	close(fds[1]);
	/* A successful read returning EOF does not clear a previous errno. */
	errno = EAGAIN;
	assert_int_equal(read_lines_notify(fds[0], buffer, sizeof(buffer), &offset, TRACELEVEL), 0);
	assert_int_equal(offset, 0);
	assert_string_equal(buffer, "keep");
	close(fds[0]);
}

static void test_util_read_lines_invalid_bounds(void **state)
{
	(void)state;
	const int invalid_offsets[] = { -1, 7, 8, INT_MAX };
	int fds[2], offset = 0;
	char buffer[8] = "keep";

	assert_int_equal(pipe(fds), 0);
	assert_int_equal(swupdate_file_setnonblock(fds[0], true), 0);
	assert_int_equal(read_lines_notify(fds[0], buffer, 0, &offset, TRACELEVEL), -EINVAL);
	assert_int_equal(read_lines_notify(fds[0], buffer, 1, &offset, TRACELEVEL), -EINVAL);
	assert_int_equal(read_lines_notify(fds[0], buffer, -1, &offset, TRACELEVEL), -EINVAL);
	assert_int_equal(read_lines_notify(fds[0], NULL, sizeof(buffer), &offset, TRACELEVEL), -EINVAL);
	assert_int_equal(read_lines_notify(fds[0], buffer, sizeof(buffer), NULL, TRACELEVEL), -EINVAL);
	for (size_t i = 0; i < ARRAY_SIZE(invalid_offsets); i++) {
		offset = invalid_offsets[i];
		assert_int_equal(read_lines_notify(fds[0], buffer, sizeof(buffer), &offset, TRACELEVEL), -EINVAL);
		assert_int_equal(offset, invalid_offsets[i]);
		assert_string_equal(buffer, "keep");
	}
	offset = 0;
	assert_int_equal(write(fds[1], "a\n", 2), 2);
	assert_int_equal(read_lines_notify(fds[0], buffer, sizeof(buffer), &offset, TRACELEVEL), 2);
	close(fds[0]);
	close(fds[1]);
}

static void test_util_read_lines_allocation_failure(void **state)
{
	(void)state;
	int fds[2], offset = 0, ret;
	char buffer[16] = { 0 };

	assert_int_equal(pipe(fds), 0);
	assert_int_equal(write(fds[1], "pending", 7), 7);
	failed_allocation = ALLOC_STRDUP;
	allocation_calls = 0;
	fail_allocation_at = 2;
	ret = read_lines_notify(fds[0], buffer, sizeof(buffer), &offset, TRACELEVEL);
	failed_allocation = ALLOC_NONE;
	assert_int_equal(ret, -ENOMEM);
	assert_int_equal(offset, 0);
	assert_int_equal(write(fds[1], "ok\n", 3), 3);
	assert_int_equal(read_lines_notify(fds[0], buffer, sizeof(buffer), &offset, TRACELEVEL), 3);
	close(fds[0]);
	close(fds[1]);
}

int main(void)
{
	int error_count = 0;
	const struct CMUnitTest util_tests[] = {
	    cmocka_unit_test(test_util_snescape_json),
	    cmocka_unit_test(test_util_snescape_utf8),
	    cmocka_unit_test(test_level_known),
	    cmocka_unit_test(test_level_unknown),
	    cmocka_unit_test(test_source_known_values),
	    cmocka_unit_test(test_source_out_of_range),
	    cmocka_unit_test(test_status_known_values),
	    cmocka_unit_test(test_status_out_of_range),
	    cmocka_unit_test(test_util_ustrtoull),
	    cmocka_unit_test(test_util_size_delimiter_match),
	    cmocka_unit_test(test_util_is_filename_valid),
	    cmocka_unit_test(test_util_substring),
	    cmocka_unit_test(test_util_compare_versions),
	    cmocka_unit_test(test_util_output_size),
	    cmocka_unit_test(test_util_output_size_invalid_properties),
	    cmocka_unit_test(test_util_hex_conversion),
	    cmocka_unit_test(test_util_hash_conversion),
	    cmocka_unit_test(test_util_hex_validation),
	    cmocka_unit_test(test_util_compression_names),
	    cmocka_unit_test(test_util_size_conversion_boundaries),
	    cmocka_unit_test(test_util_size_unit_overflow),
	    cmocka_unit_test(test_util_hardware_revision_match),
	    cmocka_unit_test(test_util_string_split_allocation_failures),
	    cmocka_unit_test(test_util_string_split_empty_and_delimiters),
	    cmocka_unit_test(test_util_string_split_concurrent),
	    cmocka_unit_test(test_util_read_file_binary_and_empty),
	    cmocka_unit_test(test_util_read_file_short_reads_and_errors),
	    cmocka_unit_test(test_util_read_file_interruption_and_original_errno),
	    cmocka_unit_test(test_util_read_file_large_size_and_no_memory),
	    cmocka_unit_test(test_util_output_file_and_same_file),
	    cmocka_unit_test(test_util_output_file_follows_symlinks),
	    cmocka_unit_test(test_util_directory_creation_and_removal),
	    cmocka_unit_test(test_util_mkpath_existing_file_and_parent_error),
	    cmocka_unit_test(test_util_free_space_boundaries),
	    cmocka_unit_test(test_util_free_space_reserved_blocks_and_units),
	    cmocka_unit_test(test_util_image_free_space),
	    cmocka_unit_test(test_util_image_free_space_invalid_properties),
	    cmocka_unit_test(test_util_read_lines_fragmented_and_binary),
	    cmocka_unit_test(test_util_read_lines_full_buffer),
	    cmocka_unit_test(test_util_nonblocking_and_read_line_errors),
	    cmocka_unit_test(test_util_read_lines_eof_after_wouldblock),
	    cmocka_unit_test(test_util_read_lines_invalid_bounds),
	    cmocka_unit_test(test_util_read_lines_allocation_failure),
	};
	error_count += cmocka_run_group_tests_name("util", util_tests,
						   util_setup, util_teardown);
	return error_count;
}
