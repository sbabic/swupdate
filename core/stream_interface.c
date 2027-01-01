/*
 * (C) Copyright 2013-2023
 * Stefano Babic <stefano.babic@swupdate.org>
 *
 * SPDX-License-Identifier:     GPL-2.0-only
 */

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <unistd.h>
#include <string.h>
#include <getopt.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <ctype.h>
#include <fcntl.h>
#include <dirent.h>
#include <libgen.h>
#include <sys/select.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <pthread.h>
#include "cpiohdr.h"

#include "bsdqueue.h"
#include "swupdate.h"
#include "util.h"
#include "handler.h"
#ifdef CONFIG_MTD
#include "flash.h"
#endif
#include "parsers.h"
#include "network_ipc.h"
#include "network_interface.h"
#include "installer.h"
#include "installer_priv.h"
#include "progress.h"
#include "pctl.h"
#include "state.h"
#include "bootloader.h"
#include "hw-compatibility.h"
#include "swupdate_crypto.h"

#define BUFF_SIZE	 4096
#define PERCENT_LB_INDEX	4

enum {
	STREAM_WAIT_DESCRIPTION,
	STREAM_WAIT_SIGNATURE,
	STREAM_DATA,
	STREAM_END
};

static pthread_t network_thread_id;

static bool check_reboot_enabled(struct swupdate_cfg *sw) {
	if (sw->reboot_enabled != REBOOT_UNSET)
		return sw->reboot_enabled == REBOOT_ENABLED;
	struct swupdate_type_cfg *typecfg = sw->update_type;
	if (typecfg->reboot_enabled != REBOOT_UNSET)
		return typecfg->reboot_enabled == REBOOT_ENABLED;

	return true;
}

/*
 * NOTE: these sync vars are _not_ static, they are _shared_ between the
 * installer, the display thread and the network thread
 *
 * 'mutex' protects the 'inst' installer data, the 'cond' variable as
 * well as the 'inst.mnu_main' close request; 'cond' signals the
 * reception of an install request
 *
 */
bool stream_wkup = false;
pthread_mutex_t stream_mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t stream_cond = PTHREAD_COND_INITIALIZER;

static struct installer inst;

#ifdef CONFIG_SIGNED_IMAGES
#define SW_DESCRIPTION_SIGNATURE SW_DESCRIPTION_FILENAME ".sig"
#define ADDITIONAL_SIGNATURE_MAX_SIZE (1024 * 1024)
#endif

static int extract_entry(int fd, const char *fname, const char *destination,
			 uint64_t *poffs, bool encrypted, int max_size, bool numbered)
{
	char output_file[MAX_IMAGE_FNAME];
	struct filehdr fdh;
	int fdout = -1;
	uint32_t checksum;
	const char* TMPDIR = get_tmpdir();
	cipher_t cipher = AES_CBC;
	int ret = -1;

#ifdef CONFIG_ASYM_ENCRYPTED_SW_DESCRIPTION
	const char *cryptolib = get_cryptolib();
	cipher = CMS;
	if (encrypted)
		set_cryptolib("opensslCMS");
#endif

	if (extract_cpio_header(fd, &fdh, poffs)) {
		goto err;
	}
	if (strcmp(fdh.filename, fname)) {
		if (numbered)
			ERROR("Expected CPIO entry %s, found %s", fname, fdh.filename);
		else
			TRACE("description file name not the first of the list: %s instead of %s",
			      fdh.filename, fname);
		goto err;
	}
	if (destination && snprintf(output_file, sizeof(output_file), "%s%s", TMPDIR,
				    destination) >= (int)sizeof(output_file)) {
		ERROR("Path too long: %s%s", TMPDIR, destination);
		goto err;
	}
	if (max_size && fdh.size >= max_size) {
		ERROR("%s size (%" PRIu64 ") exceeds configured max of %d, aborting",
			fdh.filename, fdh.size, max_size);
		goto err;
	}
	if (!is_filename_valid(fdh.filename)) {
		ERROR("%s is an invalid filename, aborting", fdh.filename);
		goto err;
	}

	TRACE("Found file");
	TRACE("\tfilename %s", fdh.filename);
	TRACE("\tsize %" PRIu64, fdh.size);

	if (destination) {
		fdout = openfileoutput(output_file);
		if (fdout < 0)
			goto err;
	}

	struct swupdate_copy copy = {
		.fdin = fd,
		.out = &fdout,
		.nbytes = fdh.size,
		.offs = poffs,
		.checksum = &checksum,
		.encrypted = encrypted,
		.cipher = cipher,
		.skip_file = !destination,
	};
	if (copyfile(&copy) < 0) {
		goto err;
	}
	if (!swupdate_verify_chksum(checksum, &fdh)) {
		goto err;
	}
	ret = 0;
err:
#ifdef CONFIG_ASYM_ENCRYPTED_SW_DESCRIPTION
	if (encrypted)
		set_cryptolib(cryptolib);
#endif
	if (fdout >= 0)
		close(fdout);
	return ret;
}

