/*
 * (C) Copyright 2013
 * Stefano Babic, stefano.babic@swupdate.org.
 *
 * SPDX-License-Identifier:     GPL-2.0-only
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdarg.h>
#include <unistd.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/param.h>
#include <sys/mount.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <dirent.h>
#include <limits.h>
#include <time.h>
#include <libgen.h>
#include <regex.h>
#include <string.h>
#include <dirent.h>
#include "swupdate_dict.h"
#include "swupdate_image.h"

#if defined(__linux__)
#include <sys/statvfs.h>
#endif

#include "util.h"
#include "generated/autoconf.h"

/*
 * Configuration file for fw_env.config
 */

static char *fwenv_config = NULL;

static char* TMPDIR = NULL;
static char* TMPDIRSCRIPT = NULL;

/*
 * Convert a hash as hexa string into a sequence of bytes
 * hash must be an array of 32 bytes as specified by SHA256
 */
int ascii_to_bin(unsigned char *dest, size_t dstlen, const char *src)
{
	unsigned int i;
	unsigned int val;
	size_t srclen;

	if (src == NULL) {
		return 0;
	}

	srclen = strlen(src);

	if (srclen % 2)
		return -EINVAL;
	if (srclen == 2 * dstlen) {
		for (i = 0; i < dstlen; i++) {
			val = from_ascii(&src[i*2], 2, LG_16);
			dest[i] = val;
		}
	} else
		return -EINVAL;

	return 0;
}

static const struct {
	const char *name;
	int type;
} compressed_by_name[] = {
	{ "zlib", COMPRESSED_ZLIB },
	{ "xz", COMPRESSED_XZ },
	{ "zstd", COMPRESSED_ZSTD },
	{ "lz4", COMPRESSED_LZ4 },
};

int compressed_string_to_type(const char *s, int *out_type)
{
	size_t i;

	for (i = 0; i < ARRAY_SIZE(compressed_by_name); i++) {
		if (!strcmp(s, compressed_by_name[i].name)) {
			*out_type = compressed_by_name[i].type;
			return 0;
		}
	}
	return -1;
}

static int countargc(char *args, char **argv)
{
	int count = 0;

	while (isspace (*args))
		++args;
	while (*args) {
		if (argv)
			argv[count] = args;
		while (*args && !isspace (*args))
			++args;
		if (argv && *args)
			*args++ = '\0';
		while (isspace (*args))
			++args;
		count++;
	}
	return count;
}

/*
 * Directory for the files extracted from the SWU: TMPDIR if set, else
 * /run/swupdate if usable (as for the IPC sockets), else /tmp.
 * It should be private to SWUpdate, see check_tmpdir().
 */
const char* get_tmpdir(void)
{
	if (TMPDIR != NULL) {
		return TMPDIR;
	}

	const char *env_tmpdir = getenv("TMPDIR");
	if (env_tmpdir == NULL || env_tmpdir[0] == '\0') {
		if (access(RUNTIME_TMPDIR, W_OK) == 0)
			TMPDIR = (char*)RUNTIME_TMPDIR "/";
		else
			TMPDIR = (char*)"/tmp/";
		return TMPDIR;
	}

	if (env_tmpdir[strlen(env_tmpdir) - 1] == '/') {
		TMPDIR = (char*)env_tmpdir;
		return TMPDIR;
	}

	if (asprintf(&TMPDIR, "%s/", env_tmpdir) == -1) {
		TMPDIR = (char*)"/tmp/";
	}
	return TMPDIR;
}

/*
 * SWUpdate runs as root and creates files in TMPDIR with fixed names,
 * for example sw-description. If other users can write into it, they
 * can put a symlink or a file of their own there in advance and so
 * make SWUpdate overwrite another file, or change sw-description after
 * its signature was verified.
 */
void check_tmpdir(void)
{
	const char *tmpdir = get_tmpdir();
	struct stat st;

	if (stat(tmpdir, &st) < 0) {
		WARN("Temporary directory %s cannot be accessed: %s",
		     tmpdir, strerror(errno));
		return;
	}
	if (!S_ISDIR(st.st_mode)) {
		WARN("Temporary directory %s is not a directory", tmpdir);
		return;
	}
	if ((st.st_mode & (S_IWGRP | S_IWOTH)) || st.st_uid != geteuid()) {
		WARN("Temporary directory %s is not private to SWUpdate: other users "
		     "can tamper with the extracted files. Set TMPDIR to a directory "
		     "writable only by SWUpdate, for example %s.",
		     tmpdir, RUNTIME_TMPDIR);
	}
}

const char* get_tmpdirscripts(void)
{
	if (TMPDIRSCRIPT != NULL) {
		return TMPDIRSCRIPT;
	}

	if (asprintf(&TMPDIRSCRIPT, "%s%s", get_tmpdir(), SCRIPTS_DIR_SUFFIX) == -1) {
		TMPDIRSCRIPT = (char*)"/tmp/" SCRIPTS_DIR_SUFFIX;
	}
	return TMPDIRSCRIPT;
}

