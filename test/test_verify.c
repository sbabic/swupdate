// SPDX-FileCopyrightText: 2019 Laszlo Ashin
//
// SPDX-License-Identifier: GPL-2.0-or-later

/*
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

#include <errno.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stddef.h>
#include <string.h>
#include <cmocka.h>

#if defined(CONFIG_SIGALG_CMS) && defined(CONFIG_SSL_IMPL_OPENSSL)
#include <openssl/bio.h>
#include <openssl/cms.h>
#include <openssl/pem.h>
#endif

#include "swupdate_crypto.h"
#include "util.h"
#include "swupdate.h"

#define DATADIR "test/data/"

#if defined(CONFIG_SIGALG_RAWRSA)
static void test_verify_pkcs15(void **state)
{
	int error;
	struct swupdate_cfg config;

	(void)state;

	config.dgst = NULL;
	error = swupdate_dgst_init(&config, DATADIR "signing-pubkey.pem");
	assert_int_equal(error, 0);

	error = swupdate_verify_file(config.dgst, DATADIR "signature",
		DATADIR "to-be-signed", NULL);
	assert_int_equal(error, 0);
}
#endif

#if defined(CONFIG_SIGALG_CMS) && defined(CONFIG_SSL_IMPL_OPENSSL)
/*
 * mimic --digest-provider opensslCMS selection for CMS tests, otherwise
 * opensslRSA is selected
 */
static void select_cms_provider(struct swupdate_cfg *config)
{
	strlcpy(config->digest_provider, "opensslCMS",
		sizeof(config->digest_provider));
	assert_int_equal(set_dgstlib(config->digest_provider), 0);
}

static void test_verify_cms_without_crl(void **state)
{
	int error;
	struct swupdate_cfg config;

	(void)state;

	memset(&config, 0, sizeof(config));
	select_cms_provider(&config);
	error = swupdate_dgst_init(&config, DATADIR "cms-ca.cert.pem");
	assert_int_equal(error, 0);

	error = swupdate_verify_file(config.dgst, DATADIR "signature.cms",
		DATADIR "to-be-signed", NULL);
	assert_int_equal(error, 0);
}

static void test_verify_cms_bad_input_and_recovery(void **state)
{
	struct swupdate_cfg config = { 0 };
	static const struct {
		const char *signature;
		const char *content;
	} cases[] = {
		{ DATADIR "missing-signature.cms", DATADIR "to-be-signed" },
		{ DATADIR "to-be-signed.license", DATADIR "to-be-signed" },
		{ DATADIR "signature.cms", DATADIR "to-be-signed.license" },
	};

	int result;

	(void)state;
	select_cms_provider(&config);
	assert_int_equal(swupdate_dgst_init(&config, DATADIR "cms-ca.cert.pem"), 0);
	for (size_t i = 0; i < ARRAY_SIZE(cases); i++) {
		result = swupdate_verify_file(config.dgst, cases[i].signature,
					      cases[i].content, NULL);
		assert_int_not_equal(result, 0);
		/* An earlier verification error must not poison the next request. */
		result = swupdate_verify_file(config.dgst, DATADIR "signature.cms",
					      DATADIR "to-be-signed", NULL);
		assert_int_equal(result, 0);
	}
}

static void test_verify_cms_with_revoked_signer_crl(void **state)
{
	int error;
	struct swupdate_cfg config;

	(void)state;

	memset(&config, 0, sizeof(config));
	strlcpy(config.crlfname, DATADIR "cms-ca.crl.pem", sizeof(config.crlfname));
	select_cms_provider(&config);
	error = swupdate_dgst_init(&config, DATADIR "cms-ca.cert.pem");
	assert_int_equal(error, 0);

	error = swupdate_verify_file(config.dgst, DATADIR "signature.cms",
		DATADIR "to-be-signed", NULL);
	assert_int_not_equal(error, 0);
}

static void test_verify_cms_with_revoked_signer_der_crl(void **state)
{
	int error;
	struct swupdate_cfg config;

	(void)state;

	memset(&config, 0, sizeof(config));
	strlcpy(config.crlfname, DATADIR "cms-ca.crl.der", sizeof(config.crlfname));
	select_cms_provider(&config);
	error = swupdate_dgst_init(&config, DATADIR "cms-ca.cert.pem");
	assert_int_equal(error, 0);

	error = swupdate_verify_file(config.dgst, DATADIR "signature.cms",
		DATADIR "to-be-signed", NULL);
	assert_int_not_equal(error, 0);
}

