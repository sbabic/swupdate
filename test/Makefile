# SPDX-License-Identifier: GPL-2.0-or-later

## Author: Christian Storm
## Copyright (C) 2017, Siemens AG
##
## This program is free software; you can redistribute it and/or
## modify it under the terms of the GNU General Public License as
## published by the Free Software Foundation; either version 2 of
## the License, or (at your option) any later version.
##
## This program is distributed in the hope that it will be useful,
## but WITHOUT ANY WARRANTY; without even the implied warranty of
## MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
## GNU General Public License for more details.
##
## You should have received a copy of the GNU General Public License
## along with this program; if not, write to the Free Software
## Foundation, Inc.

ifeq ($(CONFIG_PKCS11),y)
tests-$(CONFIG_ENCRYPTED_IMAGES) += test_crypt_pkcs11
endif
tests-$(CONFIG_ENCRYPTED_IMAGES) += test_crypt
tests-$(CONFIG_HASH_VERIFY) += test_hash
ifeq ($(CONFIG_SIGALG_RAWRSA),y)
tests-$(CONFIG_SIGNED_IMAGES) += test_verify
endif
ifeq ($(CONFIG_SSL_IMPL_OPENSSL),y)
tests-$(CONFIG_SIGALG_CMS) += test_verify
endif
tests-$(CONFIG_SURICATTA_HAWKBIT) += test_json
tests-$(CONFIG_SURICATTA_HAWKBIT) += test_server_hawkbit
tests-$(CONFIG_MONGOOSE) += test_mongoose_upload
tests-$(CONFIG_MONGOOSE) += test_mongoose_upload_errors
tests-$(CONFIG_MONGOOSE) += test_mongoose_multipart
tests-$(CONFIG_MENDER_ARTIFACT) += test_mender_artifact
tests-y += test_util
tests-y += test_pctl
tests-y += test_parser
tests-y += test_cpio_utils
tests-y += test_stream_interface
tests-y += test_installer
tests-y += test_handlers
tests-y += test_network_thread
tests-y += test_progress_thread
tests-y += test_network_ipc_if
tests-y += test_swupdate_ipc
tests-$(CONFIG_CFI) += test_flash_handler
tests-$(CONFIG_MCUMGRHANDLER) += test_mcumgr_smp
tests-$(CONFIG_MONGOOSE) += test_mongoose_websocket

test_network_ipc_if-extra-objs := $(objtree)/ipc/network_ipc-if.o

ccflags-y += -I$(src)/../

TARGETS    = $(addprefix $(obj)/, $(tests-y))
tests-objs = $(addsuffix .o,   $(TARGETS))
tests-lnk  = $(addsuffix .lnk, $(TARGETS))
targets   += $(addsuffix .o,   $(tests-y))

ifneq ($(CONFIG_EXTRA_LDFLAGS),)
EXTRA_LDFLAGS += $(strip $(subst ",,$(CONFIG_EXTRA_LDFLAGS)))#"))
endif
ifneq ($(CONFIG_EMBEDDED_SURICATTA_LUA),)
# Strip quotes from filename
CONFIG_EMBEDDED_SURICATTA_LUA_SOURCE := $(patsubst "%",%,$(CONFIG_EMBEDDED_SURICATTA_LUA_SOURCE))
ifeq ($(findstring /,$(word 1,$(subst /, /,$(CONFIG_EMBEDDED_SURICATTA_LUA_SOURCE)))),)
# It's not an absolute path, assume it's relative to $(srcdir)
ifeq ($(realpath $(srctree)/$(CONFIG_EMBEDDED_SURICATTA_LUA_SOURCE)),)
$(error File specified in CONFIG_EMBEDDED_SURICATTA_LUA_SOURCE=$(CONFIG_EMBEDDED_SURICATTA_LUA_SOURCE) not found)
endif
CONFIG_EMBEDDED_SURICATTA_LUA_SOURCE := $(realpath $(srctree)/$(CONFIG_EMBEDDED_SURICATTA_LUA_SOURCE))
endif
EXTRA_LDFLAGS += -Wl,--format=binary -Wl,$(CONFIG_EMBEDDED_SURICATTA_LUA_SOURCE) -Wl,--format=default
endif

EXTRA_LDFLAGS += $(PKG_LDFLAGS)