static int extract_file_to_tmp(int fd, const char *fname, uint64_t *poffs,
			       bool encrypted, int max_size)
{
	return extract_entry(fd, fname, fname, poffs, encrypted, max_size, false);
}

#ifdef CONFIG_SIGNED_IMAGES
static int additional_signature_max_size(const struct swupdate_cfg *software)
{
	return software->swdesc_max_size > 0 ?
	       min(software->swdesc_max_size, ADDITIONAL_SIGNATURE_MAX_SIZE) :
	       ADDITIONAL_SIGNATURE_MAX_SIZE;
}

static int extract_signature(int fd, uint64_t *offset, const struct swupdate_cfg *software)
{
	char name[sizeof(SW_DESCRIPTION_SIGNATURE PREPROCVALUE(SWUPDATE_MAX_SIGNATURE_INDEX))];

	if (!software->signature_index)
		return extract_file_to_tmp(fd, SW_DESCRIPTION_SIGNATURE, offset, false,
					   software->swdesc_max_size);

	if (extract_entry(fd, SW_DESCRIPTION_SIGNATURE, NULL, offset, false,
			  additional_signature_max_size(software), true) < 0)
		return -1;

	for (int i = 1; i <= SWUPDATE_MAX_SIGNATURE_INDEX && i <= software->signature_index; i++) {
		const char *destination = i == software->signature_index ?
					  SW_DESCRIPTION_SIGNATURE : NULL;
		snprintf(name, sizeof(name), "%s%d", SW_DESCRIPTION_SIGNATURE, i);
		if (extract_entry(fd, name, destination, offset, false,
				  additional_signature_max_size(software), true) < 0)
			return -1;
	}
	return 0;
}

static bool is_signature_entry(const char *name)
{
	const size_t len = sizeof(SW_DESCRIPTION_SIGNATURE) - 1;

	return !strncmp(name, SW_DESCRIPTION_SIGNATURE, len) &&
		name[len + strspn(name + len, "0123456789")] == '\0';
}

static int check_signature_entry(const struct filehdr *hdr, int *next,
				 const struct swupdate_cfg *software)
{
	char name[sizeof(SW_DESCRIPTION_SIGNATURE PREPROCVALUE(SWUPDATE_MAX_SIGNATURE_INDEX))];
	unsigned int index = *next;

	if (!is_signature_entry(hdr->filename))
		return 0;

	if (index <= SWUPDATE_MAX_SIGNATURE_INDEX) {
		snprintf(name, sizeof(name), "%s%u", SW_DESCRIPTION_SIGNATURE, index);
		if (!strcmp(name, hdr->filename) &&
		    hdr->size < additional_signature_max_size(software)) {
			++*next;
			return 1;
		}
	}
	ERROR("Unexpected or oversized signature entry: %s", hdr->filename);
	return -EINVAL;
}

static int skip_signature(int fd, struct filehdr *hdr, uint64_t *offset)
{
	uint32_t checksum;
	struct swupdate_copy copy = {
		.fdin = fd,
		.nbytes = hdr->size,
		.offs = offset,
		.checksum = &checksum,
		.skip_file = true,
	};

	if (copyfile(&copy) < 0 || !swupdate_verify_chksum(checksum, hdr))
		return -EINVAL;
	return 0;
}

static int finish_signature_group(int fd, struct filehdr *hdr, uint64_t *offset,
				  const struct swupdate_cfg *software)
{
	int next = software->signature_index + 1;

	while (!extract_cpio_header(fd, hdr, offset)) {
		int ret = check_signature_entry(hdr, &next, software);

		if (ret <= 0)
			return ret;
		if (skip_signature(fd, hdr, offset) < 0)
			return -EINVAL;
	}
	ERROR("Cannot read CPIO header after signature entries");
	return -EINVAL;
}
#endif

