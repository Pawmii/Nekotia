// Defensive interoperability adapter: use established, source-pinned Mbed
// TLS APIs. No algorithm implementation here, no firmware trust changes, no
// key generation/entropy fallback, no deferred authentication.
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <base.h>
#include "library/cryptlib.h"
#include "nvspdm_cryptlib_extensions.h"
#include "mbedtls/md.h"
#include "mbedtls/hkdf.h"
#include "mbedtls/gcm.h"
#include "mbedtls/asn1.h"
#include "mbedtls/base64.h"
#include "mbedtls/platform_util.h"
#include "spdm_os.h"
#include "port.h"

void *neko_spdm_calloc(size_t count, size_t size)
{
    if (!count || !size || count > SIZE_MAX / size) return NULL;
    size_t bytes = count * size;
    void *p = neko_nv_alloc(bytes);
    if (p) memset(p, 0, bytes);
    return p;
}

void neko_spdm_free(void *memory)
{
    if (memory) neko_nv_free(memory);
}

// Documented Mbed TLS platform erase callback; no host libc dependency.
void mbedtls_platform_zeroize(void *memory, size_t size)
{
    volatile unsigned char *p = memory;
    while (size--) *p++ = 0;
}

static bool buffer_ok(const void *p, size_t n)
{
    return !n || (p && n - 1 <= UINTPTR_MAX - (uintptr_t)p);
}

static bool overlaps(const void *a, size_t an, const void *b, size_t bn)
{
    if (!an || !bn) return false;
    uintptr_t x = (uintptr_t)a, y = (uintptr_t)b;
    return x <= y ? y - x < an : x - y < bn;
}

static const uint8_t empty_byte;

typedef struct {
    mbedtls_md_context_t md;
    mbedtls_md_type_t type;
    bool hmac, active, finalized;
} DigestContext;

static DigestContext *digest_new(mbedtls_md_type_t type, bool hmac)
{
    DigestContext *c = neko_spdm_calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->type = type;
    c->hmac = hmac;
    mbedtls_md_init(&c->md);
    const mbedtls_md_info_t *info = mbedtls_md_info_from_type(type);
    if (!info || mbedtls_md_setup(&c->md, info, hmac) ||
        (!hmac && mbedtls_md_starts(&c->md))) {
        mbedtls_md_free(&c->md);
        mbedtls_platform_zeroize(c, sizeof(*c));
        neko_spdm_free(c);
        return NULL;
    }
    c->active = !hmac;
    return c;
}

static void digest_free(DigestContext *c)
{
    if (!c) return;
    mbedtls_md_free(&c->md);
    mbedtls_platform_zeroize(c, sizeof(*c));
    neko_spdm_free(c);
}

static bool matches(const DigestContext *c, mbedtls_md_type_t type, bool hmac)
{
    return c && c->type == type && c->hmac == hmac;
}

static void digest_end(DigestContext *c)
{
    mbedtls_md_free(&c->md);
    c->active = false;
    c->finalized = true;
}

static bool hash_init(DigestContext *c, mbedtls_md_type_t type)
{
    if (!matches(c, type, false)) return false;
    if (c->finalized) {
        mbedtls_md_init(&c->md);
        if (mbedtls_md_setup(&c->md, mbedtls_md_info_from_type(type), 0)) {
            digest_end(c);
            return false;
        }
    }
    c->finalized = false;
    c->active = mbedtls_md_starts(&c->md) == 0;
    if (!c->active) digest_end(c);
    return c->active;
}

static bool hash_duplicate(const DigestContext *src, DigestContext *dst, mbedtls_md_type_t type)
{
    if (!matches(src, type, false) || !matches(dst, type, false) ||
        !src->active || src->finalized || !dst->active || dst->finalized || src == dst)
        return false;
    dst->active = mbedtls_md_clone(&dst->md, &src->md) == 0;
    dst->finalized = false;
    if (!dst->active) digest_end(dst);
    return dst->active;
}

static bool digest_update(DigestContext *c, mbedtls_md_type_t type, bool hmac,
                          const void *data, size_t size)
{
    if (!matches(c, type, hmac) || !c->active || c->finalized)
        return false;
    if (!buffer_ok(data, size)) {
        digest_end(c);
        return false;
    }
    if (!size) return true;
    int r = hmac ? mbedtls_md_hmac_update(&c->md, data, size) :
                   mbedtls_md_update(&c->md, data, size);
    if (r) digest_end(c);
    return r == 0;
}

static bool digest_final(DigestContext *c, mbedtls_md_type_t type, bool hmac,
                         uint8_t *out, size_t length)
{
    if (!matches(c, type, hmac) || !c->active || c->finalized)
        return false;
    if (!buffer_ok(out, length)) {
        digest_end(c);
        return false;
    }
    uint8_t digest[64];
    int r = hmac ? mbedtls_md_hmac_finish(&c->md, digest) : mbedtls_md_finish(&c->md, digest);
    if (!r) memcpy(out, digest, length);
    mbedtls_platform_zeroize(digest, sizeof(digest));
    // Release/wipe digest and HMAC key storage at final, even on error.
    // An ordinary hash can be initialized again; a finalized HMAC cannot.
    digest_end(c);
    return r == 0;
}

static bool hash_all(mbedtls_md_type_t type, const void *data, size_t size,
                     uint8_t *out, size_t length)
{
    if (!buffer_ok(data, size) || !buffer_ok(out, length)) return false;
    uint8_t digest[64];
    int r = mbedtls_md(mbedtls_md_info_from_type(type), data ? data : &empty_byte, size, digest);
    if (!r) memcpy(out, digest, length);
    mbedtls_platform_zeroize(digest, sizeof(digest));
    return r == 0;
}