## transfer __wrap_*() functions to according linker flags via rudimentary regex awk parsing,
## e.g. __wrap_channel_get becomes -Wl,--wrap=channel_get.
LDMOCKS = `/usr/bin/env gawk '/^[^(extern)|(static)]*([\*_[:alnum:]]+[[:blank:]]+)+[\*]*__wrap_/{where = match($$0,"__wrap_[_[:alnum:]]+"); if (RSTART > 0) { print "-Wl,--wrap=" substr($$0, RSTART+7, RLENGTH-7);}}' $(basename $(srctree)/$@).c`

quiet_cmd_linktestexe = LD      $(basename $@)
      cmd_linktestexe = $(srctree)/scripts/trylink \
						"$(basename $@)" \
						"$(CC)" \
						"$(KBUILD_CFLAGS)" \
						"$(LDFLAGS) $(EXTRA_LDFLAGS) $(LDMOCKS)" \
						"$(basename $@).o $($(notdir $(basename $@))-extra-objs) $(subst core/built-in.o,core/built-in.o.tmp,$(SWOBJS))" \
						"$(SWLIBS)" \
						"$(LDLIBS) cmocka"

EXECUTE_TEST = echo "RUN $(subst $(obj)/,,$(var))"; LD_LIBRARY_PATH=$(objtree) CMOCKA_MESSAGE_OUTPUT=TAP SOFTHSM2_CONF=$(DATADIR)/token/softhsm.conf $(var)

PHONY += default
default:
	$(info please run 'make test' in swupdate main directory)

PHONY += tests
ifneq "$(tests-y)" ""
# run all tests, fail if any of them failed
tests: $(tests-objs) $(tests-lnk)
	@+failed=""; $(foreach var,$(TARGETS),$(EXECUTE_TEST) || failed="$$failed $(subst $(obj)/,,$(var))";) \
	if [ -n "$$failed" ]; then echo "FAILED:$$failed"; exit 1; fi
else
tests:
	@$(info nothing to test.)
	@:
endif

$(objtree)/core/built-in.o.tmp: $(objtree)/core/built-in.o
	$(Q)$(STRIP) -N main -o $(objtree)/core/built-in.o.tmp $(objtree)/core/built-in.o

$(obj)/test_network_ipc_if.lnk: $(test_network_ipc_if-extra-objs)

$(obj)/%.lnk: $(obj)/%.o $(objtree)/core/built-in.o.tmp
	$(Q)$(call cmd,linktestexe)

DATADIR := test/data

PHONY += PREPARE_DATA
PREPARE_DATA:
	$(Q)[ "$(srctree)" -ef "$(objtree)" ] || cp -r $(srctree)/test/data $(objtree)/test/data

$(obj)/test_verify.o: PREPARE_DATA $(DATADIR)/signature $(DATADIR)/signing-pubkey.pem

# CMS signers with extendedKeyUsage codeSigning: KeyUsage with
# digitalSignature, KeyUsage without digitalSignature, no KeyUsage
CMS_TEST_CODESIGN := codesign codesign_no_ds codesign_no_ku
CMS_TEST_CODESIGN_SIGNATURES := $(foreach s,$(CMS_TEST_CODESIGN),$(DATADIR)/signature-$(s).cms)

# With CONFIG_CMS_REQUIRE_HYBRID_PQC, a signature verifies only with a
# classic and a post-quantum signer: each CMS test signature gets a second,
# ML-DSA signer cms-<name>-pqc from the CA of its classic signer, so the
# tests still check what they are written for. A signature with only one
# of them must be rejected.
ifeq ($(CONFIG_CMS_REQUIRE_HYBRID_PQC),y)
CMS_TEST_HYBRID_SIGNATURES := $(DATADIR)/signature-classic.cms $(DATADIR)/signature-pqc.cms
cms_pqc_signer = -signer $(DATADIR)/cms-$(1)-pqc.cert.pem \
	-inkey $(DATADIR)/cms-$(1)-pqc.key.pem -md sha512
