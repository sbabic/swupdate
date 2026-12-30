// SPDX-License-Identifier: GPL-2.0-or-later

/*
 * Author: Christian Storm
 * Copyright (C) 2017, Siemens AG
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 2 of
 * the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc.
 */

#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>
#include <util.h>
#include <swupdate_crypto.h>

#define EVP_MAX_BLOCK_LENGTH (16)

struct cryptdata {
	unsigned char *key;
	unsigned char *iv;
	unsigned char *crypttext;
	cipher_t cipher;
};

static void hex2bin(unsigned char *dest, const unsigned char *source)
{
	unsigned int val;
	for (unsigned int i = 0; i < strlen((const char *)source); i += 2) {
		val = from_ascii((const char *)&source[i], 2, LG_16);
		dest[i / 2] = val;
	}
}

static void do_crypt(struct cryptdata *crypt, char keylen, unsigned char *CRYPTTEXT, unsigned char *PLAINTEXT)
{
	int len;
	void *dcrypt = swupdate_DECRYPT_init(crypt->key, keylen, crypt->iv, crypt->cipher);
	assert_non_null(dcrypt);

	unsigned char *buffer = calloc(1, strlen((const char *)CRYPTTEXT) + EVP_MAX_BLOCK_LENGTH);
	int ret = swupdate_DECRYPT_update(dcrypt, buffer, &len, crypt->crypttext, strlen((const char *)CRYPTTEXT) / 2);
	assert_true(ret >= 0);
	assert_true(len == 0);

	ret = swupdate_DECRYPT_final(dcrypt, buffer, &len);
	assert_true(ret == 0);
	assert_true(len == (int)strlen((const char *)PLAINTEXT));
	assert_true(strncmp((const char *)buffer, (const char *)PLAINTEXT, len) == 0);
	swupdate_DECRYPT_cleanup(dcrypt);
	free(buffer);
}

static void test_crypt_128(void **state)
{
	(void)state;

	unsigned char KEY[] = "E5E9FA1BA31ECD1AE84F75CAAA474FB2";
	unsigned char IV[] = "E93DA465B309C53FEC5FF93C9637DA58";
	unsigned char CRYPTTEXT[] = "a68148be39f9c60175ccc31c19ab92e7";
	unsigned char PLAINTEXT[] = "CRYPTTEST";

	struct cryptdata crypt;
	hex2bin((crypt.key = calloc(1, strlen((const char *)KEY))), KEY);
	hex2bin((crypt.iv = calloc(1, strlen((const char *)IV))), IV);
	hex2bin((crypt.crypttext = calloc(1, strlen((const char *)CRYPTTEXT))), CRYPTTEXT);
	crypt.cipher = AES_CBC_128;

	do_crypt(&crypt, 16, &CRYPTTEXT[0], &PLAINTEXT[0]);

	free(crypt.key);
	free(crypt.iv);
	free(crypt.crypttext);
}

static void test_crypt_192(void **state)
{
	(void)state;

	unsigned char KEY[] = "F8A4B2D01A4A28C39E50D789C5B3CC386E56B63F16A7211A";
	unsigned char IV[] = "08E8E00743E98EE82B90BBCC0DE83A77";
	unsigned char CRYPTTEXT[] = "b5adf128eed12c9f13bd85cfdbe2d0fc";
	unsigned char PLAINTEXT[] = "CRYPTTEST";

	struct cryptdata crypt;
	hex2bin((crypt.key = calloc(1, strlen((const char *)KEY))), KEY);
	hex2bin((crypt.iv = calloc(1, strlen((const char *)IV))), IV);
	hex2bin((crypt.crypttext = calloc(1, strlen((const char *)CRYPTTEXT))), CRYPTTEXT);
	crypt.cipher = AES_CBC_192;

	do_crypt(&crypt, 24, &CRYPTTEXT[0], &PLAINTEXT[0]);

	free(crypt.key);
	free(crypt.iv);
	free(crypt.crypttext);
}

static void test_crypt_256(void **state)
{
	(void)state;

	unsigned char KEY[] = "69D54287F856D30B51B812FDF714556778CF31E1B104D9C68BD90C669C37D1AB";
	unsigned char IV[] = "E7039ABFCA63EB8EB1D320F7918275B2";
	unsigned char CRYPTTEXT[] = "A17EBBB1A28459352FE3A994404E35AA";
	unsigned char PLAINTEXT[] = "CRYPTTEST";

	struct cryptdata crypt;
	hex2bin((crypt.key = calloc(1, strlen((const char *)KEY))), KEY);
	hex2bin((crypt.iv = calloc(1, strlen((const char *)IV))), IV);
	hex2bin((crypt.crypttext = calloc(1, strlen((const char *)CRYPTTEXT))), CRYPTTEXT);
	crypt.cipher = AES_CBC; // AES_CBC_256

	do_crypt(&crypt, 32, &CRYPTTEXT[0], &PLAINTEXT[0]);

	free(crypt.key);
	free(crypt.iv);
	free(crypt.crypttext);
}