// Keep allocation/free and the complete ordinary SHA-2 lifecycle paired.
#define SHA_WRAPPERS(bits, type, length) \
void *libspdm_sha##bits##_new(void) { return digest_new(type, false); } \
void libspdm_sha##bits##_free(void *c) { if (matches(c, type, false)) digest_free(c); } \
bool libspdm_sha##bits##_init(void *c) { return hash_init(c, type); } \
bool libspdm_sha##bits##_duplicate(const void *a, void *b) { return hash_duplicate(a, b, type); } \
bool libspdm_sha##bits##_update(void *c, const void *d, size_t n) { return digest_update(c, type, false, d, n); } \
bool libspdm_sha##bits##_final(void *c, uint8_t *out) { return digest_final(c, type, false, out, length); } \
bool libspdm_sha##bits##_hash_all(const void *d, size_t n, uint8_t *out) { return hash_all(type, d, n, out, length); }

SHA_WRAPPERS(256, MBEDTLS_MD_SHA256, 32)
SHA_WRAPPERS(384, MBEDTLS_MD_SHA384, 48)

void *libspdm_hmac_sha256_new(void) { return digest_new(MBEDTLS_MD_SHA256, true); }
void libspdm_hmac_sha256_free(void *c)
{
    if (matches(c, MBEDTLS_MD_SHA256, true)) digest_free(c);
}
bool libspdm_hmac_sha256_set_key(void *ctx, const uint8_t *key, size_t size)
{
    DigestContext *c = ctx;
    if (!matches(c, MBEDTLS_MD_SHA256, true) || c->finalized) return false;
    if (!buffer_ok(key, size)) {
        digest_end(c);
        return false;
    }
    c->active = mbedtls_md_hmac_starts(&c->md, key ? key : &empty_byte, size) == 0;
    if (!c->active) digest_end(c);
    return c->active;
}
bool libspdm_hmac_sha256_update(void *c, const void *data, size_t size)
{
    return digest_update(c, MBEDTLS_MD_SHA256, true, data, size);
}
bool libspdm_hmac_sha256_final(void *c, uint8_t *out)
{
    return digest_final(c, MBEDTLS_MD_SHA256, true, out, 32);
}

// Exact libspdm 3.5.0 one-shot contract, using the established Mbed TLS HMAC
// API. The fixed-size digest is committed only after a successful library
// result. No custom HMAC or cloning of undocumented HMAC state.
static bool hmac_all(mbedtls_md_type_t type, const void *data, size_t size,
                     const uint8_t *key, size_t key_size, uint8_t *out)
{
    const mbedtls_md_info_t *md = mbedtls_md_info_from_type(type);
    size_t length = md ? mbedtls_md_get_size(md) : 0;
    uint8_t tmp[64] = {0};
    if (!length || length > sizeof(tmp) || !buffer_ok(data, size) ||
        !buffer_ok(key, key_size) || !buffer_ok(out, length)) return false;
    int r = mbedtls_md_hmac(md, key ? key : &empty_byte, key_size,
                            data ? data : &empty_byte, size, tmp);
    if (!r) memcpy(out, tmp, length);
    mbedtls_platform_zeroize(tmp, sizeof(tmp));
    return r == 0;
}
bool libspdm_hmac_sha256_all(const void *data, size_t size, const uint8_t *key,
                             size_t key_size, uint8_t *out)
{
    return hmac_all(MBEDTLS_MD_SHA256, data, size, key, key_size, out);
}
bool libspdm_hmac_sha384_all(const void *data, size_t size, const uint8_t *key,
                             size_t key_size, uint8_t *out)
{
    return hmac_all(MBEDTLS_MD_SHA384, data, size, key, key_size, out);
}

static bool hkdf_extract(mbedtls_md_type_t type, const uint8_t *ikm, size_t ikm_size,
                         const uint8_t *salt, size_t salt_size, uint8_t *prk, size_t prk_size)
{
    const mbedtls_md_info_t *md = mbedtls_md_info_from_type(type);
    size_t length = md ? mbedtls_md_get_size(md) : 0;
    uint8_t tmp[64] = {0};
    // Extract has exactly HashLen output (unlike Expand's variable size).
    if (!length || length > sizeof(tmp) || prk_size != length ||
        !buffer_ok(ikm, ikm_size) || !buffer_ok(salt, salt_size) ||
        !buffer_ok(prk, length)) return false;
    int r = mbedtls_hkdf_extract(md, salt, salt_size, ikm ? ikm : &empty_byte, ikm_size, tmp);
    if (!r) memcpy(prk, tmp, length);
    mbedtls_platform_zeroize(tmp, sizeof(tmp));
    return r == 0;
}
bool libspdm_hkdf_sha256_extract(const uint8_t *ikm, size_t ikm_size, const uint8_t *salt,
                                 size_t salt_size, uint8_t *prk, size_t prk_size)
{
    return hkdf_extract(MBEDTLS_MD_SHA256, ikm, ikm_size, salt, salt_size, prk, prk_size);
}
bool libspdm_hkdf_sha384_extract(const uint8_t *ikm, size_t ikm_size, const uint8_t *salt,
                                 size_t salt_size, uint8_t *prk, size_t prk_size)
{
    return hkdf_extract(MBEDTLS_MD_SHA384, ikm, ikm_size, salt, salt_size, prk, prk_size);
}