# $(1): name, $(2): CA configuration, $(3): extensions
cms_pqc_gen = openssl req -new -newkey ML-DSA-65 -nodes \
		-keyout $(DATADIR)/cms-$(1)-pqc.key.pem -out $(DATADIR)/cms-$(1)-pqc.csr.pem \
		-subj "/CN=SWUpdate Test PQC Signer $(1)" > /dev/null 2>&1 && \
	openssl ca -batch -config $(2) $(3) \
		-in $(DATADIR)/cms-$(1)-pqc.csr.pem -out $(DATADIR)/cms-$(1)-pqc.cert.pem \
		-days 365 > /dev/null 2>&1
endif
CMS_TEST_SIGNATURES := $(DATADIR)/signature.cms $(DATADIR)/cms-ca.cert.pem \
	$(DATADIR)/cms-ca.crl.pem $(DATADIR)/cms-ca.crl.der $(DATADIR)/cms-ca.crl.empty.pem \
	$(DATADIR)/signature-chain.cms $(DATADIR)/cms-chain.crl.pem \
	$(CMS_TEST_CODESIGN_SIGNATURES) $(CMS_TEST_HYBRID_SIGNATURES)

ifeq ($(CONFIG_SSL_IMPL_OPENSSL),y)
ifeq ($(CONFIG_SIGALG_CMS),y)
$(obj)/test_stream_interface.o: $(DATADIR)/signature.cms $(DATADIR)/cms-ca.cert.pem
$(obj)/test_verify.o: $(CMS_TEST_SIGNATURES)
endif
endif

$(DATADIR)/signature: $(DATADIR)/to-be-signed $(DATADIR)/signing-secret.pem
	$(if $(Q),@echo "  SIGN    $@")
	$(Q)openssl dgst -sha256 -sign $(DATADIR)/signing-secret.pem $(DATADIR)/to-be-signed > $@

$(DATADIR)/signing-pubkey.pem: $(DATADIR)/signing-secret.pem
	$(if $(Q),@echo "  EXPORT  $@")
	$(Q)openssl rsa -in $< -out $@ -outform PEM -pubout 2>/dev/null

$(DATADIR)/signing-secret.pem: FORCE
	$(if $(Q),@echo "  GEN     $@")
	$(Q)openssl genrsa -out $@ 2>/dev/null

CMS_TEST_CA_DIR := $(DATADIR)/cms-test-ca
CMS_TEST_CA_CONFIG := $(CMS_TEST_CA_DIR)/openssl.cnf
CMS_TEST_INTERMEDIATE_CA_CONFIG := $(CMS_TEST_CA_DIR)/intermediate-openssl.cnf

