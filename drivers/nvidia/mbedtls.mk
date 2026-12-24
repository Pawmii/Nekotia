# The NVIDIA module uses its own freestanding objects, not the userspace
# libmbedcrypto.a. Only the already pinned official source archive is accepted.
# A fresh checkout needs the same 3.6.2 archive acquired by ports/mbedtls.sh.
NEKO_MBEDTLS_SHA256 := 8b54fb9bcf4d5a7078028e0520acddefb7900b3e66fec7f7175bb5b7d85ccdca
NEKO_MBEDTLS_SRC := $(OUTPUTDIR)/mbedtls-source/mbedtls-3.6.2
NEKO_MBEDTLS_READY := $(NEKO_MBEDTLS_SRC)/.neko-ready
NEKO_MBEDTLS_LICENSE := $(NEKO_MBEDTLS_SRC)/LICENSE
NEKO_MBEDTLS_CONFIG := $(NEKO_NV)/spdm_os_config.h
NEKO_MBEDTLS_NAMES := aes block_cipher gcm md sha256 sha512 hkdf constant_time platform_util asn1parse base64 \
	asn1write x509 x509_crt oid pk pkparse pk_wrap pk_ecc bignum bignum_core bignum_mod bignum_mod_raw \
	rsa rsa_alt_helpers ecp ecp_curves ecp_curves_new ecdsa ecdh
NEKO_MBEDTLS_OBJS := $(addprefix $(OUTPUTDIR)/mbedtls-,$(addsuffix .o,$(NEKO_MBEDTLS_NAMES)))
NEKO_SPDM_OBJS := $(OUTPUTDIR)/spdm_os.o $(OUTPUTDIR)/spdm_x509_os.o $(NEKO_MBEDTLS_OBJS)
NEKO_SPDM_EXPORTS := neko_nv_spdm_check \
	libspdm_hmac_sha256_new libspdm_hmac_sha256_free libspdm_hmac_sha256_set_key \
	libspdm_hmac_sha256_update libspdm_hmac_sha256_final \
	libspdm_hmac_sha256_all libspdm_hmac_sha384_all \
	libspdm_hkdf_sha256_extract libspdm_hkdf_sha384_extract \
	libspdm_hkdf_sha256_expand libspdm_hkdf_sha384_expand \
	libspdm_aead_aes_gcm_encrypt libspdm_aead_aes_gcm_decrypt \
	libspdm_asn1_get_tag libspdm_encode_base64 libspdm_decode_base64 \
	libspdm_aead_gcm_prealloc libspdm_aead_free libspdm_aead_aes_gcm_encrypt_prealloc \
	libspdm_aead_aes_gcm_decrypt_prealloc \
	libspdm_sha256_new libspdm_sha256_free libspdm_sha256_init libspdm_sha256_update \
	libspdm_sha256_final libspdm_sha256_duplicate libspdm_sha256_hash_all \
	libspdm_sha384_new libspdm_sha384_free libspdm_sha384_init libspdm_sha384_update \
	libspdm_sha384_final libspdm_sha384_duplicate libspdm_sha384_hash_all \
	neko_nv_spdm_x509_check \
	libspdm_x509_get_subject_name libspdm_x509_get_issuer_name libspdm_x509_get_version \
	libspdm_x509_get_serial_number libspdm_x509_get_signature_algorithm libspdm_x509_get_extension_data \
	libspdm_x509_get_key_usage libspdm_x509_get_extended_key_usage libspdm_x509_get_extended_basic_constraints \
	libspdm_x509_get_validity libspdm_x509_set_date_time libspdm_x509_compare_date_time \
	libspdm_x509_get_cert_from_cert_chain \
	neko_nv_spdm_public_verify_check libspdm_ec_get_public_key_from_x509 libspdm_ec_free libspdm_ecdsa_verify \
	libspdm_rsa_get_public_key_from_x509 libspdm_rsa_free libspdm_rsa_pss_verify \
	neko_nv_spdm_ecdh_check libspdm_ec_new_by_nid libspdm_ec_generate_key libspdm_ec_compute_key
NEKO_SPDM_ROOTS := $(foreach fn,$(NEKO_SPDM_EXPORTS),-u $(fn))

$(NEKO_MBEDTLS_READY): $(NEKO_MBEDTLS_ARCHIVE) $(NEKO_NV)/mbedtls.mk
	@test -n "$(NEKO_MBEDTLS_ARCHIVE)" -a -f "$(NEKO_MBEDTLS_ARCHIVE)" || { echo "Missing pinned Mbed TLS 3.6.2 archive; see ports/mbedtls.sh" >&2; exit 1; }
	echo '$(NEKO_MBEDTLS_SHA256)  $(NEKO_MBEDTLS_ARCHIVE)' | sha256sum -c -
	mkdir -p $(OUTPUTDIR)/mbedtls-source
	tar -xjf "$(NEKO_MBEDTLS_ARCHIVE)" -C $(OUTPUTDIR)/mbedtls-source
	test -f "$(NEKO_MBEDTLS_LICENSE)"
	touch $@

NEKO_MBEDTLS_FLAGS := -I$(abspath $(NEKO_MBEDTLS_SRC))/include -I$(NEKO_NV) \
	-DMBEDTLS_CONFIG_FILE='"spdm_os_config.h"' -UMBEDTLS_USER_CONFIG_FILE
# Use the same x86-64 kernel execution conventions as the RM port.
NEKO_MBEDTLS_CCFLAGS := -std=gnu11 -O2 -ffreestanding -fno-pic -fno-common \
	-fno-stack-protector -fno-strict-aliasing -fno-omit-frame-pointer \
	-fno-asynchronous-unwind-tables -fno-unwind-tables -ffunction-sections -fdata-sections \
	-mno-red-zone -mcmodel=kernel -msoft-float -mno-sse -mno-sse2 -mno-mmx -mno-3dnow \
	-fcf-protection=none -mindirect-branch=thunk-inline -fstack-usage

$(OUTPUTDIR)/mbedtls-%.o: $(NEKO_MBEDTLS_READY) $(NEKO_MBEDTLS_CONFIG)
	$(CC) $(NEKO_MBEDTLS_CCFLAGS) $(NEKO_MBEDTLS_FLAGS) -c $(NEKO_MBEDTLS_SRC)/library/$*.c -o $@

$(OUTPUTDIR)/spdm_os.o: $(NEKO_NV)/spdm_os.c $(NEKO_NV)/spdm_os.h $(NEKO_MBEDTLS_CONFIG) $(NEKO_MBEDTLS_READY)
	$(CC) $(CFLAGS) $(NEKO_MBEDTLS_CCFLAGS) $(NEKO_MBEDTLS_FLAGS) \
		$(addprefix -I,$(LIBSPDM_INCLUDES)) $(addprefix -D,$(LIBSPDM_DEFINES)) \
		-Wall -Werror -c $< -o $@

$(OUTPUTDIR)/spdm_x509_os.o: $(NEKO_NV)/spdm_x509_os.c $(NEKO_NV)/spdm_x509_os.h $(NEKO_NV)/spdm_x509_public_test.h $(NEKO_NV)/spdm_public_verify_test.h $(NEKO_NV)/rng_os.h $(NEKO_MBEDTLS_CONFIG) $(NEKO_MBEDTLS_READY)
	$(CC) $(CFLAGS) $(NEKO_MBEDTLS_CCFLAGS) $(NEKO_MBEDTLS_FLAGS) \
		$(addprefix -I,$(LIBSPDM_INCLUDES)) $(addprefix -D,$(LIBSPDM_DEFINES)) \
		-Wall -Werror -c $< -o $@