void swupdate_create_directory(const char* path) {
	char* dpath;
	if (asprintf(&dpath, "%s%s", get_tmpdir(), path) ==
		ENOMEM_ASPRINTF) {
		ERROR("OOM: Directory %s not created", path);
		return;
	}
	if (mkdir(dpath, 0777)) {
		WARN("Directory %s cannot be created: %s",
			 dpath, strerror(errno));
	}
	free(dpath);
}

static int _is_mount_point(const char *path, const char *parent_path) {
	struct stat path_stat, parent_stat;

	if (stat(path, &path_stat)) {
		if (errno == ENOENT)
			return 0;
		ERROR("stat for path %s failed: %s", path, strerror(errno));
		return -errno;
	}

	if (stat(parent_path, &parent_stat)) {
		ERROR("stat for parent path %s failed: %s", parent_path, strerror(errno));
		return -errno;
	}

	if (path_stat.st_dev != parent_stat.st_dev) {
		return 1;
	}

	return 0;
}

static int _remove_directory_cb(const char *fpath, const struct stat *sb,
								int typeflag, struct FTW *ftwbuf)
{
	(void)sb;
	(void)typeflag;
	(void)ftwbuf;
	return remove(fpath);
}

int swupdate_remove_directory(const char* path)
{
	char* dpath;
	struct stat path_stat;
	int ret;
	if (asprintf(&dpath, "%s%s", get_tmpdir(), path) ==
		ENOMEM_ASPRINTF) {
		ERROR("OOM: Directory %s not removed", path);
		return -ENOMEM;
	}

	if (stat(dpath, &path_stat)) {
		/* not exist, return ok */
		if (errno == ENOENT) {
			ret = 0;
			goto out;
		}
		ERROR("stat for path %s failed: %s", path, strerror(errno));
		ret = -errno;
		goto out;
	}
	if (!S_ISDIR(path_stat.st_mode)) {
		ERROR("Tried to remove %s dir, but it is not a dir", path);
		ret = -ENODEV;
		goto out;
	}
	ret = _is_mount_point(dpath, get_tmpdir());
	if (ret < 0)
		goto out;

	if (ret) {
		WARN("Unexpected mountpoint, unmounting: %s", dpath);
		ret = swupdate_umount(dpath);
		if (ret && errno != EINVAL) {
			ret = -errno;
			ERROR("Can't unmount path %s: %s", dpath, strerror(errno));
			goto out;
		}
	}

	ret = nftw(dpath, _remove_directory_cb, 64, FTW_DEPTH | FTW_PHYS);
out:
	free(dpath);
	return ret;
}

char **splitargs(char *args, int *argc)
{
	char **argv = NULL;
	int argn = 0;

	if (args && *args
		&& (args = strdup(args))
		&& (argn = countargc(args, NULL))
		&& (argv = malloc((argn + 2) * sizeof (char *)))) {
			*argv++ = args;
			argn = countargc(args, argv);
			argv[argn] = NULL;
		}

		*argc = argn;
		return argv;
}

void freeargs (char **argv)
{
	if (argv) {
		free(argv[-1]);
		free(argv - 1);
	}
}

void *saferealloc(void *ptr, size_t size) {
    void *ret = realloc(ptr, size);
    /*
     * Realloc does not touch the original block if fails.
     * Policy is to free memory and returns with error (Null)
     */
    if (!ret && ptr)
        free(ptr);
    return ret;
}


/*
 * Concatente array of strings in a single string
 * The allocated string must be freed by the caller
 * delim can be used to separate substrings
 */
char *mstrcat(const char **nodes, const char *delim)
{
	const char **node;
	char *dest = NULL, *buf = NULL;

	if (!delim)
		delim = "";
	for (node = nodes; *node != NULL; node++) {
		/* first run, just copy first entry */
		if (!dest) {
			dest = strdup(*node);
			if (!dest)
				return NULL;
		} else {
			if (asprintf(&buf, "%s%s%s", dest, delim, *node) ==
				ENOMEM_ASPRINTF) {
				ERROR("Path too long, OOM");
				free(dest);
				return NULL;
			}

			/*
			 * Free previous concatenated string
			 */
			free(dest);
			dest = buf;
		}
	}
	return dest;
}

char *swupdate_strcat(int n, ...)
{
	const char *nodes[n + 1];

	va_list valist;

	va_start(valist, n);

	for(int i = 0; i < n; i++)
		nodes[i] = va_arg(valist, const char *);
	nodes[n] = NULL;

	va_end(valist);

	return mstrcat(nodes, NULL);
}

/*
 * Alocate and return a string as part of
 * another string
 * s = substring(src, n)
 * the returned string is allocated on the heap
 * and must be freed by the caller
 */
char *substring(const char *src, int first, int len) {
	char *s;
	size_t srclen = strlen(src);

	if (first < 0 || len < 0 || (size_t)first > srclen)
		return NULL;
	/* do not read past the end of src */
	if ((size_t)len > srclen - first)
		len = srclen - first;
	s = malloc(len + 1);
	if (!s)
		return NULL;
	memcpy(s, &src[first], len);
	s[len] = '\0';
	return s;
}

/*
 * Convert all chars of a string to lower,
 * there is no ready to use function
 */