static void test_crypt_failure(void **state)
{
	(void)state;

	unsigned char KEY[] = "E5E9FA1BA31ECD1AE84F75CAAA474F3A663F05F412028F81DA65D26EE56424B2";
	unsigned char IV[] = "E93DA465B309C53FEC5FF93C9637DA58";
	unsigned char CRYPTTEXT[] = "CAFECAFECAFECAFECAFECAFECAFECAFE";

	struct cryptdata crypt;
	hex2bin((crypt.key = calloc(1, strlen((const char *)KEY))), KEY);
	hex2bin((crypt.iv = calloc(1, strlen((const char *)IV))), IV);
	hex2bin((crypt.crypttext = calloc(1, strlen((const char *)CRYPTTEXT))), CRYPTTEXT);
	crypt.cipher = AES_CBC;

	int len;
	void *dcrypt = swupdate_DECRYPT_init(crypt.key, 32, crypt.iv, crypt.cipher);
	assert_non_null(dcrypt);

	unsigned char *buffer = calloc(1, strlen((const char *)CRYPTTEXT) + EVP_MAX_BLOCK_LENGTH);
	int ret = swupdate_DECRYPT_update(dcrypt, buffer, &len, crypt.crypttext, strlen((const char *)CRYPTTEXT) / 2);
	ret = swupdate_DECRYPT_final(dcrypt, buffer, &len);
	assert_true(ret != 0);
	swupdate_DECRYPT_cleanup(dcrypt);
	free(buffer);

	free(crypt.key);
	free(crypt.iv);
	free(crypt.crypttext);
}

/* Lengths here count hexadecimal characters, not decoded bytes. */
#define TEST_KEY "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f"
#define TEST_IV "f0e1d2c3b4a5968778695a4b3c2d1e0f"

static void check_iv_length(size_t length)
{
	char iv[67];
	unsigned char expected[AES_BLK_SIZE];

	assert_true(length < sizeof(iv));
	memset(iv, 'a', length);
	iv[length] = '\0';
	if (length == AES_BLK_SIZE * 2) {
		assert_int_equal(set_aes_key(TEST_KEY, iv), 0);
		memset(expected, 0xaa, sizeof(expected));
		assert_memory_equal(get_aes_ivt(), expected, sizeof(expected));
	} else {
		assert_int_equal(set_aes_key(TEST_KEY, iv), -EINVAL);
	}
}

static void test_iv_even_lengths(void **state)
{
	static const size_t lengths[] = { 0, 2, 16, 28, 30, 32, 34, 36, 48, 64, 66 };

	(void)state;
	for (size_t i = 0; i < ARRAY_SIZE(lengths); i++)
		check_iv_length(lengths[i]);
}

static void test_iv_odd_lengths(void **state)
{
	static const size_t lengths[] = { 1, 15, 17, 29, 31, 33, 35, 63, 65 };

	(void)state;
	for (size_t i = 0; i < ARRAY_SIZE(lengths); i++)
		check_iv_length(lengths[i]);
}

static void check_key_length(size_t length)
{
	char key[67];
	unsigned char expected[AES_256_KEY_LEN];
	bool valid = length == AES_128_KEY_LEN * 2 ||
		     length == AES_192_KEY_LEN * 2 ||
		     length == AES_256_KEY_LEN * 2;

	assert_true(length < sizeof(key));
	for (size_t i = 0; i < length; i++)
		key[i] = i % 2 ? 'B' : 'a';
	key[length] = '\0';
	if (valid) {
		assert_int_equal(set_aes_key(key, TEST_IV), 0);
		assert_int_equal(swupdate_get_decrypt_keylen(), length / 2);
		assert_int_equal(swupdate_get_decrypt_cipher(), AES_CBC);
		memset(expected, 0xab, sizeof(expected));
		assert_memory_equal(swupdate_get_decrypt_key(), expected, length / 2);
	} else {
		assert_int_equal(set_aes_key(key, TEST_IV), -EINVAL);
	}
}

static void test_key_even_lengths(void **state)
{
	static const size_t lengths[] = { 0, 2, 16, 30, 32, 34, 46, 48, 50, 62, 64, 66 };

	(void)state;
	for (size_t i = 0; i < ARRAY_SIZE(lengths); i++)
		check_key_length(lengths[i]);
}

static void test_key_odd_lengths(void **state)
{
	static const size_t lengths[] = { 1, 15, 17, 31, 33, 47, 49, 63, 65 };

	(void)state;
	for (size_t i = 0; i < ARRAY_SIZE(lengths); i++)
		check_key_length(lengths[i]);
}