static bool hkdf_expand(mbedtls_md_type_t type, const uint8_t *prk, size_t prk_size,
                        const uint8_t *info, size_t info_size, uint8_t *out, size_t out_size)
{
    const mbedtls_md_info_t *md = mbedtls_md_info_from_type(type);
    size_t digest_size = md ? mbedtls_md_get_size(md) : 0;
    if (!digest_size || prk_size < digest_size || out_size > 255 * digest_size ||
        !out || !buffer_ok(prk, prk_size) || !buffer_ok(info, info_size) ||
        !buffer_ok(out, out_size))
        return false;
    // Derive into owned temporary storage; commit only on successful return.
    uint8_t dummy = 0;
    uint8_t *tmp = out_size ? neko_spdm_calloc(1, out_size) : &dummy;
    if (!tmp) return false;
    int r = mbedtls_hkdf_expand(md, prk, prk_size, info ? info : &empty_byte, info_size,
                                tmp, out_size);
    if (!r && out_size) memcpy(out, tmp, out_size);
    mbedtls_platform_zeroize(tmp, out_size);
    if (out_size) neko_spdm_free(tmp);
    return r == 0;
}
bool libspdm_hkdf_sha256_expand(const uint8_t *prk, size_t prk_size, const uint8_t *info,
                                 size_t info_size, uint8_t *out, size_t out_size)
{
    return hkdf_expand(MBEDTLS_MD_SHA256, prk, prk_size, info, info_size, out, out_size);
}
bool libspdm_hkdf_sha384_expand(const uint8_t *prk, size_t prk_size, const uint8_t *info,
                                 size_t info_size, uint8_t *out, size_t out_size)
{
    return hkdf_expand(MBEDTLS_MD_SHA384, prk, prk_size, info, info_size, out, out_size);
}

bool libspdm_aead_gcm_prealloc(void **context)
{
    if (!context) return false;
    *context = NULL;
    mbedtls_gcm_context *c = neko_spdm_calloc(1, sizeof(*c));
    if (!c) return false;
    mbedtls_gcm_init(c);
    *context = c;
    return true;
}
void libspdm_aead_free(void *context)
{
    if (!context) return;
    mbedtls_gcm_free(context);
    mbedtls_platform_zeroize(context, sizeof(mbedtls_gcm_context));
    neko_spdm_free(context);
}

static bool aead_buffers(void *context, const uint8_t *key, size_t key_size,
                         const uint8_t *iv, size_t iv_size, const uint8_t *aad, size_t aad_size,
                         const uint8_t *input, size_t size, const uint8_t *tag, size_t tag_size,
                         uint8_t *output, size_t *output_size)
{
    if (!output_size) return false;
    size_t capacity = *output_size;
    *output_size = 0;
    return context && (key_size == 16 || key_size == 32) && iv_size == 12 &&
           tag_size >= 12 && tag_size <= 16 && size <= capacity &&
           buffer_ok(key, key_size) && buffer_ok(iv, iv_size) && buffer_ok(aad, aad_size) &&
           buffer_ok(input, size) && buffer_ok(tag, tag_size) && buffer_ok(output, size);
}

bool libspdm_aead_aes_gcm_encrypt_prealloc(void *context,
        const uint8_t *key, size_t key_size, const uint8_t *iv, size_t iv_size,
        const uint8_t *aad, size_t aad_size, const uint8_t *input, size_t size,
        uint8_t *tag, size_t tag_size, uint8_t *output, size_t *output_size)
{
    if (!aead_buffers(context, key, key_size, iv, iv_size, aad, aad_size, input, size,
                      tag, tag_size, output, output_size) || overlaps(output, size, tag, tag_size))
        return false;
    uint8_t dummy = 0, mac[16];
    uint8_t *tmp = size ? neko_spdm_calloc(1, size) : &dummy;
    if (!tmp) return false;
    mbedtls_gcm_context *c = context;
    int r = mbedtls_gcm_setkey(c, MBEDTLS_CIPHER_ID_AES, key, (unsigned int)key_size * 8);
    if (!r)
        r = mbedtls_gcm_crypt_and_tag(c, MBEDTLS_GCM_ENCRYPT, size, iv, iv_size,
                                    aad ? aad : &empty_byte, aad_size,
                                    input ? input : &empty_byte, tmp, tag_size, mac);
    if (!r) {
        if (size) memcpy(output, tmp, size);
        memcpy(tag, mac, tag_size);
        *output_size = size;
    }
    mbedtls_platform_zeroize(mac, sizeof(mac));
    mbedtls_platform_zeroize(tmp, size);
    if (size) neko_spdm_free(tmp);
    mbedtls_gcm_free(c);
    mbedtls_gcm_init(c);
    return r == 0;
}

bool libspdm_aead_aes_gcm_decrypt_prealloc(void *context,
        const uint8_t *key, size_t key_size, const uint8_t *iv, size_t iv_size,
        const uint8_t *aad, size_t aad_size, const uint8_t *input, size_t size,
        const uint8_t *tag, size_t tag_size, uint8_t *output, size_t *output_size)
{
    if (!aead_buffers(context, key, key_size, iv, iv_size, aad, aad_size, input, size,
                      tag, tag_size, output, output_size))
        return false;
    uint8_t dummy = 0;
    uint8_t *tmp = size ? neko_spdm_calloc(1, size) : &dummy;
    if (!tmp) return false;
    mbedtls_gcm_context *c = context;
    int r = mbedtls_gcm_setkey(c, MBEDTLS_CIPHER_ID_AES, key, (unsigned int)key_size * 8);
    if (!r)
        r = mbedtls_gcm_auth_decrypt(c, size, iv, iv_size, aad ? aad : &empty_byte, aad_size,
                                     tag, tag_size, input ? input : &empty_byte, tmp);
    // Do not reveal tentative plaintext or set an output length on an auth error.
    if (!r) {
        if (size) memcpy(output, tmp, size);
        *output_size = size;
    }
    mbedtls_platform_zeroize(tmp, size);
    if (size) neko_spdm_free(tmp);
    mbedtls_gcm_free(c);
    mbedtls_gcm_init(c);
    return r == 0;
}