char *string_tolower(char *s)
{
	char *p = s;
	for ( ; *p; ++p) *p = tolower(*p);
	return s;
}

int openfileoutput(const char *filename)
{
	int fdout;

	fdout = open(filename, O_CREAT | O_WRONLY | O_TRUNC,  S_IRUSR | S_IWUSR );
	if (fdout < 0)
		ERROR("I cannot open %s %d", filename, errno);

	return fdout;
}

int read_file_into_buf(const char *filename, unsigned char **buffer, size_t *len)
{
	struct stat st;
	unsigned char *data = NULL;
	int fd = -1;
	int error;
	ssize_t rd;
	size_t offset = 0;

	if (!buffer || !len)
		return -EINVAL;

	fd = open(filename, O_RDONLY);
	if (fd < 0) {
		error = errno;
		ERROR("Failed to open file \"%s\"", filename);
		return -error;
	}

	if (fstat(fd, &st) < 0) {
		error = errno;
		ERROR("Failed to stat file \"%s\"", filename);
		close(fd);
		return -error;
	}

	if (st.st_size < 0) {
		close(fd);
		return -EIO;
	}
	if ((uintmax_t)st.st_size >= SIZE_MAX) {
		close(fd);
		return -EOVERFLOW;
	}

	/* Allocate st.st_size + 1 so the buffer is always null-terminated
	 * (useful for text callers; binary callers simply ignore the extra byte). */
	data = calloc(1, st.st_size ? (size_t)st.st_size + 1 : 1U);
	if (!data) {
		close(fd);
		return -ENOMEM;
	}

	while (offset < (size_t)st.st_size) {
		rd = read(fd, data + offset, (size_t)st.st_size - offset);
		if (rd < 0) {
			if (errno == EINTR)
				continue;
			error = errno;
			ERROR("Failed to read file \"%s\"", filename);
			free(data);
			close(fd);
			return -error;
		}
		if (rd == 0) {
			free(data);
			close(fd);
			return -EMSGSIZE;
		}
		offset += (size_t)rd;
	}

	close(fd);
	*buffer = data;
	*len = (size_t)st.st_size;
	return 0;
}

int mkpath(char *dir, mode_t mode)
{
	struct stat st;
	int ret;

	if (!dir) {
		return -EINVAL;
	}

	if (!strcmp(dir, "/") || !strcmp(dir, "."))
		return 0;

	ret = mkpath(dirname(strdupa(dir)), mode);
	if (ret)
		return ret;

	if (mkdir(dir, mode) == -1) {
		if (errno != EEXIST)
			return -errno;
		if (stat(dir, &st))
			return -errno;
		if (!S_ISDIR(st.st_mode))
			return -ENOTDIR;
	}
	return 0;
}

/**
 * hwid_match - try to match a literal or RE hwid
 * @rev: literal or RE specification
 * @hwrev: current HW revision
 *
 * Return: 0 if match found, non-zero otherwise
 */
int hwid_match(const char* rev, const char* hwrev)
{
	int ret, prefix_len;
	char errbuf[256];
	regex_t re;
	const char *re_str;

	prefix_len = strlen(HWID_REGEXP_PREFIX);

	/* literal revision */
	if (strncmp(rev, HWID_REGEXP_PREFIX, prefix_len)) {
		ret = strcmp(rev, hwrev);
		goto out;
	}

	/* regexp revision */
	re_str = rev+prefix_len;

	if ((ret = regcomp(&re, re_str, REG_EXTENDED|REG_NOSUB)) != 0) {
		regerror(ret, &re, errbuf, sizeof(errbuf));
		ERROR("error in regexp %s: %s", re_str, errbuf);
		goto out;
	}

	if ((ret = regexec(&re, hwrev, 0, NULL, 0)) == 0)
		TRACE("hwrev %s matched by regexp %s", hwrev, re_str);
	else
		TRACE("no match of hwrev %s with regexp %s", hwrev, re_str);

	regfree(&re);
out:
	return ret;
}

uintmax_t
from_ascii (char const *where, size_t digs, unsigned logbase)
{
	uintmax_t value = 0;
	char const *buf = where;
	char const *end = buf + digs;
	int overflow = 0;
	static char codetab[] = "0123456789ABCDEF";

	for (; *buf == ' '; buf++)
	{
		if (buf == end)
		return 0;
	}

	if (buf == end || *buf == 0)
		return 0;
	while (1)
	{
		unsigned d;

		char *p = strchr (codetab, toupper (*buf));
		if (!p)
		{
			ERROR("Malformed number %.*s", (int)digs, where);
			break;
		}

		d = p - codetab;
		if ((d >> logbase) > 1)
		{
			ERROR("Malformed number %.*s", (int)digs, where);
			break;
		}
		value += d;
		if (++buf == end || *buf == 0)
			break;
		overflow |= value ^ (value << logbase >> logbase);
		value <<= logbase;
	}
	if (overflow)
		ERROR("Archive value %.*s is out of range",
			(int)digs, where);
	return value;
}

int ascii_to_hash(unsigned char *hash, const char *s)
{
	return ascii_to_bin(hash, SHA256_HASH_LENGTH, s);
}