static bool update_transaction_state(struct swupdate_cfg *software, update_state_t newstate)
{
	if (!software->parms.dry_run && software->bootloader_transaction_marker) {
		if (newstate == STATE_INSTALLED)
			bootloader_env_unset(BOOTVAR_TRANSACTION);
		else
			bootloader_env_set(BOOTVAR_TRANSACTION, get_state_string(newstate));
	}
	if (!software->parms.dry_run
	    && software->bootloader_state_marker
	    && save_state(newstate) != SERVER_OK) {
		WARN("Cannot persistently store %s update state.", get_state_string(newstate));
		return false;
	}
	return true;
}

static int extract_files(int fd, struct swupdate_cfg *software)
{
	bool have_header = false;
	int status = STREAM_WAIT_DESCRIPTION;
	uint64_t offset;
	struct filehdr fdh;
	swupdate_file_t skip;
	uint32_t checksum;
	int fdout;
	struct img_type *img, *part;
	char output_file[MAX_IMAGE_FNAME];
	const char* TMPDIR = get_tmpdir();
	bool installed_directly = false;
	bool encrypted_sw_desc = false;

#ifdef CONFIG_ENCRYPTED_SW_DESCRIPTION
	encrypted_sw_desc = true;
#endif

	/* preset the info about the install parts */

	offset = 0;

#ifdef CONFIG_UBIVOL
	mtd_init();
	ubi_init();
#endif

	for (;;) {
		switch (status) {
		/* Waiting for the first Header */
		case STREAM_WAIT_DESCRIPTION:
			if (extract_file_to_tmp(fd, SW_DESCRIPTION_FILENAME, &offset,
						encrypted_sw_desc, software->swdesc_max_size) < 0 )
				return -1;

			status = STREAM_WAIT_SIGNATURE;
			break;

		case STREAM_WAIT_SIGNATURE:
#ifdef CONFIG_SIGNED_IMAGES
			if (extract_signature(fd, &offset, software) < 0)
				return -1;
			if (software->signature_index) {
				if (finish_signature_group(fd, &fdh, &offset, software) < 0)
					return -1;
				have_header = true;
			}
#endif
			snprintf(output_file, sizeof(output_file), "%s%s", TMPDIR, SW_DESCRIPTION_FILENAME);
			if (parse(software, output_file)) {
				ERROR("Compatible SW not found");
				return -1;
			}

			if (check_hw_compatibility(&software->hw, &software->hardware)) {
				ERROR("SW not compatible with hardware");
				return -1;
			}
			if (preupdatecmd(software)) {
				return -1;
			}
			status = STREAM_DATA;
			break;

		case STREAM_DATA:
			if (!have_header && extract_cpio_header(fd, &fdh, &offset)) {
				ERROR("CPIO HEADER");
				return -1;
			}
			have_header = false;
#ifdef CONFIG_SIGNED_IMAGES
			if (software->signature_index && is_signature_entry(fdh.filename)) {
				ERROR("Misplaced signature entry: %s", fdh.filename);
				return -1;
			}
#endif
			if (strcmp("TRAILER!!!", fdh.filename) == 0) {
 				/*
			 	 * Keep reading the cpio padding, if any, up
				 * to 512 bytes from the socket until the
				 * client stops writing
			 	 */
				extract_padding(fd);
				status = STREAM_END;
				break;
			}

			struct imglist *list[] = {&software->images,
						  &software->scripts};

			for (unsigned int i = 0; i < ARRAY_SIZE(list); i++) {
				int ret = check_if_required(list[i], &fdh,
						get_tmpdir(),
						&img);

				if (ret < 0) {
					ERROR("%s does not match sw-description, aborting",
						fdh.filename);
					return -1;
				}
				skip = (swupdate_file_t)ret;
				if (skip != SKIP_FILE)
					break;
			}
			if (!is_filename_valid(fdh.filename)) {
				ERROR("%s is an invalid filename, aborting", fdh.filename);
				return -1;
			}

			TRACE("Found file");
			TRACE("\tfilename %s", fdh.filename);
			TRACE("\tsize %" PRIu64 " %s", fdh.size,
				(skip == SKIP_FILE ? "Not required: skipping" : "required"));

			fdout = -1;
			offset = 0;

			struct swupdate_copy copy = {
				.fdin = fd,
				.out = &fdout,
				.nbytes = fdh.size,
				.offs = &offset,
				.checksum = &checksum,
			};
			/*
			 * If images are not streamed directly into the target
			 * copy them into TMPDIR to check if it is all ok
			 */
			switch (skip) {
			case COPY_FILE:
				fdout = openfileoutput(img->extract_file);
				if (fdout < 0)
					return -1;
				/*
				 * The file is copied as it is in the SWU, still
				 * compressed or encrypted: check the space for
				 * that, not for its decompressed-size.
				 */
				if (!check_free_space(fdout, fdh.size, img->fname)) {
					close(fdout);
					return -1;
				}
				copy.hash = img->sha256;
				if (copyfile(&copy) < 0) {
					close(fdout);
					return -1;
				}
				if (!swupdate_verify_chksum(checksum, &fdh)) {
					close(fdout);
					return -1;
				}
				close(fdout);
				break;

			case SKIP_FILE:
				copy.skip_file = 1;
				if (copyfile(&copy) < 0) {
					return -1;
				}
				if (!swupdate_verify_chksum(checksum, &fdh)) {
					return -1;
				}
				break;
			case INSTALL_FROM_STREAM:
				TRACE("Installing STREAM %s, %lld bytes", img->fname, img->size);

				/*
				 * If this is the first image to be directly installed, set transaction flag
				 * to on to be checked if a power-off happens. Be sure to set the flag
				 * just once
				 */
				if (!installed_directly) {
					update_transaction_state(software, STATE_IN_PROGRESS);
					installed_directly = true;
				}

				/*
				 * If we are streaming data to store in a UBI volume, make
				 * sure that the UBI partitions are adjusted beforehand
				 */
				LIST_FOREACH(part, &software->images, next) {
					if (!part->install_directly && part->is_partitioner) {
						TRACE("Need to adjust partition %s before streaming %s",
							part->volname, img->fname);
						if (install_single_image(part, software->parms.dry_run)) {
							ERROR("Error adjusting partition %s", part->volname);
							return -1;
						}
						/* Avoid trying to adjust again later */
						part->install_directly = true;
					}
				}
				img->fdin = fd;
				if (install_single_image(img, software->parms.dry_run)) {
					ERROR("Error streaming %s", img->fname);
					return -1;
				}

				update_installed_image_version(&software->installed_sw_list, img);

				TRACE("END INSTALLING STREAMING");
				break;
			}

			break;

		case STREAM_END:

			/*
			 * Check if all required files were provided
			 * Update of a single file is not possible.
			 */

			LIST_FOREACH(img, &software->images, next) {
				if (  img->skip)
					continue;
				if (! img->fname[0])
					continue;
				if (! img->provided) {
					ERROR("Required image file %s missing...aborting !",
						img->fname);
					return -1;
				}
			}
			return 0;
		default:
			return -1;
		}
	}
}