static void test_verify_cms_with_nonrevoked_crl(void **state)
{
	int error;
	struct swupdate_cfg config;

	(void)state;

	memset(&config, 0, sizeof(config));
	strlcpy(config.crlfname, DATADIR "cms-ca.crl.empty.pem", sizeof(config.crlfname));
	select_cms_provider(&config);
	error = swupdate_dgst_init(&config, DATADIR "cms-ca.cert.pem");
	assert_int_equal(error, 0);

	error = swupdate_verify_file(config.dgst, DATADIR "signature.cms",
		DATADIR "to-be-signed", NULL);
	assert_int_equal(error, 0);
}

/* signature.cms with the CRL in crlfile added: the CRLs are not signed */
static void add_crl_to_message(const char *crlfile, const char *out)
{
	BIO *in = BIO_new_file(DATADIR "signature.cms", "rb");
	BIO *crlbio = BIO_new_file(crlfile, "rb");
	BIO *outbio = BIO_new_file(out, "wb");
	CMS_ContentInfo *cms = d2i_CMS_bio(in, NULL);
	X509_CRL *crl = PEM_read_bio_X509_CRL(crlbio, NULL, NULL, NULL);

	assert_non_null(cms);
	assert_non_null(crl);
	assert_int_equal(CMS_add1_crl(cms, crl), 1);
	assert_int_equal(i2d_CMS_bio(outbio, cms), 1);

	X509_CRL_free(crl);
	CMS_ContentInfo_free(cms);
	BIO_free(outbio);
	BIO_free(crlbio);
	BIO_free(in);
}

static void test_verify_cms_revoked_signer_old_crl_in_message(void **state)
{
	int error;
	struct swupdate_cfg config;

	(void)state;

	add_crl_to_message(DATADIR "cms-ca.crl.empty.pem",
			   DATADIR "signature-crl.cms");

	memset(&config, 0, sizeof(config));
	strlcpy(config.crlfname, DATADIR "cms-ca.crl.pem", sizeof(config.crlfname));
	select_cms_provider(&config);
	error = swupdate_dgst_init(&config, DATADIR "cms-ca.cert.pem");
	assert_int_equal(error, 0);

	error = swupdate_verify_file(config.dgst, DATADIR "signature-crl.cms",
		DATADIR "to-be-signed", NULL);
	assert_int_not_equal(error, 0);
}

#if !defined(CONFIG_CMS_IGNORE_ADDITIONAL_CERTS)
static void test_verify_cms_with_revoked_intermediate_crl_default(void **state)
{
	int error;
	struct swupdate_cfg config;

	(void)state;

	memset(&config, 0, sizeof(config));
	strlcpy(config.crlfname, DATADIR "cms-chain.crl.pem", sizeof(config.crlfname));
	select_cms_provider(&config);
	error = swupdate_dgst_init(&config, DATADIR "cms-ca.cert.pem");
	assert_int_equal(error, 0);

	error = swupdate_verify_file(config.dgst, DATADIR "signature-chain.cms",
		DATADIR "to-be-signed", NULL);
	assert_int_equal(error, 0);
}
#endif

static void test_verify_cms_with_revoked_intermediate_crl_check_all(void **state)
{
	int error;
	struct swupdate_cfg config;

	(void)state;

	memset(&config, 0, sizeof(config));
	strlcpy(config.crlfname, DATADIR "cms-chain.crl.pem", sizeof(config.crlfname));
	select_cms_provider(&config);
	config.crl_check_all = true;
	error = swupdate_dgst_init(&config, DATADIR "cms-ca.cert.pem");
	assert_int_equal(error, 0);

	error = swupdate_verify_file(config.dgst, DATADIR "signature-chain.cms",
		DATADIR "to-be-signed", NULL);
	assert_int_not_equal(error, 0);
}

/*
 * Initialization errors must release what was allocated so far (checked
 * when the tests run with a leak checker)
 */
static void test_verify_cms_init_missing_ca(void **state)
{
	struct swupdate_cfg config;

	(void)state;

	memset(&config, 0, sizeof(config));
	select_cms_provider(&config);
	assert_int_not_equal(swupdate_dgst_init(&config, DATADIR "no-such-ca.cert.pem"), 0);
	assert_null(config.dgst);
}

static void test_verify_cms_init_missing_crl(void **state)
{
	struct swupdate_cfg config;

	(void)state;

	memset(&config, 0, sizeof(config));
	strlcpy(config.crlfname, DATADIR "no-such.crl.pem", sizeof(config.crlfname));
	select_cms_provider(&config);
	assert_int_not_equal(swupdate_dgst_init(&config, DATADIR "cms-ca.cert.pem"), 0);
	assert_null(config.dgst);
}