void hash_to_ascii(const unsigned char *hash, char *str)
{
	int i;
	char *s = str;

	for (i = 0; i < SHA256_HASH_LENGTH; i++) {
		sprintf(s, "%02x", hash[i]);
		s += 2;
	}
	*s = '\0';
}

/*
 * Check that hash is not zeroes
 */
int IsValidHash(const unsigned char *hash)
{
	int i;

	if (!hash)
		return 0;

	for (i = 0; i < SHA256_HASH_LENGTH; i++) {
		if (hash[i] != 0)
			return 1;
	}

	return 0;
}

int count_elem_list(struct imglist *list)
{
	int count = 0;
	struct img_type *img;

	LIST_FOREACH(img, list, next) {
		count++;
	}

	return count;
}

bool is_hex_str(const char *ascii) {
	unsigned int i, size;

	if (!ascii)
		return false;

	size = strlen(ascii);
	if (!size)
		return false;

	for (i = 0;  i < size; ++i) {
		if (!isxdigit(ascii[i]))
			return false;
	}
	return true;
}

const char *get_fwenv_config(void) {
	if (!fwenv_config)
#if defined(CONFIG_UBOOT)
		return CONFIG_UBOOT_FWENV;
#else
		return NULL;
#endif
	return fwenv_config;
}

void set_fwenv_config(const char *fname) {
	if (!fname)
		return;

	if (fwenv_config)
		free(fwenv_config);

	fwenv_config = strdup(fname);
}


char** string_split(const char* in, const char d)
{
	char** result;
	size_t count = 1, idx = 0;
	char delim[2];
	delim[0] = d;
	delim[1] = 0;
	char *s = strdup(in);
	char* tmp = s;
	char *saveptr;
	if (!s)
		return NULL;

	/* Count how many elements will be extracted. */
	while (*tmp) {
		if (d == *tmp)
			count++;
		tmp++;
	}

	if (count > SIZE_MAX / sizeof(*result) - 1) {
		free(s);
		errno = ENOMEM;
		return NULL;
	}
	result = malloc(sizeof(*result) * (count + 1));
	if (!result) {
		free(s);
		errno = ENOMEM;
		return NULL;
	}
	result[0] = NULL;
	char *token = strtok_r(s, delim, &saveptr);
	while (token) {
		result[idx] = strdup(token);
		if (!result[idx]) {
			free_string_array(result);
			free(s);
			errno = ENOMEM;
			return NULL;
		}
		result[++idx] = NULL;
		token = strtok_r(NULL, delim, &saveptr);
	}
	free(s);
	return result;
}

/*
 * Count number of elements in an array of strings
 * Last item must have a NULL terminator
 */
unsigned int count_string_array(const char **nodes)
{
	const char **iter = nodes;
	int count = 0;

	while (*iter != NULL) {
		iter++;
		count++;
	}
	return count;
}

void free_string_array(char **nodes)
{
	char **iter;
	if (!nodes)
		return;
	for (iter = nodes; *iter != NULL; iter++) {
		free(*iter);
		*iter = NULL;
	}
	free(nodes);
}

/*
 * Determines if ustrtoull() consumes a size-type delimiter
 * from the provided string.
 */
int size_delimiter_match(const char *size)
{
	char *suffix = NULL, *usuffix = NULL;
	strtoull(size, &suffix, 10);
	ustrtoull(size, &usuffix, 10);
	return suffix != usuffix;
}

/*
 * Like strtoull(), but automatically scales the conversion
 * result by size-type units, and only returns a pointer to
 * the size unit in the string if requested by the caller.
 *
 * Sets errno to ERANGE if strtoull() found no digits or
 * encountered an overflow, and returns 0 in both cases.
 */
unsigned long long ustrtoull(const char *cp, char **endptr, unsigned int base)
{
	errno = 0;
	char *endp = NULL;
	unsigned long long multiplier = 1;

	if (strnlen(cp, MAX_SEEK_STRING_SIZE) == 0) {
		return 0;
	}

	unsigned long long result = strtoull(cp, &endp, base);

	if (cp == endp || (result == ULLONG_MAX && errno == ERANGE)) {
		errno = ERANGE;
		result = 0;
		goto out;
	}

	switch (*endp) {
	case 'G':
	case 'g':
		multiplier *= 1024;
		/* fall through */
	case 'M':
	case 'm':
		multiplier *= 1024;
		/* fall through */
	case 'K':
	case 'k':
		multiplier *= 1024;
		if (endp[1] == 'i') {
			if (endp[2] == 'B')
				endp += 3;
			else
				endp += 2;
		} else {
			endp += 1;
		}
	case 0:
		break;
	default:
		errno = EINVAL;
		result = 0;
		goto out;
	}
	if (result > ULLONG_MAX / multiplier) {
		errno = ERANGE;
		result = 0;
	} else {
		result *= multiplier;
	}

out:
	if (endptr)
		*endptr = endp;

	return result;
}

bool strtobool(const char *s)
{
	if (s && (!strcmp(s, "true") || !strcmp(s, "TRUE")))
		return true;
	return false;
}