static int cpfiles(int fdin, int fdout, size_t max)
{
	char *buf;
	const int bufsize = 16 * 1024;
	int ret, len;
	size_t maxread;
	bool cpyall = (max == 0);

	buf = (char *)malloc(bufsize);
	if (!buf)
		return -ENOMEM;

	for (;;) {
		/*
		 * No limit set - copy the whole file
		 * Set max to be always not zero
		 */
		if (cpyall)
			max =  2 * bufsize;
		maxread = min(bufsize, max);
		len = read(fdin, buf, maxread);
		if (len < 0) {
			free(buf);
			return -EIO;
		}
		if (len == 0)
			break;
		ret = copy_write(&fdout, buf, len);
		if (ret < 0) {
			free(buf);
			return -EIO;
		}
		max -= len;
		if (max == 0)
			break;
	}

	free(buf);
	return 0;
}


#define SW_TMP_OUTPUT	"swtmp-outputXXXXXXXX"
static int save_stream(int fdin, struct swupdate_cfg *software)
{
	unsigned char *buf;
	int fdout = -1, ret, len;
	int tmpfd = -1;
	char tmpfilename[MAX_IMAGE_FNAME];
	struct filehdr fdh;
	uint64_t tmpsize;
	uint64_t offset;
	char output_file[MAX_IMAGE_FNAME];
	const char* TMPDIR = get_tmpdir();
	bool encrypted_sw_desc = false;
	int files = 1;

#ifdef CONFIG_SIGNED_IMAGES
	files = 2 + software->signature_index;
#endif
#ifdef CONFIG_ENCRYPTED_SW_DESCRIPTION
	encrypted_sw_desc = true;
#endif
	if (fdin < 0)
		return -EINVAL;

	snprintf(tmpfilename, sizeof(tmpfilename), "%s/%s", TMPDIR, SW_TMP_OUTPUT);

	buf = (unsigned char *)malloc(sizeof(struct new_ascii_header));
	if (!buf) {
		ERROR("OOM when saving stream");
		return -ENOMEM;
	}

	/*
	 * Cache the beginning of the SWU to parse
	 * sw-description and check if the output must be
	 * redirected. This allows to define the output file on demand
	 * setting it into sw-description.
	 */
	tmpfd = mkstemp(tmpfilename);
	if (tmpfd < 0) {
		ERROR("Cannot get space for temporary data, error %d", errno);
		ret = -EFAULT;
		goto no_copy_output;
	}

	for (int entry = 0; entry < files; entry++) {
		int max_size = software->swdesc_max_size;
		const char *metadata = SW_DESCRIPTION_FILENAME;

#ifdef CONFIG_SIGNED_IMAGES
		if (software->signature_index && entry > 0) {
			max_size = additional_signature_max_size(software);
			metadata = "SWU signature";
		}
#endif
		len = fill_buffer(fdin, buf, sizeof(struct new_ascii_header));
		if (len <= 0) {
			ERROR("Cannot read CPIO header from stream %d: %s",
			      fdin, len ? strerror(-len) : "Early EOF");
			ret = -EFAULT;
			goto no_copy_output;
		}

		if (get_cpiohdr(buf, &fdh) < 0 || fdh.namesize >= sizeof(fdh.filename)) {
			ERROR("CPIO Header corrupted, cannot be parsed");
			ret = -EINVAL;
			goto no_copy_output;
		}

		ret = copy_write(&tmpfd, buf, len);
		if (ret < 0) {
			ret =  -EIO;
			goto no_copy_output;
		}

		/*
		 * calc remaining bytes of the cpio block
		 */
		tmpsize = sizeof(struct new_ascii_header) + fdh.namesize;
		tmpsize += NPAD_BYTES(tmpsize) + fdh.size;
		tmpsize += NPAD_BYTES(tmpsize);
		tmpsize -= sizeof(struct new_ascii_header);

		/*
		 * This doubles with check in extract_file_to_tmp, but it does not make
		 * sense to check after having copied everything once in tmpfd...
		 */
		if (max_size && fdh.size >= max_size) {
			ERROR("%s size (%" PRIu64 ") exceeds configured max of %d, aborting",
				metadata, fdh.size, max_size);
			ret = -EINVAL;
			goto no_copy_output;
		}
		if ((size_t)tmpsize != tmpsize) {
			ERROR("CPIO entry size (%" PRIu64 ") too large, aborting", fdh.size);
			ret = -EFBIG;
			goto no_copy_output;
		}

		/*
		 * copy the remaining bytes to have a complete cpio block
		 */
		ret = cpfiles(fdin, tmpfd, tmpsize);
		if (ret < 0) {
			ret =  -EIO;
			goto no_copy_output;
		}
	}
	lseek(tmpfd, 0, SEEK_SET);
	offset = 0;

	if (extract_file_to_tmp(tmpfd, SW_DESCRIPTION_FILENAME, &offset,
				encrypted_sw_desc, software->swdesc_max_size) < 0) {
		ERROR("%s cannot be extracted", SW_DESCRIPTION_FILENAME);
		ret = -EINVAL;
		goto no_copy_output;
	}
#ifdef CONFIG_SIGNED_IMAGES
	if (extract_signature(tmpfd, &offset, software) < 0) {
		ERROR("Signature cannot be extracted");
		ret = -EINVAL;
		goto no_copy_output;
	}
#endif
	snprintf(output_file, sizeof(output_file), "%s%s", TMPDIR, SW_DESCRIPTION_FILENAME);
	if (parse(software, output_file)) {
		ERROR("Compatible SW not found");
		ret = -1;
		goto no_copy_output;
	}

	/*
	 * if all is ok, copy the first part of SWU (stored in tmp file)
	 * into the output
	 */
	lseek(tmpfd, 0, SEEK_SET);

	fdout = openfileoutput(software->output);
	/*
	 * Try to create the directory if file cannot be opened
	 */
	if (fdout < 0) {
		ret = -1;
		if (mkpath(dirname(strdupa(software->output)), 0755))
			goto no_copy_output;
		fdout = openfileoutput(software->output);
		if (fdout < 0)
			goto no_copy_output;
	}

	ret = cpfiles(tmpfd, fdout, 0);
	if (ret < 0)
		goto no_copy_output;

	ret = cpfiles(fdin, fdout, 0);
	if (ret < 0)
		goto no_copy_output;

	ret = 0;

no_copy_output:
	free(buf);
	if (fdout >= 0)
		close(fdout);
	if (tmpfd >= 0) {
		close(tmpfd);
		unlink(tmpfilename);
	}

	cleanup_files(software);

	return ret;
}

