#pragma once
#include <stddef.h>

// Minimal Mbed TLS 3.6.2 kernel configuration for the standard primitives
// needed by the portable libspdm ABI. No OS I/O, entropy fallback, TLS,
// certificate trust validation, hardware instruction dispatch, or userspace allocator.
#define MBEDTLS_PLATFORM_C
#define MBEDTLS_PLATFORM_MEMORY
#define MBEDTLS_PLATFORM_NO_STD_FUNCTIONS
#define MBEDTLS_PLATFORM_CALLOC_MACRO neko_spdm_calloc
#define MBEDTLS_PLATFORM_FREE_MACRO neko_spdm_free
#define MBEDTLS_PLATFORM_ZEROIZE_ALT
#define MBEDTLS_MD_C
#define MBEDTLS_SHA256_C
#define MBEDTLS_SHA384_C
#define MBEDTLS_SHA512_C
#define MBEDTLS_HKDF_C
#define MBEDTLS_AES_C
#define MBEDTLS_AES_ROM_TABLES
#define MBEDTLS_GCM_C
#define MBEDTLS_BASE64_C
#define MBEDTLS_ASN1_PARSE_C

// Official DER/X.509 parser and public verification dependencies. ECDHE
// uses the separate approved native entropy ABI, never a Mbed TLS OS
// entropy fallback. No certificate trust/clock or signing callback.
#define MBEDTLS_ASN1_WRITE_C
#define MBEDTLS_BIGNUM_C
// Official portable MPI division: kernel does not supply compiler __udivti3.
#define MBEDTLS_NO_UDBL_DIVISION
#define MBEDTLS_MPI_MAX_SIZE 512
#define MBEDTLS_OID_C
#define MBEDTLS_PK_C
#define MBEDTLS_PK_PARSE_C
#define MBEDTLS_RSA_C
#define MBEDTLS_PKCS1_V15
#define MBEDTLS_PKCS1_V21
#define MBEDTLS_ECP_C
#define MBEDTLS_ECP_DP_SECP256R1_ENABLED
#define MBEDTLS_ECP_DP_SECP384R1_ENABLED
#define MBEDTLS_ECP_DP_SECP521R1_ENABLED
#define MBEDTLS_ECDSA_C
#define MBEDTLS_ECDH_C
#define MBEDTLS_X509_USE_C
#define MBEDTLS_X509_CRT_PARSE_C
#define MBEDTLS_X509_RSASSA_PSS_SUPPORT
#define MBEDTLS_X509_REMOVE_INFO
// x509.c still compiles standalone human-readable formatting functions.
// They are not part of the parser ABI and must be discarded by the rooted
// freestanding link. Deliberately no implementation: if one becomes live,
// link fails rather than silently using host libc or a fake formatter.
#define MBEDTLS_PLATFORM_SNPRINTF_MACRO neko_x509_info_snprintf_unavailable
int neko_x509_info_snprintf_unavailable(char *buffer, size_t size, const char *format, ...);

void *neko_spdm_calloc(size_t count, size_t size);
void neko_spdm_free(void *memory);