int swupdate_mount(const char *device, const char *dir, const char *fstype)
{
#if defined(__linux__)
	return mount(device, dir, fstype, 0, NULL);
#elif defined(__FreeBSD__)
	int iovlen = 8;
	struct iovec iov[iovlen];
	int mntflags = 0;
	char errmsg[255];
	memset(errmsg, 0, sizeof(errmsg));
	iov[0].iov_base = (void*)"fstype";
	iov[0].iov_len = strlen("fstype") + 1;
	iov[1].iov_base = (void*)fstype;
	iov[1].iov_len = strlen(fstype) + 1;
	iov[2].iov_base = (void*)"fspath";
	iov[2].iov_len = strlen("fspath") + 1;
	iov[3].iov_base = (void*)dir;
	iov[3].iov_len = strlen(dir) + 1;
	iov[4].iov_base = (void*)"from";
	iov[4].iov_len = strlen("from") + 1;
	iov[5].iov_base = (void*)device;
	iov[5].iov_len = strlen(device) + 1;
	/* The underlying fs driver may require a
	   buffer for an error message, even if we
	   do not use it here. */
	iov[6].iov_base = (void*)"errmsg";
	iov[6].iov_len = strlen("errmsg") + 1;
	iov[7].iov_base = errmsg;
	iov[7].iov_len = strlen(errmsg) + 1;
	return nmount(iov, iovlen, mntflags);
#else
	/* Not implemented for this OS, no specific errno. */
	(void)device;
	(void)dir;
	(void)fstype;
	errno = 0;
	return -1;
#endif
}

int swupdate_umount(const char *dir)
{
#if defined(__linux__)
	return umount(dir);
#elif defined(__FreeBSD__)
	int mntflags = 0;
	return unmount(dir, mntflags);
#else
	/* Not implemented for this OS, no specific errno. */
	(void)dir;
	errno = 0;
	return -1;
#endif
}

static const char *mount_points[] = {
	[MNT_SCRIPTS] = SCRIPTS_DIR_SUFFIX,
	[MNT_DATA] = DATADST_DIR_SUFFIX,
	[MNT_BOOT_SCRIPTS] = BOOT_SCRIPT_SUFFIX
};

char *swupdate_temporary_mount(tmp_mountpoint_t type, const char *device, const char *fstype)
{
	char *mountpoint;
	const char *dir;
	int ret = 0;
	unsigned int len;

	if (type != MNT_SCRIPTS && type != MNT_DATA && type != MNT_BOOT_SCRIPTS)
		return NULL;

	if (!device || !strlen(device)) {
		ERROR("Mount requested without Device");
		return NULL;
	}

	dir = mount_points[type];
	len = asprintf(&mountpoint, "%s%sXXXXXX/", get_tmpdir(), dir);
	if (len == -1) {
		ERROR("Unable to allocate memory");
		return NULL;
	}

	mountpoint[len-1] = '\0'; /* last six characters of template must be XXXXXX */

	if (!mkdtemp(mountpoint)) {
		TRACE("Unable to create a unique temporary directory %s: %s",
			mountpoint, strerror(errno));
		free(mountpoint);
		return NULL;
	}

	ret = swupdate_mount(device, mountpoint, fstype);
	if (ret) {
		TRACE("Device %s with filesystem %s cannot be mounted: %s",
			device, fstype, strerror(errno));
		rmdir(mountpoint);
		free(mountpoint);
		return NULL;
	}

	mountpoint[len-1] = '/';  /* restore the trailing slash */

	return mountpoint;
}

int swupdate_temporary_umount(char *mountpoint)
{
	int ret = 0;
	if (swupdate_umount(mountpoint)) {
		TRACE("Unable to unmount %s: %s", mountpoint, strerror(errno));
		ret = -EFAULT;
	}
	if (ret == 0 && rmdir(mountpoint) == -1) {
		if (errno != EROFS) {
			TRACE("Unable to remove directory %s: %s", mountpoint, strerror(errno));
			ret = -EROFS;
		}
	}
	free(mountpoint);

	return ret;
}

/*
 * Date time in SWUpdate
 * @return : date in ISO8601 (it must be freed by caller)
 */
char *swupdate_time_iso8601(struct timeval *tv)
{
	#define DATE_SIZE_ISO8601	128
	struct timeval now;
	int ms;
	char msbuf[4];
	/* date length is fix, reserve enough space */
	char *buf = (char *)malloc(DATE_SIZE_ISO8601);
	char *tmp;

	if (!buf)
		return NULL;

	if (tv == NULL)
		gettimeofday(&now, NULL);
	else {
		now.tv_sec = tv->tv_sec;
		now.tv_usec = tv->tv_usec;
	}
	ms = now.tv_usec / 1000;

	(void)strftime(buf, DATE_SIZE_ISO8601, "%Y-%m-%dT%T.***%z", localtime(&now.tv_sec));

	/*
	 * Replace '*' placeholder with ms value
	 */
	snprintf(msbuf, sizeof(msbuf), "%03d", ms);
	tmp = strchr(buf, '*');
	if (tmp)
		memcpy(tmp, msbuf, 3);

	/*
	 * strftime add 4 bytes for timezone, ISO8601 uses
	 * +hh notation. Drop the last two bytes.
	 */
	buf[strlen(buf) - 2] = '\0';

	return buf;
}

