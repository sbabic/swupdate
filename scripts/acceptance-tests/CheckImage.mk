# (C) Copyright 2016
# Denis Osterland, Diehl Connectivity Solutions GmbH, Denis.Osterland@diehl.com.
#
#  SPDX-License-Identifier:     GPL-2.0-or-later

#
# test commands for --check command-line option
#
SWU_CHECK_BASE = ./swupdate -l 5 -c $(if $(CONFIG_SIGALG_CMS),-k $(obj)/cacert.pem --digest-provider opensslCMS) $(if $(strip $(filter %.cfg, $^)), -f $(filter %.cfg, $^))
SWU_CHECK = $(SWU_CHECK_BASE) $(if $(CONFIG_HW_COMPATIBILITY),-H test:1) $(if $(strip $(filter-out FORCE,$<)),-i $<) $(if $(strip $(KBUILD_VERBOSE:0=)),,>/dev/null 2>&1)

quiet_cmd_swu_check_assert_false = RUN     $@
      cmd_swu_check_assert_false = $(SWU_CLEAN); if $(SWU_CHECK); then false; fi

quiet_cmd_swu_check_assert_true = RUN     $@
      cmd_swu_check_assert_true = $(SWU_CLEAN); $(SWU_CHECK)

quiet_cmd_swu_check_inv_websrv = RUN     $@
      cmd_swu_check_inv_websrv = $(SWU_CLEAN); if $(SWU_CHECK_BASE) -w "-document_root $(srctree)" >/dev/null 2>&1; then false; fi

quiet_cmd_swu_check_inv_suricatta = RUN     $@
      cmd_swu_check_inv_suricatta = $(SWU_CLEAN); if $(SWU_CHECK_BASE) -u "-t default -i 42 -u localhost:8080" >/dev/null 2>&1; then false; fi

quiet_cmd_mkswu = MKSWU   $@
      cmd_mkswu = mkdir -p $(dir $@); cd $(dir $<); for l in $(patsubst $(dir $<)%,%,$(filter-out FORCE,$^)); do echo "$$l"; done | cpio -ov -H crc > $(objtree)/$@

# With CONFIG_CMS_REQUIRE_HYBRID_PQC, sw-description gets a second, ML-DSA
# signer from the same CA and with the same name (forced-signer-name tests)
ifeq ($(CONFIG_CMS_REQUIRE_HYBRID_PQC),y)
pqc_signer := $(obj)/signer-pqc.pem
sign_desc_pqc := -signer $(pqc_signer) -md sha512
endif

quiet_cmd_sign_desc = SIGN    $@
      cmd_sign_desc = openssl cms -sign -in $< -out $@ -signer $(obj)/signer.pem $(sign_desc_pqc) -outform DER -nosmimecap -binary

quiet_cmd_pqc_signer = GEN     $@
      cmd_pqc_signer = openssl req -new -newkey ML-DSA-65 -nodes -keyout $@.key -out $@.csr \
		-subj "/C=UK/CN=OpenSSL test S\/MIME signer 1/emailAddress=test1@openssl.org" > /dev/null 2>&1 && \
	printf "basicConstraints=CA:FALSE\n" > $@.ext && \
	openssl x509 -req -in $@.csr -CA $(obj)/cacert.pem -CAkey $(obj)/cakey.pem -days 3650 \
		-extfile $@.ext -out $@.crt > /dev/null 2>&1 && \
	cat $@.key $@.crt > $@ && rm -f $@.key $@.csr $@.ext $@.crt

URL = https://raw.githubusercontent.com/openssl/openssl/master/demos/cms
quiet_cmd_download = GET     $@
      cmd_download = rm -f $@.tmp && curl -s -o $@.tmp $(URL)/$(notdir $@) && mv $@.tmp $@

