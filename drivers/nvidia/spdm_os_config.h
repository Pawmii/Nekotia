#pragma once
#include <stddef.h>

// Minimal Mbed TLS 3.6.2 kernel configuration for the standard primitives
// needed by the portable libspdm ABI. No OS I/O, entropy fallback, TLS,
// certificate validation, hardware instruction dispatch, or userspace allocator.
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

void *neko_spdm_calloc(size_t count, size_t size);
void neko_spdm_free(void *memory);