int swupdate_file_setnonblock(int fd, bool block)
{
	int flags;

	flags = fcntl(fd, F_GETFL, 0);
	if (flags == -1)
		return -EFAULT;

	if (block)
		flags |= O_NONBLOCK;
	else
		flags &= ~O_NONBLOCK;

	return fcntl(fd, F_SETFL, flags);
}

/* Write escaped output to sized buffer */
size_t snescape(char *dst, size_t n, const char *src)
{
	size_t len = 0;

	if (n < 3)
		return 0;

	memset(dst, 0, n);

	for (int i = 0; src[i] != '\0'; i++) {
		unsigned char c = (unsigned char)src[i];
		size_t utf8len = 1;

		/* Never truncate a valid multibyte character. */
		if (c >= 0xf0 && c <= 0xf4)
			utf8len = 4;
		else if (c >= 0xe0 && c <= 0xef)
			utf8len = 3;
		else if (c >= 0xc2 && c <= 0xdf)
			utf8len = 2;

		/* Invalid or incomplete sequences are processed byte by byte. */
		for (size_t j = 1; j < utf8len; j++) {
			unsigned char next = (unsigned char)src[i + j];

			if (next < 0x80 || next > 0xbf ||
			    (j == 1 && ((c == 0xe0 && next < 0xa0) ||
					(c == 0xed && next > 0x9f) ||
					(c == 0xf0 && next < 0x90) ||
					(c == 0xf4 && next > 0x8f)))) {
				utf8len = 1;
				break;
			}
		}

		if (utf8len > 1 && (len >= n || utf8len >= n - len)) {
			len += utf8len;
			i += utf8len - 1;
			continue;
		}
		if (c < 0x20) {
			if (len < n && n - len > 6)
				snprintf(dst + len, n - len, "\\u%04x", c);
			len += 6;
			continue;
		}
		if (src[i] == '\\' || src[i] == '\"') {
			if (len < n - 2)
				dst[len] = '\\';
			len++;
		}
		if (len < n - 1)
			dst[len] = src[i];
		len++;
	}

	return len;
}

/*
 * If major:minor is a containerized filesystem, e.g., in case of LUKS,
 * return the pointed-to device name.
 */
static int filter_slave(const struct dirent *ent) {
	return (strcmp(ent->d_name, ".") && strcmp(ent->d_name, ".."));
}
static char *get_root_containerized_fs(int major, int minor)
{
	struct dirent **devlist = NULL;
	char *devname = NULL;
	char buf[23+4+7+1];
	int ret = snprintf(buf, sizeof(buf), "/sys/dev/block/%d:%d/slaves", major, minor);
	if (ret < 0 || ret >= sizeof(buf)) {
		return NULL;
	}
	if (scandir(buf, &devlist, filter_slave, NULL) == 1) {
		devname = strdup(devlist[0]->d_name);
	}
	free(devlist);
	return devname;
}

/*
 * Return the real full path to a device, or NULL.
 */
static char *getroot_abs_path(char* devname)
{
	int fd;
	char *path;

	if (!devname)
		return NULL;

	if ((path = realpath(devname, NULL))) {
		if ((fd = open(path, O_RDWR | O_CLOEXEC)) != -1) {
			(void)close(fd);
			free(devname);
			return path;
		}
		free(path);
	}

	char* prefix = (char*)"/dev/";
	int prefix_len = strlen(prefix);
	int devname_len = strnlen(devname, PATH_MAX - prefix_len - 1);
	char *tmp = alloca(sizeof(char) * (prefix_len + devname_len + 1));
	(void)strcpy(strcpy(tmp, prefix) + prefix_len, devname);
	free(devname);
	if ((path = realpath(tmp, NULL))) {
		if ((fd = open(path, O_RDWR | O_CLOEXEC)) != -1) {
			(void)close(fd);
			return path;
		}
		free(path);
	}
	return NULL;
}

/*
 * Return the rootfs's device name from /proc/partitions supporting
 * containerized filesystems such as, e.g., LUKS.
 */
static char *get_root_from_partitions(void)
{
	struct stat info;
	FILE *fp;
	char *devname = NULL;
	unsigned long major, minor, nblocks;
	char buf[256];
	int ret, dev_major, dev_minor;

	if (stat("/", &info) < 0)
		return NULL;

	dev_major = info.st_dev / 256;
	dev_minor = info.st_dev % 256;

	devname = get_root_containerized_fs(dev_major, dev_minor);
	if (devname) {
		return getroot_abs_path(devname);
	}

	fp = fopen("/proc/partitions", "r");
	if (!fp)
		return NULL;

	while (fgets(buf, sizeof(buf), fp)) {
		ret = sscanf(buf, "%ld %ld %ld %ms",
			     &major, &minor, &nblocks, &devname);
		if (ret != 4)
			continue;
		if ((major == dev_major) && (minor == dev_minor)) {
			fclose(fp);
			return getroot_abs_path(devname);
		}
		free(devname);
	}

	fclose(fp);
	return NULL;
}