static void test_key_iv_nonhex(void **state)
{
	char key[] = TEST_KEY;
	char iv[] = TEST_IV;

	(void)state;
	key[0] = 'z';
	assert_int_equal(set_aes_key(key, TEST_IV), -EINVAL);
	iv[31] = 'z';
	assert_int_equal(set_aes_key(TEST_KEY, iv), -EINVAL);
	assert_int_equal(set_aes_key(TEST_KEY, TEST_IV), 0);
}

#ifndef CONFIG_ASYM_ENCRYPTED_SW_DESCRIPTION
struct key_file_fixture {
	char filename[sizeof("/tmp/swupdate-test-key-XXXXXX")];
	int fd;
};

static int key_file_setup(void **state)
{
	struct key_file_fixture *file = malloc(sizeof(*file));

	if (!file)
		return -1;
	*file = (struct key_file_fixture){ .filename = "/tmp/swupdate-test-key-XXXXXX" };
	file->fd = mkstemp(file->filename);
	if (file->fd < 0) {
		free(file);
		return -1;
	}
	*state = file;
	return 0;
}

static int key_file_teardown(void **state)
{
	struct key_file_fixture *file = *state;
	int ret = 0;

	if (!file)
		return 0;
	if (file->fd >= 0)
		close(file->fd);
	if (unlink(file->filename) && errno != ENOENT)
		ret = -1;
	free(file);
	return ret;
}

static void test_load_decryption_key_file(void **state)
{
	static const char * const invalid[] = {
		"", "\x20\n\t", TEST_KEY, TEST_KEY " 0011", "0011 " TEST_IV,
		"z00102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f " TEST_IV,
		TEST_KEY " z0e1d2c3b4a5968778695a4b3c2d1e0f",
	};
	struct key_file_fixture *file = *state;
	char *filename = file->filename;
	static const char valid[] = " \t" TEST_KEY "\n" TEST_IV "\n";
	unsigned char expected_key[AES_256_KEY_LEN];
	const unsigned char expected_iv[AES_BLK_SIZE] = {
		0xf0, 0xe1, 0xd2, 0xc3, 0xb4, 0xa5, 0x96, 0x87,
		0x78, 0x69, 0x5a, 0x4b, 0x3c, 0x2d, 0x1e, 0x0f,
	};
	int fd = file->fd;
	int ret;

	(void)state;
	assert_true(fd >= 0);
	for (size_t i = 0; i < ARRAY_SIZE(invalid); i++) {
		assert_int_equal(ftruncate(fd, 0), 0);
		assert_int_equal(lseek(fd, 0, SEEK_SET), 0);
		assert_int_equal(write(fd, invalid[i], strlen(invalid[i])), strlen(invalid[i]));
		assert_int_equal(load_decryption_key(filename), -EINVAL);
	}
	assert_int_equal(ftruncate(fd, 0), 0);
	assert_int_equal(lseek(fd, 0, SEEK_SET), 0);
	assert_int_equal(write(fd, valid, sizeof(valid) - 1), sizeof(valid) - 1);
	ret = close(fd);
	file->fd = -1;
	assert_int_equal(ret, 0);
	assert_int_equal(load_decryption_key(filename), 0);
	for (size_t i = 0; i < sizeof(expected_key); i++)
		expected_key[i] = i;
	assert_int_equal(swupdate_get_decrypt_keylen(), sizeof(expected_key));
	assert_memory_equal(swupdate_get_decrypt_key(), expected_key, sizeof(expected_key));
	assert_memory_equal(get_aes_ivt(), expected_iv, sizeof(expected_iv));
	assert_int_equal(unlink(filename), 0);
	assert_int_equal(load_decryption_key(filename), -EBADF);
}
#endif

int main(void)
{
	int error_count = 0;
	const struct CMUnitTest crypt_tests[] = {
		cmocka_unit_test(test_crypt_128),
		cmocka_unit_test(test_crypt_192),
		cmocka_unit_test(test_crypt_256),
		cmocka_unit_test(test_crypt_failure),
		cmocka_unit_test(test_iv_even_lengths),
		cmocka_unit_test(test_iv_odd_lengths),
		cmocka_unit_test(test_key_even_lengths),
		cmocka_unit_test(test_key_odd_lengths),
		cmocka_unit_test(test_key_iv_nonhex),
#ifndef CONFIG_ASYM_ENCRYPTED_SW_DESCRIPTION
		cmocka_unit_test_setup_teardown(test_load_decryption_key_file,
						key_file_setup, key_file_teardown),
#endif
	};
	error_count += cmocka_run_group_tests_name("crypt", crypt_tests, NULL, NULL);
	return error_count;
}