static void unlock_mutex(void *mutex)
{
	pthread_mutex_unlock((pthread_mutex_t *)mutex);
}

void *network_initializer(void *data)
{
	int ret;
	struct swupdate_cfg *software = data;
	struct swupdate_request *req;
	struct swupdate_parms parms;
	bool do_reboot = true;

	/*
	 * The thread is cancelled on SIGTERM. It must not be cancelled
	 * while it holds a lock (notify(), progress, stream_mutex) or
	 * during an installation: it can be cancelled only when it
	 * waits for a request.
	 */
	pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL);

	/* No installation in progress */
	memset(&inst, 0, sizeof(inst));
	inst.fd = -1;
	inst.status = IDLE;
	inst.software = software;

	/* fork off the local dialogs and network service */
	network_thread_id = start_thread(network_thread, &inst);

	TRACE("Main loop daemon");
	thread_ready();
	/* handle installation requests (from either source) */
	while (1) {
		ret = 0;
		do_reboot = true;

		/*
		 * wait for someone to issue an install request.
		 * This is the only cancellation point of the thread:
		 * a pending cancellation request is acted upon here.
		 */
		pthread_mutex_lock(&stream_mutex);
		pthread_cleanup_push(unlock_mutex, &stream_mutex);
		pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, NULL);
		pthread_testcancel();
		while (stream_wkup != true) {
			pthread_cond_wait(&stream_cond, &stream_mutex);
		}
		pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL);
		pthread_cleanup_pop(0);
		stream_wkup = false;
		inst.status = RUN;
		pthread_mutex_unlock(&stream_mutex);
		notify(START, RECOVERY_NO_ERROR, INFOLEVEL, "Software Update started !");
		TRACE("Software update started");

		/* Preserve request defaults before preparation can fail. */
		req = &inst.req;
		parms = software->parms;

		/* Create directories for scripts/datadst */
		if (swupdate_remove_directory(SCRIPTS_DIR_SUFFIX) || swupdate_remove_directory(DATADST_DIR_SUFFIX)) {
			ERROR("Previous dirs cannot be removed, aborting installation");
			ret = -EIO;
			goto out;
		}
		swupdate_create_directory(SCRIPTS_DIR_SUFFIX);
		swupdate_create_directory(DATADST_DIR_SUFFIX);

		/*
		 * Check if the dry run flag is overwritten
		 */
		switch (req->dry_run){
		case RUN_DRYRUN:
			software->parms.dry_run = true;
			break;
		case RUN_INSTALL:
			software->parms.dry_run = false;
			break;
		case RUN_DEFAULT:
			break;
		}

		/*
		 * Find the selection to be installed
		 */
		if ((strnlen(req->software_set, sizeof(req->software_set)) > 0) &&
				(strnlen(req->running_mode, sizeof(req->running_mode)) > 0)) {
			strlcpy(software->parms.software_set, req->software_set, sizeof(software->parms.software_set) - 1);
			strlcpy(software->parms.running_mode, req->running_mode, sizeof(software->parms.running_mode) - 1);
		}

		/*
		 * Check if the stream should be saved
		 */
		if (!req->disable_store_swu  && strlen(software->output)) {
			ret = save_stream(inst.fd, software);
			if (ret < 0) {
				notify(FAILURE, RECOVERY_ERROR, ERRORLEVEL,
					"Error saving stream, not installing ...");
			}

			/*
			 * now replace the file descriptor with
			 * the saved file
			 */
			if (!(inst.fd < 0))
				close(inst.fd);
			inst.fd = open(software->output, O_RDONLY,  S_IRUSR);
			if (inst.fd < 0) {
				ERROR("%s cannot be opened", software->output);
				ret = -ENODEV;
			}
		}

		if (!ret) {
#ifdef CONFIG_MTD
			mtd_cleanup();
			scan_mtd_devices();
#endif
			/*
		 	 * extract the meta data and relevant parts
		 	 * (flash images) from the install image
		 	 */
			ret = extract_files(inst.fd, software);
		}