#
# tests to run
#
tests-y += FileNotFoundTest
tests-y += CrapFileTest
tests-$(CONFIG_LIBCONFIG) += $(if $(CONFIG_RAW), ImgNameErrorTest)
ifeq ($(CONFIG_SIGNED_IMAGES),$(CONFIG_SIGALG_CMS))
tests-$(CONFIG_LIBCONFIG) += $(if $(CONFIG_RAW), ValidImageTest)
endif
tests-y += InvOptsNoImg
tests-$(CONFIG_WEBSERVER) += InvOptsCheckWithWeb
tests-$(CONFIG_WEBSERVER) += WebserverTest
# ci/test-configs.sh enables these suites for test_defconfig only.
# LWS can be tested manually with WEBSERVER_API_TESTS=1 while failures remain.
# Fail explicitly if a selected build cannot run the signed-image fixture.
ifeq ($(WEBSERVER_API_TESTS),1)
ifneq ($(CONFIG_WEBSERVER)$(CONFIG_LIBCONFIG)$(CONFIG_RAW)$(CONFIG_SIGNED_IMAGES)$(CONFIG_SIGALG_CMS)$(CONFIG_HW_COMPATIBILITY)$(CONFIG_SSL_IMPL_OPENSSL),yyyyyyy)
$(error Webserver API tests require WEBSERVER, LIBCONFIG, RAW, SIGNED_IMAGES, SIGALG_CMS, HW_COMPATIBILITY and SSL_IMPL_OPENSSL)
endif
ifneq ($(subst ",,$(CONFIG_SOCKET_CTRL_PATH)$(CONFIG_SOCKET_PROGRESS_PATH)),)
$(error Webserver API tests require empty socket paths for private runtime directories)
endif
tests-y += HttpUploadTest
tests-y += WebSocketProgressTest
endif
tests-$(CONFIG_SURICATTA) += InvOptsCheckWithSur
tests-$(CONFIG_SIGALG_CMS) += InvSigNameCheck
tests-$(CONFIG_SIGALG_CMS) += ValidSigNameCheck

# Install signed, symmetrically encrypted images with a local test certificate.
ifeq ($(CONFIG_ENCRYPTED_IMAGES)$(CONFIG_SIGNED_IMAGES)$(CONFIG_SIGALG_CMS)$(CONFIG_SSL_IMPL_OPENSSL)$(CONFIG_LIBCONFIG)$(CONFIG_RAW),yyyyyy)
ifneq ($(CONFIG_ASYM_ENCRYPTED_SW_DESCRIPTION),y)
# These fixtures have one classic CMS signer, not a hybrid signature.
ifneq ($(CONFIG_CMS_REQUIRE_HYBRID_PQC),y)
ifeq ($(subst ",,$(CONFIG_SOCKET_CTRL_PATH)$(CONFIG_SOCKET_PROGRESS_PATH)),)
tests-y += SignedEncryptionTest
endif
endif
endif
endif

quiet_cmd_signed_encryption_test = RUN     $@
      cmd_signed_encryption_test = python3 \
	$(srctree)/scripts/acceptance-tests/test_signed_encryption.py \
	$(abspath ./swupdate) \
	$(if $(CONFIG_ENCRYPTED_SW_DESCRIPTION),--encrypt-description) \
	$(if $(CONFIG_HW_COMPATIBILITY),--hardware-check) \
	$(if $(CONFIG_GUNZIP),--gzip) $(if $(CONFIG_ZSTD),--zstd) \
	$(if $(CONFIG_SHELLSCRIPTHANDLER),--shellscripts)

PHONY += SignedEncryptionTest
SignedEncryptionTest: FORCE
	$(call cmd,signed_encryption_test)


#
# file not found test
#
PHONY += FileNotFoundTest FileNotFound.swu
FileNotFoundTest: FileNotFound.swu FORCE $(if $(CONFIG_SIGALG_CMS), $(obj)/cacert.pem)
	$(call cmd,swu_check_assert_false)

#
# corrupt file test
#
PHONY += CrapFileTest
CrapFileTest: $(obj)/CrapFile.swu FORCE $(if $(CONFIG_SIGALG_CMS), $(obj)/cacert.pem)
	$(call cmd,swu_check_assert_false)

clean-files += CrapFile.swu
$(obj)/CrapFile.swu:
	$(Q)mkdir -p $(dir $@)
	$(Q)dd if=/dev/random of=$@ bs=1K count=1

#
# test of update file with image name in sw-description missmatch
#
PHONY += ImgNameErrorTest
ImgNameErrorTest: $(obj)/ImgNameError.swu FORCE $(if $(CONFIG_SIGALG_CMS), $(obj)/cacert.pem)
	$(call cmd,swu_check_assert_false)

%/hello.txt:
	$(Q)mkdir -p $(dir $@)
	$(Q)echo "Hello World" > $@

clean-dirs += ImgNameError
$(obj)/ImgNameError/sw-description:
	$(Q)mkdir -p $(dir $@)
	$(Q)printf "\
software =\n\
	{\n\
\n\
	version = \"0.1.1\";\n\
\n\
	test = {\n\
		hardware-compatibility: [ \"1\" ];\n\
	};\n\
\n\
	files:(\n\
\n\
		{\n\
		filename = \"FileDoesNotExist\";\n\
		path = \"/home/hello.txt\";\n\
		}\n\
\n\
	);\n\
\n\
	}\n\
" > $@

with_sig = $1 $(if $(CONFIG_SIGALG_CMS),$(addsuffix .sig, $1))

clean-files +=  ImgNameError.swu
$(obj)/ImgNameError.swu: $(call with_sig, $(obj)/ImgNameError/sw-description) $(obj)/ImgNameError/hello.txt
	$(call cmd,mkswu)

#
# Test of a valid *.swu file
#
PHONY += ValidImageTest
ValidImageTest: $(obj)/ValidImage.swu FORCE $(if $(CONFIG_SIGALG_CMS), $(obj)/cacert.pem)
	$(call cmd,swu_check_assert_true)

clean-dirs += ValidImage
$(obj)/ValidImage/sw-description:
	$(Q)mkdir -p $(dir $@)
	$(Q)printf "\
software =\n\
	{\n\
\n\
	version = \"0.2.2\";\n\
\n\
	test = {\n\
		hardware-compatibility: [ \"1\" ];\n\
	};\n\
\n\
	files:(\n\
\n\
		{\n\
		filename = \"hello.txt\";\n\
		path = \"/home/hello.txt\";\n\
$(if $(CONFIG_HASH_VERIFY),		sha256 = \"d2a84f4b8b650937ec8f73cd8be2c74add5a911ba64df27458ed8229da804a26\")\
		}\n\
\n\
	);\n\
\n\
	}\n\
" > $@

clean-files += ValidImage.swu
$(obj)/ValidImage.swu: $(call with_sig, $(obj)/ValidImage/sw-description) $(obj)/ValidImage/hello.txt
	$(call cmd,mkswu)

#
# invalid option test, no image given
#
PHONY += InvOptsNoImg
InvOptsNoImg: FORCE $(if $(CONFIG_SIGALG_CMS), $(obj)/cacert.pem)
	$(call cmd,swu_check_assert_false)

#
# invalid option test, web server with check
#
PHONY += InvOptsCheckWithWeb
InvOptsCheckWithWeb: FORCE $(if $(CONFIG_SIGALG_CMS), $(obj)/cacert.pem)
	$(call cmd,swu_check_inv_websrv)

#
# webserver integration test – exercises both mongoose and lws backends
#
quiet_cmd_websrv_test = RUN     $@
      cmd_websrv_test = $(srctree)/scripts/acceptance-tests/test_webserver.sh ./swupdate -l 5 $(if $(CONFIG_SIGALG_CMS),-k $(obj)/cacert.pem --digest-provider opensslCMS)

PHONY += WebserverTest
WebserverTest: FORCE
	$(call cmd,websrv_test)

quiet_cmd_http_upload_test = RUN     $@
      cmd_http_upload_test = python3 $(srctree)/scripts/acceptance-tests/test_http_upload.py $(abspath ./swupdate)

PHONY += HttpUploadTest
HttpUploadTest: FORCE
	$(call cmd,http_upload_test)

quiet_cmd_websocket_progress_test = RUN     $@
      cmd_websocket_progress_test = python3 $(srctree)/scripts/acceptance-tests/test_websocket_progress.py $(abspath ./swupdate)

PHONY += WebSocketProgressTest
WebSocketProgressTest: FORCE
	$(call cmd,websocket_progress_test)

#
# invalid option test, suricatta with check
#
PHONY += InvOptsCheckWithSur
InvOptsCheckWithSur: FORCE $(if $(CONFIG_SIGALG_CMS), $(obj)/cacert.pem)
	$(call cmd,swu_check_inv_suricatta)

clean-files += signer.pem cacert.pem cakey.pem signer-pqc.pem
$(obj)/signer.pem $(obj)/cacert.pem $(obj)/cakey.pem:
	$(call cmd,download)

$(obj)/signer-pqc.pem: $(obj)/cacert.pem $(obj)/cakey.pem
	$(call cmd,pqc_signer)

%/sw-description.sig :: %/sw-description $(obj)/signer.pem $(pqc_signer)
	$(call cmd,sign_desc)


#
# invalid signer name
#
PHONY += InvSigNameCheck
InvSigNameCheck: $(obj)/ValidImage.swu $(obj)/InvSigNameCheck.cfg FORCE $(if $(CONFIG_SIGALG_CMS), $(obj)/cacert.pem)
	$(call cmd,swu_check_assert_false)

clean-files += InvSigNameCheck.cfg
$(obj)/InvSigNameCheck.cfg:
	$(Q)printf "\
globals: {\n\
	forced-signer-name = \"shall be different\";\n\
};\n\
" > $@

#
# valid signer name
#
PHONY += ValidSigNameCheck
ValidSigNameCheck: $(obj)/ValidImage.swu $(obj)/ValidSigNameCheck.cfg FORCE $(if $(CONFIG_SIGALG_CMS), $(obj)/cacert.pem)
	$(call cmd,swu_check_assert_true)

clean-files += ValidSigNameCheck.cfg
$(obj)/ValidSigNameCheck.cfg:
	$(Q)printf "\
globals: {\n\
        forced-signer-name = \"OpenSSL test S/MIME signer 1\";\n\
};\n\
" > $@