// The non-preallocated ABI uses the exact same authenticated GCM provider
// and quarantine rules. Its context is owned for the duration of one call.
bool libspdm_aead_aes_gcm_encrypt(const uint8_t *key, size_t key_size,
        const uint8_t *iv, size_t iv_size, const uint8_t *aad, size_t aad_size,
        const uint8_t *input, size_t size, uint8_t *tag, size_t tag_size,
        uint8_t *output, size_t *output_size)
{
    if (!output_size) return false;
    void *context = NULL;
    if (!libspdm_aead_gcm_prealloc(&context)) { *output_size = 0; return false; }
    bool ok = libspdm_aead_aes_gcm_encrypt_prealloc(context, key, key_size, iv, iv_size,
                   aad, aad_size, input, size, tag, tag_size, output, output_size);
    libspdm_aead_free(context);
    return ok;
}
bool libspdm_aead_aes_gcm_decrypt(const uint8_t *key, size_t key_size,
        const uint8_t *iv, size_t iv_size, const uint8_t *aad, size_t aad_size,
        const uint8_t *input, size_t size, const uint8_t *tag, size_t tag_size,
        uint8_t *output, size_t *output_size)
{
    if (!output_size) return false;
    void *context = NULL;
    if (!libspdm_aead_gcm_prealloc(&context)) { *output_size = 0; return false; }
    bool ok = libspdm_aead_aes_gcm_decrypt_prealloc(context, key, key_size, iv, iv_size,
                   aad, aad_size, input, size, tag, tag_size, output, output_size);
    libspdm_aead_free(context);
    return ok;
}

// Only an elementary ASN.1 tag/length primitive; parsing a tag is NOT
// certificate validation, key extraction or trust-chain verification.
bool libspdm_asn1_get_tag(uint8_t **ptr, const uint8_t *end, size_t *length, uint32_t tag)
{
    if (!ptr || !length || !*ptr || !end || tag > UINT8_MAX ||
        (tag & 0x1f) == 0x1f || overlaps(ptr, sizeof(*ptr), length, sizeof(*length)))
        return false;
    uintptr_t first = (uintptr_t)*ptr, last = (uintptr_t)end;
    if (first >= last || !buffer_ok(*ptr, last - first) ||
        overlaps(ptr, sizeof(*ptr), *ptr, last - first) ||
        overlaps(length, sizeof(*length), *ptr, last - first)) return false;
    uint8_t *cursor = *ptr;
    size_t parsed = 0;
    if (mbedtls_asn1_get_tag(&cursor, end, &parsed, (int)tag) ||
        (uintptr_t)cursor < first || (uintptr_t)cursor > last ||
        parsed > last - (uintptr_t)cursor) return false;
    *ptr = cursor;
    *length = parsed;
    return true;
}

// Preserve Mbed TLS's ordinary encode/decode buffer-size query contract.
// Stage only a bounded-by-capacity result; the destination remains untouched
// on malformed input, short buffer or allocation failure. No certificate
// policy or validity decision is made by this text conversion primitive.
static bool base64(bool encode, const uint8_t *src, uint8_t *dst, size_t size, size_t *length)
{
    if (!length || !buffer_ok(src, size)) return false;
    size_t capacity = *length;
    if ((dst && !buffer_ok(dst, capacity)) || overlaps(length, sizeof(*length), src, size) ||
        (dst && overlaps(length, sizeof(*length), dst, capacity))) return false;
    const uint8_t *input = src ? src : &empty_byte;
    size_t needed = 0;
    int r = encode ? mbedtls_base64_encode(NULL, 0, &needed, input, size) :
                     mbedtls_base64_decode(NULL, 0, &needed, input, size);
    if (!r && !needed) { *length = 0; return true; } // empty result
    if (r != MBEDTLS_ERR_BASE64_BUFFER_TOO_SMALL || !needed) { *length = 0; return false; }
    if (!dst || needed > capacity) { *length = needed; return false; }
    uint8_t *tmp = neko_spdm_calloc(1, needed);
    if (!tmp) { *length = 0; return false; }
    size_t written = 0;
    r = encode ? mbedtls_base64_encode(tmp, needed, &written, input, size) :
                 mbedtls_base64_decode(tmp, needed, &written, input, size);
    // Mbed TLS encodes a terminating NUL outside its returned character
    // count; decode has no implicit terminator. Match that exact convention.
    bool ok = r == 0 && written <= needed && (!encode || (written < needed && tmp[written] == 0));
    if (ok) memcpy(dst, tmp, written + (encode ? 1 : 0));
    *length = ok ? written : 0;
    mbedtls_platform_zeroize(tmp, needed);
    neko_spdm_free(tmp);
    return ok;
}
bool libspdm_encode_base64(const uint8_t *src, uint8_t *dst, size_t size, size_t *length)
{
    return base64(true, src, dst, size, length);
}
bool libspdm_decode_base64(const uint8_t *src, uint8_t *dst, size_t size, size_t *length)
{
    return base64(false, src, dst, size, length);
}

// libspdm_check_crypto_backend stays unresolved until a complete, vetted
// certificate/key/trust backend is available. These standard primitives
// alone never advertise an operational authenticated SPDM session.
// libspdm_random_bytes is supplied by the separate rng_os provider, whose
// native CPU source policy fails closed on ineligible or unavailable entropy.
// These interoperable crypto primitives never supply a timing/PRNG fallback.