$(CMS_TEST_SIGNATURES) &: $(DATADIR)/to-be-signed $(CMS_TEST_CA_CONFIG) $(CMS_TEST_INTERMEDIATE_CA_CONFIG) | PREPARE_DATA
	$(if $(Q),@echo "  GEN     CMS/CRL test data")
	$(Q)mkdir -p $(CMS_TEST_CA_DIR)
	$(Q)find $(CMS_TEST_CA_DIR) -mindepth 1 ! -name openssl.cnf ! -name intermediate-openssl.cnf -exec rm -rf {} +
	$(Q)mkdir -p $(CMS_TEST_CA_DIR)/newcerts
	$(Q)printf "1000\n" > $(CMS_TEST_CA_DIR)/serial
	$(Q)printf "1000\n" > $(CMS_TEST_CA_DIR)/crlnumber
	$(Q)touch $(CMS_TEST_CA_DIR)/index.txt
	$(Q)openssl req -x509 -newkey rsa:2048 -nodes \
		-keyout $(DATADIR)/cms-ca.key.pem -out $(DATADIR)/cms-ca.cert.pem \
		-days 365 -sha256 -subj "/CN=SWUpdate Test CA" \
		-addext "basicConstraints=critical,CA:true" \
		-addext "keyUsage=critical,keyCertSign,cRLSign" > /dev/null 2>&1
	$(Q)openssl req -new -newkey rsa:2048 -nodes \
		-keyout $(DATADIR)/cms-signer.key.pem -out $(DATADIR)/cms-signer.csr.pem \
		-subj "/CN=SWUpdate Test Signer" > /dev/null 2>&1
	$(Q)openssl ca -batch -config $(CMS_TEST_CA_CONFIG) \
		-in $(DATADIR)/cms-signer.csr.pem -out $(DATADIR)/cms-signer.cert.pem \
		-days 365 > /dev/null 2>&1
	$(if $(CMS_TEST_HYBRID_SIGNATURES),$(Q)$(call cms_pqc_gen,signer,$(CMS_TEST_CA_CONFIG)))
	$(if $(CMS_TEST_HYBRID_SIGNATURES),$(Q)$(call cms_pqc_gen,codesign,$(CMS_TEST_CA_CONFIG),-extensions codesign_cert))
	$(Q)openssl cms -sign -in $(DATADIR)/to-be-signed -out $(DATADIR)/signature.cms \
		-signer $(DATADIR)/cms-signer.cert.pem -inkey $(DATADIR)/cms-signer.key.pem \
		$(call cms_pqc_signer,signer) -outform DER -nosmimecap -binary > /dev/null 2>&1
	$(if $(CMS_TEST_HYBRID_SIGNATURES),$(Q)openssl cms -sign -in $(DATADIR)/to-be-signed \
		-out $(DATADIR)/signature-classic.cms \
		-signer $(DATADIR)/cms-signer.cert.pem -inkey $(DATADIR)/cms-signer.key.pem \
		-outform DER -nosmimecap -binary > /dev/null 2>&1)
	$(if $(CMS_TEST_HYBRID_SIGNATURES),$(Q)openssl cms -sign -in $(DATADIR)/to-be-signed \
		-out $(DATADIR)/signature-pqc.cms $(call cms_pqc_signer,signer) \
		-outform DER -nosmimecap -binary > /dev/null 2>&1)
	$(Q)openssl req -new -newkey rsa:2048 -nodes \
		-keyout $(DATADIR)/cms-intermediate.key.pem -out $(DATADIR)/cms-intermediate.csr.pem \
		-subj "/CN=SWUpdate Test Intermediate CA" > /dev/null 2>&1
	$(Q)openssl ca -batch -config $(CMS_TEST_CA_CONFIG) -extensions intermediate_ca \
		-in $(DATADIR)/cms-intermediate.csr.pem -out $(DATADIR)/cms-intermediate.cert.pem \
		-days 365 > /dev/null 2>&1
	$(Q)mkdir -p $(CMS_TEST_CA_DIR)/intermediate/newcerts
	$(Q)printf "1000\n" > $(CMS_TEST_CA_DIR)/intermediate/serial
	$(Q)printf "1000\n" > $(CMS_TEST_CA_DIR)/intermediate/crlnumber
	$(Q)touch $(CMS_TEST_CA_DIR)/intermediate/index.txt
	$(Q)openssl req -new -newkey rsa:2048 -nodes \
		-keyout $(DATADIR)/cms-chain-signer.key.pem -out $(DATADIR)/cms-chain-signer.csr.pem \
		-subj "/CN=SWUpdate Test Chain Signer" > /dev/null 2>&1
	$(Q)openssl ca -batch -config $(CMS_TEST_INTERMEDIATE_CA_CONFIG) \
		-in $(DATADIR)/cms-chain-signer.csr.pem -out $(DATADIR)/cms-chain-signer.cert.pem \
		-days 365 > /dev/null 2>&1
	$(if $(CMS_TEST_HYBRID_SIGNATURES),$(Q)$(call cms_pqc_gen,chain,$(CMS_TEST_INTERMEDIATE_CA_CONFIG)))
	$(Q)openssl cms -sign -in $(DATADIR)/to-be-signed -out $(DATADIR)/signature-chain.cms \
		-signer $(DATADIR)/cms-chain-signer.cert.pem -inkey $(DATADIR)/cms-chain-signer.key.pem \
		$(call cms_pqc_signer,chain) -certfile $(DATADIR)/cms-intermediate.cert.pem -outform DER -nosmimecap -binary > /dev/null 2>&1
	$(Q)for s in $(CMS_TEST_CODESIGN); do \
		openssl req -new -newkey rsa:2048 -nodes \
			-keyout $(DATADIR)/cms-$$s.key.pem -out $(DATADIR)/cms-$$s.csr.pem \
			-subj "/CN=SWUpdate Test Signer $$s" > /dev/null 2>&1 && \
		openssl ca -batch -config $(CMS_TEST_CA_CONFIG) -extensions $${s}_cert \
			-in $(DATADIR)/cms-$$s.csr.pem -out $(DATADIR)/cms-$$s.cert.pem \
			-days 365 > /dev/null 2>&1 && \
		openssl cms -sign -in $(DATADIR)/to-be-signed -out $(DATADIR)/signature-$$s.cms \
			-signer $(DATADIR)/cms-$$s.cert.pem -inkey $(DATADIR)/cms-$$s.key.pem \
			$(call cms_pqc_signer,codesign) -outform DER -nosmimecap -binary > /dev/null 2>&1 || exit 1; \
	done
	$(Q)openssl ca -gencrl -config $(CMS_TEST_CA_CONFIG) \
		-out $(DATADIR)/cms-ca.crl.empty.pem > /dev/null 2>&1
	$(Q)openssl ca -gencrl -config $(CMS_TEST_INTERMEDIATE_CA_CONFIG) \
		-out $(DATADIR)/cms-intermediate.crl.empty.pem > /dev/null 2>&1
	$(Q)openssl ca -config $(CMS_TEST_CA_CONFIG) \
		-revoke $(DATADIR)/cms-signer.cert.pem > /dev/null 2>&1
	$(Q)openssl ca -gencrl -config $(CMS_TEST_CA_CONFIG) \
		-out $(DATADIR)/cms-ca.crl.pem > /dev/null 2>&1
	$(Q)openssl crl -in $(DATADIR)/cms-ca.crl.pem -out $(DATADIR)/cms-ca.crl.der \
		-outform DER > /dev/null 2>&1
	$(Q)openssl ca -config $(CMS_TEST_CA_CONFIG) \
		-revoke $(DATADIR)/cms-intermediate.cert.pem > /dev/null 2>&1
	$(Q)openssl ca -gencrl -config $(CMS_TEST_CA_CONFIG) \
		-out $(DATADIR)/cms-root.crl.pem > /dev/null 2>&1
	$(Q)cat $(DATADIR)/cms-root.crl.pem $(DATADIR)/cms-intermediate.crl.empty.pem > $(DATADIR)/cms-chain.crl.pem