out:
		if (!(inst.fd < 0)) {
			close(inst.fd);
			inst.fd = -1;
		}

		if (!software->parms.dry_run && is_bootloader(BOOTLOADER_EBG)) {
			if (!software->bootloader_transaction_marker) {
				/*
				 * EFI Boot Guard's "in_progress" environment variable
				 * has special semantics hard-coded, hence the
				 * bootloader transaction marker cannot be disabled.
				 */
				TRACE("Note: Setting EFI Boot Guard's 'in_progress' "
				      "environment variable cannot be disabled.");
			}
			if (!software->bootloader_state_marker) {
				/*
				 * With a disabled update state marker, there's no
				 * transaction auto-commit via
				 *   save_state(STATE_INSTALLED)
				 * which effectively calls
				 *   bootloader_env_set(STATE_KEY, STATE_INSTALLED).
				 * Hence, manually calling save_state(STATE_INSTALLED)
				 * or equivalent is required to commit the transaction.
				 * This can be useful to, e.g., terminate the transaction
				 * from an according progress interface client or an
				 * SWUpdate suricatta module after it has received an
				 * update activation request from the remote server.
				 */
				TRACE("Note: EFI Boot Guard environment transaction "
				      "will not be auto-committed.");
			}
			if (!software->bootloader_transaction_marker &&
			    !software->bootloader_state_marker) {
				WARN("EFI Boot Guard environment modifications will "
				     "not be persisted.");
			}
		}

		/* do carry out the installation (flash programming) */
		if (ret == 0) {
			TRACE("Valid image found: copying to FLASH");

			/*
			 * If an image is loaded, the install
			 * must be successful. Set we have
			 * initiated an update
			 */
			update_transaction_state(software, STATE_IN_PROGRESS);

			notify(RUN, RECOVERY_NO_ERROR, INFOLEVEL, "Installation in progress");

			/*
			 * if this update is signalled to be without reboot (On the Fly),
			 * send a notification via progress for processes responsible for booting
			 */
			do_reboot = check_reboot_enabled(software);
			if (!do_reboot) {
				swupdate_progress_info(RUN, CAUSE_REBOOT_MODE , "{ \"reboot-mode\" : \"no-reboot\"}");
			}

			if (software->parms.dry_run) {
				swupdate_progress_info(RUN, CAUSE_DRY_RUN_MODE , "{ \"dry-run\" : true }");
			}

			ret = install_images(software);
			if (ret != 0) {
				update_transaction_state(software, STATE_FAILED);
				notify(FAILURE, RECOVERY_ERROR, ERRORLEVEL, "Installation failed !");
				inst.last_install = FAILURE;

				/*
				 * Try to run all POSTFAILURE scripts,
				 * their result does not change the state that remains FAILURE
				 * Goal is to restore to the state before update was started
				 * if this is needed. This is a best case attempt, ERRORs
				 * are just logged.
				 */
				if (!software->parms.dry_run) {
					if (run_prepost_scripts(&software->scripts, POSTFAILURE)) {
						WARN("execute POST FAILURE scripts return error, ignoring..");
					}
				}
			} else {
				/*
				 * Clear the recovery variable to indicate to bootloader
				 * that it is not required to start recovery again
				 */
				if (!update_transaction_state(software, STATE_INSTALLED)) {
					ERROR("Cannot persistently store INSTALLED update state.");
					notify(FAILURE, RECOVERY_ERROR, ERRORLEVEL, "Installation failed !");
					inst.last_install = FAILURE;
				} else {
					notify(SUCCESS, RECOVERY_NO_ERROR, INFOLEVEL, "SWUPDATE successful !");
					inst.last_install = SUCCESS;
				}
			}
		} else {
			inst.last_install = FAILURE;
			notify(FAILURE, RECOVERY_ERROR, ERRORLEVEL, "Error happened. Not installing ...");
		}

		swupdate_progress_end(inst.last_install);

		/*
		 * Reload default values for update
		 */
		software->parms = parms;

		/* release temp files we may have created */
		cleanup_files(software);