// Fixed public known-answer vectors only, not device/session data. The
// expected values are independent of the module's Mbed TLS implementation.
static bool check_hashes(void)
{
    // FIPS 180-4 SHA-256/SHA-384 of "abc".
    static const uint8_t expected256[32] =
        "\xba\x78\x16\xbf\x8f\x01\xcf\xea\x41\x41\x40\xde\x5d\xae\x22\x23"
        "\xb0\x03\x61\xa3\x96\x17\x7a\x9c\xb4\x10\xff\x61\xf2\x00\x15\xad";
    static const uint8_t expected384[48] =
        "\xcb\x00\x75\x3f\x45\xa3\x5e\x8b\xb5\xa0\x3d\x69\x9a\xc6\x50\x07"
        "\x27\x2c\x32\xab\x0e\xde\xd1\x63\x1a\x8b\x60\x5a\x43\xff\x5b\xed"
        "\x80\x86\x07\x2b\xa1\xe7\xcc\x23\x58\xba\xec\xa1\x34\xc8\x25\xa7";
    uint8_t out[48], other[48];
    void *a = libspdm_sha256_new(), *b = libspdm_sha256_new();
    void *c = libspdm_sha384_new(), *d = libspdm_sha384_new();
    bool ok = a && b && c && d &&
        libspdm_sha256_init(a) && libspdm_sha256_update(a, "a", 1) &&
        libspdm_sha256_duplicate(a, b) && libspdm_sha256_update(a, "bc", 2) &&
        libspdm_sha256_update(b, "bc", 2) && libspdm_sha256_final(a, out) &&
        libspdm_sha256_final(b, other) && !memcmp(out, expected256, 32) &&
        !memcmp(other, expected256, 32) && !libspdm_sha256_update(a, "x", 1) &&
        libspdm_sha256_init(a) && libspdm_sha256_update(a, "abc", 3) &&
        libspdm_sha256_final(a, out) && !memcmp(out, expected256, 32) &&
        libspdm_sha256_hash_all("abc", 3, out) && !memcmp(out, expected256, 32) &&
        libspdm_sha384_init(c) && libspdm_sha384_update(c, "a", 1) &&
        libspdm_sha384_duplicate(c, d) && libspdm_sha384_update(c, "bc", 2) &&
        libspdm_sha384_update(d, "bc", 2) && libspdm_sha384_final(c, out) &&
        libspdm_sha384_final(d, other) && !memcmp(out, expected384, 48) &&
        !memcmp(other, expected384, 48) &&
        libspdm_sha384_hash_all("abc", 3, out) && !memcmp(out, expected384, 48);
    libspdm_sha256_free(a);
    libspdm_sha256_free(b);
    libspdm_sha384_free(c);
    libspdm_sha384_free(d);
    return ok;
}

static bool check_hmac(void)
{
    // RFC 4231 test case 1, HMAC-SHA256.
    static const uint8_t expected[32] =
        "\xb0\x34\x4c\x61\xd8\xdb\x38\x53\x5c\xa8\xaf\xce\xaf\x0b\xf1\x2b"
        "\x88\x1d\xc2\x00\xc9\x83\x3d\xa7\x26\xe9\x37\x6c\x2e\x32\xcf\xf7";
    uint8_t key[20], out[32];
    memset(key, 0x0b, sizeof(key));
    void *c = libspdm_hmac_sha256_new();
    bool ok = c && !libspdm_hmac_sha256_update(c, "Hi", 2) &&
        libspdm_hmac_sha256_set_key(c, key, sizeof(key)) &&
        libspdm_hmac_sha256_update(c, "Hi ", 3) &&
        libspdm_hmac_sha256_update(c, "There", 5) &&
        libspdm_hmac_sha256_final(c, out) && !memcmp(out, expected, sizeof(out)) &&
        !libspdm_hmac_sha256_final(c, out) && !libspdm_hmac_sha256_set_key(c, key, sizeof(key));
    libspdm_hmac_sha256_free(c);
    return ok;
}

static bool check_hkdf(void)
{
    // RFC 5869 test case 1 Expand, then the same public info and a sequential
    // 48-byte PRK checked using an independent OpenSSL HKDF-SHA384 Expand.
    static const uint8_t prk256[32] =
        "\x07\x77\x09\x36\x2c\x2e\x32\xdf\x0d\xdc\x3f\x0d\xc4\x7b\xba\x63"
        "\x90\xb6\xc7\x3b\xb5\x0f\x9c\x31\x22\xec\x84\x4a\xd7\xc2\xb3\xe5";
    static const uint8_t expected256[42] =
        "\x3c\xb2\x5f\x25\xfa\xac\xd5\x7a\x90\x43\x4f\x64\xd0\x36\x2f\x2a"
        "\x2d\x2d\x0a\x90\xcf\x1a\x5a\x4c\x5d\xb0\x2d\x56\xec\xc4\xc5\xbf"
        "\x34\x00\x72\x08\xd5\xb8\x87\x18\x58\x65";
    static const uint8_t expected384[64] =
        "\xa6\x53\x56\x5e\x36\x8b\x29\x12\x3c\xb5\x2e\xfa\xcc\x62\xc7\x52"
        "\xb1\x37\xe8\x66\xab\xd4\xdc\x38\xc2\x83\x09\x41\x78\xfd\xc8\xb2"
        "\x5a\x2b\x17\x46\x49\xbd\x76\x3d\x6f\xc5\xc4\xab\x2b\x2c\xd3\xe8"
        "\x38\xa3\x46\xb0\x4b\x62\x48\x37\x52\x53\x9e\xf2\x86\xee\xff\x75";
    static const uint8_t info[10] = "\xf0\xf1\xf2\xf3\xf4\xf5\xf6\xf7\xf8\xf9";
    uint8_t prk384[48], out[64];
    for (size_t i = 0; i < sizeof(prk384); ++i) prk384[i] = (uint8_t)i;
    memset(out, 0xa5, sizeof(out));
    if (libspdm_hkdf_sha256_expand(prk256, 1, info, sizeof(info), out, 42) ||
        libspdm_hkdf_sha256_expand(prk256, sizeof(prk256), NULL, 1, out, 42) ||
        libspdm_hkdf_sha256_expand(prk256, sizeof(prk256), info, sizeof(info), out, 8161) ||
        out[0] != 0xa5)
        return false;
    return libspdm_hkdf_sha256_expand(prk256, sizeof(prk256), info, sizeof(info), out, 42) &&
           !memcmp(out, expected256, 42) && out[42] == 0xa5 &&
           libspdm_hkdf_sha384_expand(prk384, sizeof(prk384), info, sizeof(info), out, 64) &&
           !memcmp(out, expected384, 64);
}