/*
 * Return the rootfs's device name from /proc/self/mountinfo.
 * Needed for filesystems having synthetic stat(2) st_dev
 * values such as BTRFS.
 */
static char *get_root_from_mountinfo(void)
{
	char *mnt_point, *device = NULL;
	unsigned int dev_major, dev_minor;
	FILE *fp = fopen("/proc/self/mountinfo", "r");
	if (!fp)
		return NULL;
	while (fp && !feof(fp)) {
		/* format: https://www.kernel.org/doc/Documentation/filesystems/proc.txt */
		if (fscanf(fp, "%*s %*s %u:%u %*s %ms %*s %*[-] %*s %ms %*s",
			   &dev_major, &dev_minor, &mnt_point, &device) == 4) {
			if ( (!strcmp(mnt_point, "/")) && (strcmp(device, "none")) ) {
				free(mnt_point);
				char *dpath;
				if ((dpath = realpath(device, NULL))) {
					free(device);
					device = dpath;
					struct stat dinfo;
					if (stat(device, &dinfo) == 0) {
						dev_major = dinfo.st_rdev / 256;
						dev_minor = dinfo.st_rdev % 256;
					}
				}
				if ((dpath = get_root_containerized_fs(dev_major, dev_minor))) {
					free(device);
					device = getroot_abs_path(dpath);
				}
				break;
			}
			free(mnt_point);
			free(device);
		}
		device = NULL;
	}
	(void)fclose(fp);
	return device;
}

#define MAX_CMDLINE_LENGTH 4096
char **parse_linux_cmdline(void)
{
	char *buf;
	FILE *fp;
	int ret;
	char **parms = NULL;

	fp = fopen("/proc/cmdline", "r");
	if (!fp)
		return NULL;
	buf = (char *)calloc(1, MAX_CMDLINE_LENGTH);
	if (!buf) {
		fclose(fp);
		return NULL;
	}
	/*
	 * buf must be zero terminated, so let the last one
	 * for the NULL termination
	 */
	ret = fread(buf, 1, MAX_CMDLINE_LENGTH - 1, fp);

	/*
	 * this is just to drop coverity issue, but
	 * the buffer is already initialized by calloc to zeroes
	 */
	buf[MAX_CMDLINE_LENGTH - 1] = '\0';

	fclose(fp);

	if (ret > 0) {
		parms = string_split(buf, ' ');
		if (!parms)
			goto out;
	}
out:
	free(buf);
	return parms;
}

static char *get_root_from_cmdline(void)
{
	char **parms = NULL;
	char *root = NULL;

	parms = parse_linux_cmdline();
	if (parms) {
		int nparms = count_string_array((const char **)parms);
		for (unsigned int index = 0; index < nparms; index++) {
			if (!strncmp(parms[index], "root=", strlen("root="))) {
				const char *value = parms[index] + strlen("root=");
				root = getroot_abs_path(strdup(value));
				if (!root) {
					root = strdup(value);
				}
				break;
			}
		}
		free_string_array(parms);
	}
	return root;
}

char *get_root_device(void)
{
	char *root = NULL;

	root = get_root_from_partitions();
	if (!root)
		root = get_root_from_mountinfo();
	if (!root)
		root = get_root_from_cmdline();

	return root;
}

int read_lines_notify(int fd, char *buf, int buf_size, int *buf_offset,
		      LOGLEVEL level)
{
	int n;
	int offset;
	int print_last = 0;

	if (!buf || !buf_offset || buf_size < 2 ||
	    *buf_offset < 0 || *buf_offset >= buf_size - 1)
		return -EINVAL;
	offset = *buf_offset;
	n = read(fd, &buf[offset], buf_size - offset - 1);
	if (n <= 0)
		return n < 0 ? -errno : 0;

	/* replace zeroes with @ signs */
	for (unsigned int index = 0; index < n; index++) {
		if (!buf[offset+index])
			buf[offset+index] = '@';
	}

	n += offset;
	buf[n] = '\0';

	/*
	 * Only print the last line of the split array if it represents a
	 * full line, as string_split (strtok) makes it impossible to tell
	 * afterwards if the buffer ended with separator.
	 */
	if (buf[n-1] == '\n') {
		print_last = 1;
	}

	char **lines = string_split(buf, '\n');
	if (!lines)
		return -errno;
	int nlines = count_string_array((const char **)lines);
	/*
	 * If the buffer is full and there is only one line,
	 * print it anyway.
	 */
	if (n >= buf_size - 1 && nlines == 1)
		print_last = 1;

	/* copy leftover data for next call */
	if (!print_last) {
		int left = snprintf(buf, buf_size, "%s", lines[nlines-1]);
		*buf_offset = left;
		nlines--;
		n -= left;
	} else { /* no need to copy, reuse all buffer */
		*buf_offset = 0;
	}

	for (unsigned int index = 0; index < nlines; index++) {
		RECOVERY_STATUS status = level == ERRORLEVEL ? FAILURE : RUN;
		swupdate_notify(status, "%s", level, lines[index]);
	}

	free_string_array(lines);

	return n;
}