#ifndef CONFIG_NOCLEANUP
		swupdate_remove_directory(SCRIPTS_DIR_SUFFIX);
		swupdate_remove_directory(DATADST_DIR_SUFFIX);
#endif

		/*
		 * Last step, if no restart is required,
		 * SWUpdate can send automatically the feedback.
		 * They are running on separate processes and should first
		 * know that the update is completed.
		 * It seems safe enough to wait uncoditionally for some
		 * time, enough to let all SWUpdate's processes to be scheduled,
		 * before sending the IPC message
		 */
		if (req->source == SOURCE_SURICATTA &&
		    /*simple check without JSON */ strstr(req->info, "hawkbit") &&
		    !do_reboot) {
			ipc_message msg;
			size_t size = sizeof(msg.data.procmsg.buf);
			char *buf = msg.data.procmsg.buf;
			memset(&msg, 0, sizeof(msg));
			msg.magic = IPC_MAGIC;
			msg.data.procmsg.source = SOURCE_SURICATTA;
			msg.data.procmsg.cmd = CMD_ACTIVATION;
			msg.type = SWUPDATE_SUBPROCESS;
			snprintf(buf, size, "{ \"status\" : \"%s\", \"finished\" : \"%s\" ,\"execution\" : \"%s\" ,\"details\" : [ ]}",
				"1",
				inst.last_install == SUCCESS ? "success" : "failure",
				"closed"
				 );
			sleep(2);
			TRACE("SEND CONCLUSION TO HAWKBIT");
			ipc_send_cmd(&msg);
		}

		pthread_mutex_lock(&stream_mutex);
		inst.status = IDLE;
		inst.req.source = SOURCE_UNKNOWN;
		pthread_mutex_unlock(&stream_mutex);
		TRACE("Main thread sleep again !");
		notify(IDLE, RECOVERY_NO_ERROR, INFOLEVEL, "Waiting for requests...");
	}

	pthread_exit((void *)0);
}