static bool check_gcm(bool negative)
{
    // NIST SP 800-38D/GCM known-answer cases with all-zero public test inputs.
    static const uint8_t cipher128[16] = "\x03\x88\xda\xce\x60\xb6\xa3\x92\xf3\x28\xc2\xb9\x71\xb2\xfe\x78";
    static const uint8_t tag128[16] = "\xab\x6e\x47\xd4\x2c\xec\x13\xbd\xf5\x3a\x67\xb2\x12\x57\xbd\xdf";
    static const uint8_t cipher256[16] = "\xce\xa7\x40\x3d\x4d\x60\x6b\x6e\x07\x4e\xc5\xd3\xba\xf3\x9d\x18";
    static const uint8_t tag256[16] = "\xd0\xd1\xc8\xa7\x99\x99\x6b\xf0\x26\x5b\x98\xb5\xd4\x8a\xb9\x19";
    uint8_t key[32] = {0}, iv[12] = {0}, plain[16] = {0};
    uint8_t out[16], tag[16], decrypt[16];
    void *c = NULL;
    if (!libspdm_aead_gcm_prealloc(&c)) return false;
    bool ok = true;
    for (size_t key_size = 16; key_size <= 32; key_size += 16) {
        size_t n = sizeof(out);
        if (!libspdm_aead_aes_gcm_encrypt_prealloc(c, key, key_size, iv, sizeof(iv), NULL, 0,
                                                   plain, sizeof(plain), tag, sizeof(tag), out, &n) ||
            n != sizeof(out) ||
            memcmp(out, key_size == 16 ? cipher128 : cipher256, sizeof(out)) ||
            memcmp(tag, key_size == 16 ? tag128 : tag256, sizeof(tag))) {
            ok = false;
            break;
        }
        n = sizeof(decrypt);
        if (!libspdm_aead_aes_gcm_decrypt_prealloc(c, key, key_size, iv, sizeof(iv), NULL, 0,
                                                   out, sizeof(out), tag, sizeof(tag), decrypt, &n) ||
            n != sizeof(decrypt) || memcmp(decrypt, plain, sizeof(plain))) {
            ok = false;
            break;
        }
        if (!negative) continue;
        // Corrupted tag must fail, return zero bytes and not publish plaintext.
        tag[0] ^= 1;
        memset(decrypt, 0xa5, sizeof(decrypt));
        n = sizeof(decrypt);
        if (libspdm_aead_aes_gcm_decrypt_prealloc(c, key, key_size, iv, sizeof(iv), NULL, 0,
                                                  out, sizeof(out), tag, sizeof(tag), decrypt, &n) || n) {
            ok = false;
            break;
        }
        for (size_t i = 0; i < sizeof(decrypt); ++i)
            if (decrypt[i] != 0xa5) ok = false;
        n = sizeof(out) - 1;
        if (libspdm_aead_aes_gcm_encrypt_prealloc(c, key, key_size, iv, sizeof(iv), NULL, 0,
                                                  plain, sizeof(plain), tag, sizeof(tag), out, &n) || n)
            ok = false;
    }
    // NIST GCM public test with nonempty AAD and a partial final block.
    static const uint8_t key_aad[16] =
        "\xfe\xff\xe9\x92\x86\x65\x73\x1c\x6d\x6a\x8f\x94\x67\x30\x83\x08";
    static const uint8_t iv_aad[12] =
        "\xca\xfe\xba\xbe\xfa\xce\xdb\xad\xde\xca\xf8\x88";
    static const uint8_t aad[20] =
        "\xfe\xed\xfa\xce\xde\xad\xbe\xef\xfe\xed\xfa\xce\xde\xad\xbe\xef"
        "\xab\xad\xda\xd2";
    static const uint8_t plain_aad[60] =
        "\xd9\x31\x32\x25\xf8\x84\x06\xe5\xa5\x59\x09\xc5\xaf\xf5\x26\x9a"
        "\x86\xa7\xa9\x53\x15\x34\xf7\xda\x2e\x4c\x30\x3d\x8a\x31\x8a\x72"
        "\x1c\x3c\x0c\x95\x95\x68\x09\x53\x2f\xcf\x0e\x24\x49\xa6\xb5\x25"
        "\xb1\x6a\xed\xf5\xaa\x0d\xe6\x57\xba\x63\x7b\x39";
    static const uint8_t cipher_aad[60] =
        "\x42\x83\x1e\xc2\x21\x77\x74\x24\x4b\x72\x21\xb7\x84\xd0\xd4\x9c"
        "\xe3\xaa\x21\x2f\x2c\x02\xa4\xe0\x35\xc1\x7e\x23\x29\xac\xa1\x2e"
        "\x21\xd5\x14\xb2\x54\x66\x93\x1c\x7d\x8f\x6a\x5a\xac\x84\xaa\x05"
        "\x1b\xa3\x0b\x39\x6a\x0a\xac\x97\x3d\x58\xe0\x91";
    static const uint8_t tag_aad[16] =
        "\x5b\xc9\x4f\xbc\x32\x21\xa5\xdb\x94\xfa\xe9\x5a\xe7\x12\x1a\x47";
    static const uint8_t tag_empty[16] =
        "\x58\xe2\xfc\xce\xfa\x7e\x30\x61\x36\x7f\x1d\x57\xa4\xe7\x45\x5a";
    uint8_t payload[60];
    size_t n = sizeof(payload);
    ok = ok && libspdm_aead_aes_gcm_encrypt_prealloc(c, key_aad, sizeof(key_aad), iv_aad, sizeof(iv_aad),
                          aad, sizeof(aad), plain_aad, sizeof(plain_aad), tag, sizeof(tag), payload, &n) &&
        n == sizeof(payload) && !memcmp(payload, cipher_aad, sizeof(payload)) &&
        !memcmp(tag, tag_aad, sizeof(tag));
    n = sizeof(payload);
    // The quarantine allocation also permits the usual in-place API safely.
    ok = ok && libspdm_aead_aes_gcm_decrypt_prealloc(c, key_aad, sizeof(key_aad), iv_aad, sizeof(iv_aad),
                          aad, sizeof(aad), payload, sizeof(payload), tag, sizeof(tag), payload, &n) &&
        n == sizeof(payload) && !memcmp(payload, plain_aad, sizeof(payload));
    n = 0;
    ok = ok && libspdm_aead_aes_gcm_encrypt_prealloc(c, key, 16, iv, sizeof(iv),
                          NULL, 0, NULL, 0, tag, sizeof(tag), NULL, &n) && !n &&
        !memcmp(tag, tag_empty, sizeof(tag));
    n = 0;
    ok = ok && libspdm_aead_aes_gcm_decrypt_prealloc(c, key, 16, iv, sizeof(iv),
                          NULL, 0, NULL, 0, tag, sizeof(tag), NULL, &n) && !n;
    libspdm_aead_free(c);
    return ok;
}