long long get_output_size(struct img_type *img, bool strict)
{
	char *output_size_str = NULL;
	long long bytes = img->size;

	if (img->compressed) {
		output_size_str = dict_get_value(&img->properties, "decompressed-size");
		if (!output_size_str) {
			if (!strict)
				return bytes;

			ERROR("image is compressed but 'decompressed-size' property was not found");
			return -ENOENT;
		}

		bytes = ustrtoull(output_size_str, NULL, 0);
		if (errno || bytes <= 0) {
			ERROR("decompressed-size argument %s: ustrtoull failed",
			      output_size_str);
			return -1;
		}

		TRACE("Image is compressed, decompressed size %lld bytes", bytes);

	} else if (img->is_encrypted) {
		output_size_str = dict_get_value(&img->properties, "decrypted-size");
		if (!output_size_str) {
			if (!strict)
				return bytes;
			ERROR("image is encrypted but 'decrypted-size' property was not found");
			return -ENOENT;
		}

		bytes = ustrtoull(output_size_str, NULL, 0);
		if (errno || bytes <= 0) {
			ERROR("decrypted-size argument %s: ustrtoull failed",
			      output_size_str);
			return -1;
		}

		TRACE("Image is crypted, decrypted size %lld bytes", bytes);
	}

	return bytes;
}

bool check_free_space(int fd, long long size, const char *fname)
{
	/* Linux statvfs counts blocks in f_frsize units, while FreeBSD
	 * statfs uses f_bsize. The remaining fields have the same names.
	 */
#if defined(__FreeBSD__)
#define statvfs statfs
#define fstatvfs fstatfs
#endif
	struct statvfs statvfs;
	unsigned long long free_space;

	if (fstatvfs(fd, &statvfs)) {
		ERROR("Statfs failed on %s, skipping free space check", fname);
		return true;
	}
	free_space = geteuid() == 0 ? statvfs.f_bfree : statvfs.f_bavail;
#if defined(__FreeBSD__)
	free_space *= statvfs.f_bsize;
#else
	free_space *= statvfs.f_frsize ? statvfs.f_frsize : statvfs.f_bsize;
#endif

	if (free_space < size) {
		ERROR("Not enough free space to extract %s (needed %llu, got %llu)",
		       fname, size, free_space);
		return false;
	}

	return true;
}

bool img_check_free_space(struct img_type *img, int fd)
{
	long long size;

	size = get_output_size(img, false);

	if (size < 0) {
		errno = EINVAL;
		return false;
	}
	if (size == 0)
		/* An empty image requires no output space. */
		return true;

	if (!check_free_space(fd, size, img->fname)) {
		errno = ENOSPC;
		return false;
	}
	return true;
}

bool check_same_file(int fd1, int fd2) {
    struct stat stat1, stat2;
    if(fstat(fd1, &stat1) < 0) return false;
    if(fstat(fd2, &stat2) < 0) return false;
    return (stat1.st_dev == stat2.st_dev) && (stat1.st_ino == stat2.st_ino);
}

/*
 * A file name from the SWU must stay below the directory it is
 * extracted to: no absolute path and no ".." component, also not
 * at the end ("foo/..")
 */
bool is_filename_valid (const char *file_name)
{
	const char *p;

	if (file_name == NULL || file_name[0] == '/')
		return false;

	for (p = file_name; *p; ) {
		size_t len = strcspn(p, "/");

		if (len == 2 && p[0] == '.' && p[1] == '.')
			return false;
		p += len;
		if (*p == '/')
			p++;
	}

	return true;
}
#define ENUM_STRING(x)        [x] = #x
const char *get_status_string(unsigned int status)
{
	static const char * const str[] = {
		ENUM_STRING(IDLE),
		ENUM_STRING(START),
		ENUM_STRING(RUN),
		ENUM_STRING(SUCCESS),
		ENUM_STRING(FAILURE),
		ENUM_STRING(DOWNLOAD),
		ENUM_STRING(DONE),
		ENUM_STRING(SUBPROCESS),
	};

	if (status >= ARRAY_SIZE(str))
		return "UNKNOWN";

	return str[status];
}

#define ENUM_SOURCE_STRING(x) [SOURCE_##x] = #x
const char *get_source_string(unsigned int source)
{
	static const char * const str[] = {
		ENUM_SOURCE_STRING(UNKNOWN),
		ENUM_SOURCE_STRING(WEBSERVER),
		ENUM_SOURCE_STRING(SURICATTA),
		ENUM_SOURCE_STRING(DOWNLOADER),
		ENUM_SOURCE_STRING(LOCAL),
	};

	if (source >= ARRAY_SIZE(str))
		return "UNKNOWN";

	return str[source];
}

int level_to_rfc_5424(int level)
{
	switch (level) {
		case ERRORLEVEL:
			return 3;
		case WARNLEVEL:
			return 4;
		case INFOLEVEL:
			return 6;
		case TRACELEVEL:
		case DEBUGLEVEL:
		default:
			return 7;
	}
}