/*
 * Accessors to get information about an update, they are the interface
 * to the "inst" structure.
 */

void get_install_swset(char *buf, size_t len)
{

	if (!buf)
		return;

	strncpy(buf, inst.software->parms.software_set, len - 1);

}

void get_install_running_mode(char *buf, size_t len)
{

	if (!buf)
		return;

	strncpy(buf, inst.software->parms.running_mode, len - 1);
}

/*
 * Retrieve additional info sent by the source
 * The data is not locked because it is retrieve
 * at different times
 */
int get_install_info(char *buf, size_t len)
{
	if (!len)
		return 0;

	len = min(len - 1, strlen(inst.req.info));
	memcpy(buf, inst.req.info, len);
	buf[len] = '\0';

	return len;
}

bool is_dryrun_install(void)
{
	return inst.software->parms.dry_run;
}

sourcetype get_install_source(void)
{
	return inst.req.source;
}

int set_version_range(const char *update_type, const char *minversion,
		const char *maxversion, const char *current)
{
	struct swupdate_type_cfg *typecfg;
	typecfg = swupdate_find_update_type(&inst.software->swupdate_types,
					    update_type && strnlen(update_type, SWUPDATE_GENERAL_STRING_SIZE) ?
					    update_type : "default");

	if (!typecfg) {
		ERROR("Configuration setup for Update Type not found");
		return -EINVAL;
	}

	if (minversion && strnlen(minversion, SWUPDATE_GENERAL_STRING_SIZE)) {
		strlcpy(typecfg->minimum_version, minversion,
			sizeof(typecfg->minimum_version));
		typecfg->no_downgrading = true;
	}
	if (maxversion && strnlen(maxversion, SWUPDATE_GENERAL_STRING_SIZE)) {
		strlcpy(typecfg->maximum_version, maxversion,
			sizeof(typecfg->maximum_version));
		typecfg->check_max_version = true;
	}
	if (current && strnlen(current, SWUPDATE_GENERAL_STRING_SIZE)) {
		strlcpy(typecfg->current_version, current,
			sizeof(typecfg->current_version));
		typecfg->no_reinstalling = true;
	}

	return 0;
}