static bool unchanged(const uint8_t *bytes, size_t length, uint8_t marker)
{
    for (size_t i = 0; i < length; ++i) if (bytes[i] != marker) return false;
    return true;
}

static bool check_hmac_all_extract(bool negative)
{
    // RFC 4231 case 1 for both one-shot HMACs. SHA-384 Extract with the
    // same public IKM/salt has the specified RFC 4231 HMAC result.
    static const uint8_t hmac256[32] =
        "\xb0\x34\x4c\x61\xd8\xdb\x38\x53\x5c\xa8\xaf\xce\xaf\x0b\xf1\x2b"
        "\x88\x1d\xc2\x00\xc9\x83\x3d\xa7\x26\xe9\x37\x6c\x2e\x32\xcf\xf7";
    static const uint8_t hmac384[48] =
        "\xaf\xd0\x39\x44\xd8\x48\x95\x62\x6b\x08\x25\xf4\xab\x46\x90\x7f"
        "\x15\xf9\xda\xdb\xe4\x10\x1e\xc6\x82\xaa\x03\x4c\x7c\xeb\xc5\x9c"
        "\xfa\xea\x9e\xa9\x07\x6e\xde\x7f\x4a\xf1\x52\xe8\xb2\xfa\x9c\xb6";
    // RFC 5869 test case 1 and case 3 Extract (including omitted salt).
    static const uint8_t prk256[32] =
        "\x07\x77\x09\x36\x2c\x2e\x32\xdf\x0d\xdc\x3f\x0d\xc4\x7b\xba\x63"
        "\x90\xb6\xc7\x3b\xb5\x0f\x9c\x31\x22\xec\x84\x4a\xd7\xc2\xb3\xe5";
    static const uint8_t prk_empty_salt[32] =
        "\x19\xef\x24\xa3\x2c\x71\x7b\x16\x7f\x33\xa9\x1d\x6f\x64\x8b\xdf"
        "\x96\x59\x67\x76\xaf\xdb\x63\x77\xac\x43\x4c\x1c\x29\x3c\xcb\x04";
    uint8_t key[22], salt[13], out[64];
    memset(key, 0x0b, sizeof(key));
    for (size_t i = 0; i < sizeof(salt); ++i) salt[i] = (uint8_t)i;
    memset(out, 0xa5, sizeof(out));
    if (!libspdm_hmac_sha256_all("Hi There", 8, key, 20, out) || memcmp(out, hmac256, 32) ||
        !unchanged(out + 32, sizeof(out) - 32, 0xa5) ||
        !libspdm_hmac_sha384_all("Hi There", 8, key, 20, out) || memcmp(out, hmac384, 48) ||
        !unchanged(out + 48, sizeof(out) - 48, 0xa5) ||
        !libspdm_hkdf_sha256_extract(key, sizeof(key), salt, sizeof(salt), out, 32) || memcmp(out, prk256, 32) ||
        !libspdm_hkdf_sha256_extract(key, sizeof(key), NULL, 0, out, 32) || memcmp(out, prk_empty_salt, 32) ||
        !libspdm_hkdf_sha384_extract((const uint8_t *)"Hi There", 8, key, 20, out, 48) ||
        memcmp(out, hmac384, 48) || !unchanged(out + 48, sizeof(out) - 48, 0xa5)) return false;
    if (!negative) return true;
    memset(out, 0xa5, sizeof(out));
    if (libspdm_hmac_sha256_all(NULL, 1, key, sizeof(key), out) ||
        libspdm_hmac_sha384_all("a", 1, NULL, 1, out) ||
        libspdm_hkdf_sha256_extract(key, sizeof(key), salt, sizeof(salt), out, 31) ||
        libspdm_hkdf_sha384_extract(key, sizeof(key), NULL, 1, out, 48) ||
        libspdm_hkdf_sha384_extract(key, sizeof(key), salt, sizeof(salt), out, 49) ||
        !unchanged(out, sizeof(out), 0xa5)) return false;
    // Exercise the actual erase hook on public scratch bytes.
    mbedtls_platform_zeroize(out, sizeof(out));
    return unchanged(out, sizeof(out), 0);
}