#ifndef CONFIG_CMS_IGNORE_CERTIFICATE_PURPOSE
/*
 * Verify with the code signing purpose a signature by a signer whose
 * extendedKeyUsage is codeSigning, see CMS_TEST_CODESIGN in test/Makefile
 */
static int verify_codesign(const char *signature)
{
	int error;
	struct swupdate_cfg config;

	memset(&config, 0, sizeof(config));
	select_cms_provider(&config);
	config.cert_purpose = CERT_PURPOSE_CODE_SIGN;
	error = swupdate_dgst_init(&config, DATADIR "cms-ca.cert.pem");
	assert_int_equal(error, 0);

	return swupdate_verify_file(config.dgst, signature,
		DATADIR "to-be-signed", NULL);
}

static void test_verify_cms_codesign_keyusage(void **state)
{
	(void)state;

	/* KeyUsage allows digitalSignature */
	assert_int_equal(verify_codesign(DATADIR "signature-codesign.cms"), 0);
}

static void test_verify_cms_codesign_keyusage_no_digitalsignature(void **state)
{
	(void)state;

	/* KeyUsage present, digitalSignature not allowed */
	assert_int_not_equal(verify_codesign(DATADIR "signature-codesign_no_ds.cms"), 0);
}

static void test_verify_cms_codesign_no_keyusage(void **state)
{
	(void)state;

	/* no KeyUsage: not restricted */
	assert_int_equal(verify_codesign(DATADIR "signature-codesign_no_ku.cms"), 0);
}
#endif

#if defined(CONFIG_CMS_REQUIRE_HYBRID_PQC)
/*
 * The other CMS signatures have a classic and a post-quantum signer, see
 * test/Makefile: a signature with only one of them must be rejected
 */
static int verify_hybrid(const char *signature)
{
	int error;
	struct swupdate_cfg config;

	memset(&config, 0, sizeof(config));
	select_cms_provider(&config);
	error = swupdate_dgst_init(&config, DATADIR "cms-ca.cert.pem");
	assert_int_equal(error, 0);

	return swupdate_verify_file(config.dgst, signature,
		DATADIR "to-be-signed", NULL);
}

static void test_verify_cms_hybrid_classic_only(void **state)
{
	(void)state;

	assert_int_not_equal(verify_hybrid(DATADIR "signature-classic.cms"), 0);
}

static void test_verify_cms_hybrid_pqc_only(void **state)
{
	(void)state;

	assert_int_not_equal(verify_hybrid(DATADIR "signature-pqc.cms"), 0);
}
#endif
#if defined(CONFIG_SSL_IMPL_MBEDTLS) || defined(CONFIG_SSL_IMPL_WOLFSSL)
/*
 * The PKCS#7 backends of mbedTLS and wolfSSL with the test data of the
 * OpenSSL backend
 */
static int verify_with(const char *provider, const char *crl,
		unsigned int purpose, const char *signature)
{
	struct swupdate_cfg config;
	int error;

	memset(&config, 0, sizeof(config));
	strlcpy(config.digest_provider, provider, sizeof(config.digest_provider));
	assert_int_equal(set_dgstlib(config.digest_provider), 0);
	if (crl)
		strlcpy(config.crlfname, crl, sizeof(config.crlfname));
	config.cert_purpose = purpose;
	error = swupdate_dgst_init(&config, DATADIR "cms-ca.cert.pem");
	if (error)
		return error;

	return swupdate_verify_file(config.dgst, signature,
		DATADIR "to-be-signed", NULL);
}

#ifndef CONFIG_CMS_IGNORE_CERTIFICATE_PURPOSE
static void check_purpose(const char *provider)
{
	unsigned int code = CERT_PURPOSE_CODE_SIGN, email = CERT_PURPOSE_EMAIL_PROT;

	assert_int_equal(verify_with(provider, NULL, code,
		DATADIR "signature-codesign.cms"), 0);
	assert_int_equal(verify_with(provider, NULL, code,
		DATADIR "signature-codesign_no_ku.cms"), 0);
	assert_int_not_equal(verify_with(provider, NULL, code,
		DATADIR "signature-codesign_no_ds.cms"), 0);
	/* emailProtection signer, codeSigning signer */
	assert_int_not_equal(verify_with(provider, NULL, code,
		DATADIR "signature.cms"), 0);
	assert_int_not_equal(verify_with(provider, NULL, email,
		DATADIR "signature-codesign.cms"), 0);
}
#endif
#endif