ifeq ($(CONFIG_PKCS11),y)
$(obj)/test_crypt_pkcs11.o: $(DATADIR)/softshm

TOKEN_AES_KEY := dd020ce5ebd5c468556288d6a75169c88a5b335d9f569e30751c50401467d230
TOKEN_AES_IV := c1f390d21dd06118cbd333144a3318ca

.INTERMEDIATE: $(DATADIR)/softshm
$(DATADIR)/softshm: export SOFTHSM2_CONF=$(DATADIR)/token/softhsm.conf
$(DATADIR)/softshm: $(DATADIR)/token/softhsm.conf PREPARE_DATA
	$(if $(Q),@echo "  INIT     $@")
	$(Q)rm -rf $(DATADIR)/token/*/

	$(if $(Q),@echo "  GEN      $(DATADIR)/token/original.data")
	$(Q)openssl rand 131075 > $(DATADIR)/token/original.data

	$(if $(Q),@echo "  ENCRYPT  $(DATADIR)/token/original.data")
	$(Q)openssl enc -aes-256-cbc -in $(DATADIR)/token/original.data -out $(DATADIR)/token/encrypted.data -K $(TOKEN_AES_KEY) -iv $(TOKEN_AES_IV)
	$(Q)echo -n "$(TOKEN_AES_IV)" | xxd -p -r > $(DATADIR)/token/encrypted.data.iv

	$(if $(Q),@echo "  GEN      $(DATADIR)/token/small.data")
	$(Q)printf "1.2.3\n" > $(DATADIR)/token/small.data
	$(Q)openssl enc -aes-256-cbc -in $(DATADIR)/token/small.data -out $(DATADIR)/token/small.encrypted.data -K $(TOKEN_AES_KEY) -iv $(TOKEN_AES_IV)

	$(if $(Q),@echo "  IMPORT   $(DATADIR)/token/aes.key")
	$(Q)echo -n "$(TOKEN_AES_KEY)" | xxd -p -r > $(DATADIR)/token/aes.key
	$(Q)softhsm2-util --init-token --slot 0 --label "TestToken" --so-pin 123456 --pin 1234
	$(Q)softhsm2-util --import $(DATADIR)/token/aes.key --aes --token "TestToken" --label "AES key" --id A1B2 --pin 1234
endif

.PHONY: $(PHONY)