static bool check_gcm_nonprealloc(bool negative)
{
    // Standard NIST GCM public zero-key/IV/input case, using the one-shot
    // ABI instead of the preallocated one. No vendor/session data.
    static const uint8_t cipher[16] = "\x03\x88\xda\xce\x60\xb6\xa3\x92\xf3\x28\xc2\xb9\x71\xb2\xfe\x78";
    static const uint8_t expected_tag[16] = "\xab\x6e\x47\xd4\x2c\xec\x13\xbd\xf5\x3a\x67\xb2\x12\x57\xbd\xdf";
    uint8_t key[16] = {0}, iv[12] = {0}, plain[16] = {0}, out[16], tag[16], recovered[16];
    size_t n = sizeof(out);
    if (!libspdm_aead_aes_gcm_encrypt(key, sizeof(key), iv, sizeof(iv), NULL, 0,
                                     plain, sizeof(plain), tag, sizeof(tag), out, &n) ||
        n != sizeof(out) || memcmp(out, cipher, sizeof(out)) || memcmp(tag, expected_tag, sizeof(tag))) return false;
    n = sizeof(recovered);
    if (!libspdm_aead_aes_gcm_decrypt(key, sizeof(key), iv, sizeof(iv), NULL, 0,
                                     out, sizeof(out), tag, sizeof(tag), recovered, &n) ||
        n != sizeof(recovered) || memcmp(recovered, plain, sizeof(plain))) return false;
    if (!negative) return true;
    tag[0] ^= 1;
    memset(recovered, 0xa5, sizeof(recovered));
    n = sizeof(recovered);
    if (libspdm_aead_aes_gcm_decrypt(key, sizeof(key), iv, sizeof(iv), NULL, 0,
                                     out, sizeof(out), tag, sizeof(tag), recovered, &n) || n ||
        !unchanged(recovered, sizeof(recovered), 0xa5)) return false;
    memset(out, 0xa5, sizeof(out));
    memset(tag, 0x5a, sizeof(tag));
    n = sizeof(out) - 1;
    return !libspdm_aead_aes_gcm_encrypt(key, sizeof(key), iv, sizeof(iv), NULL, 0,
                                        plain, sizeof(plain), tag, sizeof(tag), out, &n) && !n &&
           unchanged(out, sizeof(out), 0xa5) && unchanged(tag, sizeof(tag), 0x5a);
}

static bool check_encodings(bool negative)
{
    // RFC 4648 public base64 examples; elementary DER SEQUENCE(INTEGER 5).
    // These objects are not certificates and have no trust semantics.
    static const uint8_t text[] = "foo";
    static const uint8_t encoded[] = "Zm9v";
    uint8_t out[8], decoded[8];
    memset(out, 0xa5, sizeof(out));
    memset(decoded, 0xa5, sizeof(decoded));
    size_t n = 0;
    if (libspdm_encode_base64(text, NULL, 3, &n) || n != sizeof(encoded)) return false;
    n = sizeof(out);
    if (!libspdm_encode_base64(text, out, 3, &n) || n != 4 || memcmp(out, encoded, sizeof(encoded)) ||
        !unchanged(out + sizeof(encoded), sizeof(out) - sizeof(encoded), 0xa5)) return false;
    n = 0;
    if (libspdm_decode_base64(encoded, NULL, 4, &n) || n != 3) return false;
    n = sizeof(decoded);
    if (!libspdm_decode_base64(encoded, decoded, 4, &n) || n != 3 || memcmp(decoded, text, 3) ||
        !unchanged(decoded + 3, sizeof(decoded) - 3, 0xa5)) return false;
    n = sizeof(decoded);
    if (!libspdm_decode_base64((const uint8_t *)"Zg==", decoded, 4, &n) || n != 1 || decoded[0] != 'f') return false;
    n = sizeof(out);
    if (!libspdm_encode_base64(NULL, out, 0, &n) || n) return false;
    uint8_t der[] = {0x30, 0x03, 0x02, 0x01, 0x05};
    uint8_t *cursor = der;
    n = 0;
    if (!libspdm_asn1_get_tag(&cursor, der + sizeof(der), &n, 0x30) || n != 3 || cursor != der + 2 ||
        !libspdm_asn1_get_tag(&cursor, der + sizeof(der), &n, 0x02) || n != 1 || cursor != der + 4 || *cursor != 5)
        return false;
    if (!negative) return true;
    // Capacity and malformed-input failures cannot publish a partial result.
    memset(out, 0xa5, sizeof(out));
    n = 4;
    if (libspdm_encode_base64(text, out, 3, &n) || n != 5 || !unchanged(out, sizeof(out), 0xa5)) return false;
    n = 2;
    if (libspdm_decode_base64(encoded, out, 4, &n) || n != 3 || !unchanged(out, sizeof(out), 0xa5)) return false;
    n = sizeof(out);
    if (libspdm_decode_base64((const uint8_t *)"%?==", out, 4, &n) || n || !unchanged(out, sizeof(out), 0xa5)) return false;
    cursor = der;
    n = 123;
    if (libspdm_asn1_get_tag(&cursor, der + sizeof(der), &n, 0x02) || cursor != der || n != 123 ||
        libspdm_asn1_get_tag(&cursor, der + 2, &n, 0x30) || cursor != der || n != 123 ||
        libspdm_asn1_get_tag(&cursor, der + sizeof(der), &n, 0x100) || cursor != der || n != 123) return false;
    uint8_t malformed[] = {0x30, 0x82, 0x01};
    cursor = malformed;
    return !libspdm_asn1_get_tag(&cursor, malformed + sizeof(malformed), &n, 0x30) && cursor == malformed && n == 123;
}

// Positive vector path used by the host-only allocation-failure harness. Its
// successful operations must not become success if any allocation fails.
int neko_nv_spdm_check_vectors(void)
{
    return check_hashes() && check_hmac() && check_hkdf() && check_gcm(false) &&
           check_hmac_all_extract(false) && check_gcm_nonprealloc(false) && check_encodings(false);
}

int neko_nv_spdm_check(void)
{
    return check_hashes() && check_hmac() && check_hkdf() && check_gcm(true) &&
           check_hmac_all_extract(true) && check_gcm_nonprealloc(true) && check_encodings(true);
}