#if defined(CONFIG_SSL_IMPL_MBEDTLS)
static void test_verify_mbedtls_crl(void **state)
{
	const char *p = "pkcs#7mbedtls";

	(void)state;

	assert_int_equal(verify_with(p, NULL, 0, DATADIR "signature.cms"), 0);
	assert_int_equal(verify_with(p, DATADIR "cms-ca.crl.empty.pem", 0,
		DATADIR "signature.cms"), 0);
	/* the signer of signature.cms is revoked */
	assert_int_not_equal(verify_with(p, DATADIR "cms-ca.crl.pem", 0,
		DATADIR "signature.cms"), 0);
	assert_int_not_equal(verify_with(p, DATADIR "cms-ca.crl.der", 0,
		DATADIR "signature.cms"), 0);
	assert_int_not_equal(verify_with(p, DATADIR "no-such.crl.pem", 0,
		DATADIR "signature.cms"), 0);
}

#ifndef CONFIG_CMS_IGNORE_CERTIFICATE_PURPOSE
static void test_verify_mbedtls_purpose(void **state)
{
	(void)state;

	check_purpose("pkcs#7mbedtls");
}
#endif
#endif

#if defined(CONFIG_SSL_IMPL_WOLFSSL)
static void test_verify_wolfssl_crl(void **state)
{
	const char *p = "pkcs#7WolfSSL";

	(void)state;

	assert_int_equal(verify_with(p, NULL, 0, DATADIR "signature.cms"), 0);
	/* not supported: refused instead of ignored */
	assert_int_equal(verify_with(p, DATADIR "cms-ca.crl.empty.pem", 0,
		DATADIR "signature.cms"), -ENOTSUP);
}

#ifndef CONFIG_CMS_IGNORE_CERTIFICATE_PURPOSE
static void test_verify_wolfssl_purpose(void **state)
{
	(void)state;

	check_purpose("pkcs#7WolfSSL");
}
#endif
#endif
#endif

int main(void)
{
	static const struct CMUnitTest verify_tests[] = {
#if defined(CONFIG_SIGALG_RAWRSA)
		cmocka_unit_test(test_verify_pkcs15),
#endif
#if defined(CONFIG_SIGALG_CMS) && defined(CONFIG_SSL_IMPL_OPENSSL)
		cmocka_unit_test(test_verify_cms_without_crl),
		cmocka_unit_test(test_verify_cms_bad_input_and_recovery),
		cmocka_unit_test(test_verify_cms_with_revoked_signer_crl),
		cmocka_unit_test(test_verify_cms_with_revoked_signer_der_crl),
		cmocka_unit_test(test_verify_cms_with_nonrevoked_crl),
		cmocka_unit_test(test_verify_cms_revoked_signer_old_crl_in_message),
#if !defined(CONFIG_CMS_IGNORE_ADDITIONAL_CERTS)
		cmocka_unit_test(test_verify_cms_with_revoked_intermediate_crl_default),
#endif
		cmocka_unit_test(test_verify_cms_with_revoked_intermediate_crl_check_all),
		cmocka_unit_test(test_verify_cms_init_missing_ca),
		cmocka_unit_test(test_verify_cms_init_missing_crl),
#ifndef CONFIG_CMS_IGNORE_CERTIFICATE_PURPOSE
		cmocka_unit_test(test_verify_cms_codesign_keyusage),
		cmocka_unit_test(test_verify_cms_codesign_keyusage_no_digitalsignature),
		cmocka_unit_test(test_verify_cms_codesign_no_keyusage),
#endif
#if defined(CONFIG_CMS_REQUIRE_HYBRID_PQC)
		cmocka_unit_test(test_verify_cms_hybrid_classic_only),
		cmocka_unit_test(test_verify_cms_hybrid_pqc_only),
#endif
#if defined(CONFIG_SSL_IMPL_MBEDTLS)
		cmocka_unit_test(test_verify_mbedtls_crl),
#ifndef CONFIG_CMS_IGNORE_CERTIFICATE_PURPOSE
		cmocka_unit_test(test_verify_mbedtls_purpose),
#endif
#endif
#if defined(CONFIG_SSL_IMPL_WOLFSSL)
		cmocka_unit_test(test_verify_wolfssl_crl),
#ifndef CONFIG_CMS_IGNORE_CERTIFICATE_PURPOSE
		cmocka_unit_test(test_verify_wolfssl_purpose),
#endif
#endif
#endif
	};
	return cmocka_run_group_tests_name("verify", verify_tests, NULL, NULL);
}
