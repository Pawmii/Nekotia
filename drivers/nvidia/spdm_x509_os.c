// Bounded public DER/X.509 parsing and accessor ABI for pinned libspdm 3.5.0.
// A successful parse/metadata query is NOT certificate trust, signature,
// validity-at-current-time or device authentication. No private key API.
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <base.h>
#include "library/cryptlib.h"
#include "mbedtls/asn1.h"
#include "mbedtls/oid.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/ecp.h"
#include "mbedtls/ecdsa.h"
#include "mbedtls/ecdh.h"
#include "mbedtls/constant_time.h"
#include "mbedtls/rsa.h"
#include "mbedtls/platform_util.h"
// Exact declarations from 3.6.2 library/x509_internal.h for two official
// syntax helpers. Keep the adapter on public certificate fields; importing
// that entire internal header would require unrelated private PK access.
// Neither helper performs wallclock or trust verification.
_Static_assert(MBEDTLS_VERSION_NUMBER == 0x03060200, "review pinned X.509 parser API");
extern int mbedtls_x509_get_time(unsigned char **p, const unsigned char *end, mbedtls_x509_time *t);
extern int mbedtls_x509_get_key_usage(unsigned char **p, const unsigned char *end, unsigned int *key_usage);
#include "spdm_x509_os.h"
#include "rng_os.h"
#include "spdm_x509_public_test.h"
#include "spdm_public_verify_test.h"

#define MAX_CERT_BYTES LIBSPDM_MAX_CERT_CHAIN_SIZE
#define MAX_EXTENSIONS 64u
#define MAX_CERT_COUNT 32u
_Static_assert(MAX_CERT_BYTES == 0x1000, "review pinned certificate chain cap");

static bool buffer_ok(const void *p, size_t n)
{
    return !n || (p && n - 1 <= UINTPTR_MAX - (uintptr_t)p);
}
static bool overlaps(const void *a, size_t an, const void *b, size_t bn)
{
    if (!an || !bn || !a || !b) return false;
    uintptr_t x = (uintptr_t)a, y = (uintptr_t)b;
    return x <= y ? y - x < an : x - y < bn;
}
static bool in_cert(const mbedtls_x509_crt *crt, const uint8_t *p, size_t n)
{
    if (!n) return true;
    uintptr_t a = (uintptr_t)crt->raw.p, b = (uintptr_t)p;
    return p && b >= a && b - a <= crt->raw.len && n <= crt->raw.len - (b - a);
}

// OID content is a sequence of base-128 subidentifiers. This is just the
// DER framing check (no numeric evaluation; no crypto implementation).
static bool oid_well_formed(const uint8_t *p, size_t n)
{
    if (!p || !n || n > MAX_CERT_BYTES || !buffer_ok(p, n)) return false;
    bool first = true;
    for (size_t i = 0; i < n; ++i) {
        if (first && p[i] == 0x80) return false; // nonminimal leading zero
        first = !(p[i] & 0x80);
    }
    return first; // each subidentifier ended
}

static bool tag(uint8_t **p, const uint8_t *end, size_t *n, int expected)
{
    return *p < end && mbedtls_asn1_get_tag(p, end, n, expected) == 0 &&
           *p <= end && *n <= (size_t)(end - *p);
}

typedef struct {
    const uint8_t *oid;
    size_t oid_size;
    const uint8_t *data;
    size_t data_size;
    bool critical;
} Extension;

static bool read_extension(uint8_t **cursor, const uint8_t *end, Extension *ext)
{
    uint8_t *p = *cursor;
    size_t n;
    if (!tag(&p, end, &n, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE)) return false;
    const uint8_t *limit = p + n;
    if (!tag(&p, limit, &n, MBEDTLS_ASN1_OID) || !oid_well_formed(p, n)) return false;
    *ext = (Extension){.oid = p, .oid_size = n};
    p += n;
    if (p < limit && *p == MBEDTLS_ASN1_BOOLEAN) {
        int critical = 0;
        if (mbedtls_asn1_get_bool(&p, limit, &critical) != 0) return false;
        ext->critical = critical != 0;
    }
    if (!tag(&p, limit, &n, MBEDTLS_ASN1_OCTET_STRING) || p + n != limit) return false;
    ext->data = p;
    ext->data_size = n;
    *cursor = p + n;
    return true;
}

// The official parser validates known extension syntax and rejects
// unsupported critical extensions. In addition reject duplicate OIDs even
// if an unknown/noncritical one was not retained in its parsed ext_types.
// Work is bounded by the DER cap and the maximum extension count. No
// acceptance callback is supplied to skip a failed critical extension.
static bool extension_sequence(uint8_t *raw, size_t size,
                               uint8_t **begin, const uint8_t **end)
{
    *begin = NULL;
    *end = NULL;
    if (!size) return true;
    if (!raw || size > MAX_CERT_BYTES || !buffer_ok(raw, size)) return false;
    uint8_t *p = raw;
    const uint8_t *limit = raw + size;
    size_t n;
    if (!tag(&p, limit, &n, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) ||
        !n || p + n != limit) return false;
    uint8_t *first = p;
    unsigned count = 0;
    while (p < limit) {
        uint8_t *start = p;
        Extension item;
        if (++count > MAX_EXTENSIONS || !read_extension(&p, limit, &item)) return false;
        for (uint8_t *prior = first; prior < start;) {
            Extension previous;
            if (!read_extension(&prior, start, &previous) ||
                (previous.oid_size == item.oid_size && !memcmp(previous.oid, item.oid, item.oid_size)))
                return false;
        }
    }
    *begin = first;
    *end = limit;
    return p == limit;
}

static void cert_free(mbedtls_x509_crt *crt)
{
    if (!crt) return;
    mbedtls_x509_crt_free(crt);
    mbedtls_platform_zeroize(crt, sizeof(*crt));
    neko_spdm_free(crt);
}

static mbedtls_x509_crt *cert_parse(const uint8_t *cert, size_t size)
{
    if (!cert || !size || size > MAX_CERT_BYTES || !buffer_ok(cert, size)) return NULL;
    mbedtls_x509_crt *crt = neko_spdm_calloc(1, sizeof(*crt));
    if (!crt) return NULL;
    mbedtls_x509_crt_init(crt);
    uint8_t *begin;
    const uint8_t *end;
    // Copy into owned parser storage. No tolerance of trailing bytes or a
    // partial certificate, and no trust-chain/clock verification in this API.
    if (mbedtls_x509_crt_parse_der(crt, cert, size) != 0 || !crt->raw.p ||
        crt->raw.len != size || crt->next || crt->version < 1 || crt->version > 3 ||
        !in_cert(crt, crt->v3_ext.p, crt->v3_ext.len) ||
        !extension_sequence(crt->v3_ext.p, crt->v3_ext.len, &begin, &end)) {
        cert_free(crt);
        return NULL;
    }
    return crt;
}

static bool find_extension(const mbedtls_x509_crt *crt, const uint8_t *oid, size_t oid_size,
                           Extension *result)
{
    *result = (Extension){0};
    if (!oid_well_formed(oid, oid_size) || !in_cert(crt, crt->v3_ext.p, crt->v3_ext.len)) return false;
    if (!crt->v3_ext.len) return true;
    uint8_t *p = crt->v3_ext.p;
    const uint8_t *end = p + crt->v3_ext.len;
    size_t n;
    if (!tag(&p, end, &n, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) || p + n != end) return false;
    while (p < end) {
        Extension item;
        if (!read_extension(&p, end, &item)) return false;
        // cert_parse already proved OID uniqueness and complete bounds.
        if (item.oid_size == oid_size && !memcmp(item.oid, oid, oid_size)) *result = item;
    }
    return true;
}

// The size parameter is in/out per cryptlib_cert.h: required capacity on a
// short buffer, zero on invalid/absent field, bytes written on success. Never
// write a partial value, and never alias the certificate/size metadata.
static bool output_args(const uint8_t *cert, size_t cert_size, uint8_t *out, size_t *length)
{
    if (!length || (out && !buffer_ok(out, *length)) ||
        (cert && !buffer_ok(cert, cert_size)) ||
        overlaps(length, sizeof(*length), cert, cert_size) ||
        overlaps(length, sizeof(*length), out, out ? *length : 0) ||
        overlaps(out, out ? *length : 0, cert, cert_size)) return false;
    return true;
}
static bool commit_bytes(const uint8_t *data, size_t size, uint8_t *out, size_t *length)
{
    size_t capacity = *length;
    *length = size;
    if (!size) return true;
    if (!out || capacity < size) return false;
    memcpy(out, data, size);
    return true;
}

typedef enum { Subject, Issuer, Serial, SigOid } CertField;
static bool field(const uint8_t *cert, size_t size, uint8_t *out, size_t *length, CertField wanted)
{
    if (!output_args(cert, size, out, length)) return false;
    mbedtls_x509_crt *crt = cert_parse(cert, size);
    if (!crt) { *length = 0; return false; }
    mbedtls_x509_buf value = {0};
    switch (wanted) {
        case Subject: if (crt->subject.oid.len) value = crt->subject_raw; break;
        case Issuer: if (crt->issuer.oid.len) value = crt->issuer_raw; break;
        case Serial: value = crt->serial; break;
        case SigOid: value = crt->sig_oid; break;
    }
    bool ok = in_cert(crt, value.p, value.len);
    if (ok) ok = commit_bytes(value.p, value.len, out, length);
    else *length = 0;
    cert_free(crt);
    return ok;
}
bool libspdm_x509_get_subject_name(const uint8_t *cert, size_t size, uint8_t *out, size_t *length)
{ return field(cert, size, out, length, Subject); }
bool libspdm_x509_get_issuer_name(const uint8_t *cert, size_t size, uint8_t *out, size_t *length)
{ return field(cert, size, out, length, Issuer); }
bool libspdm_x509_get_serial_number(const uint8_t *cert, size_t size, uint8_t *out, size_t *length)
{ return field(cert, size, out, length, Serial); }
bool libspdm_x509_get_signature_algorithm(const uint8_t *cert, size_t size, uint8_t *out, size_t *length)
{ return field(cert, size, out, length, SigOid); }
bool libspdm_x509_get_version(const uint8_t *cert, size_t size, size_t *version)
{
    if (!version || overlaps(version, sizeof(*version), cert, size)) return false;
    mbedtls_x509_crt *crt = cert_parse(cert, size);
    if (!crt) return false;
    *version = (size_t)crt->version - 1; // libspdm expects encoded v3 == 2
    cert_free(crt);
    return true;
}

bool libspdm_x509_get_extension_data(const uint8_t *cert, size_t size, const uint8_t *oid,
                                    size_t oid_size, uint8_t *out, size_t *length)
{
    if (!output_args(cert, size, out, length) || overlaps(length, sizeof(*length), oid, oid_size) ||
        overlaps(out, out ? *length : 0, oid, oid_size)) return false;
    if (!oid_well_formed(oid, oid_size)) { *length = 0; return false; }
    mbedtls_x509_crt *crt = cert_parse(cert, size);
    if (!crt) { *length = 0; return false; }
    Extension ext;
    bool ok = find_extension(crt, oid, oid_size, &ext) && in_cert(crt, ext.data, ext.data_size);
    if (ok) ok = commit_bytes(ext.data, ext.data_size, out, length);
    else *length = 0;
    cert_free(crt);
    return ok;
}
bool libspdm_x509_get_extended_key_usage(const uint8_t *cert, size_t size, uint8_t *out, size_t *length)
{
    return libspdm_x509_get_extension_data(cert, size, (const uint8_t *)MBEDTLS_OID_EXTENDED_KEY_USAGE,
                                           sizeof(MBEDTLS_OID_EXTENDED_KEY_USAGE) - 1, out, length);
}
bool libspdm_x509_get_extended_basic_constraints(const uint8_t *cert, size_t size, uint8_t *out, size_t *length)
{
    return libspdm_x509_get_extension_data(cert, size, (const uint8_t *)MBEDTLS_OID_BASIC_CONSTRAINTS,
                                           sizeof(MBEDTLS_OID_BASIC_CONSTRAINTS) - 1, out, length);
}
_Static_assert(MBEDTLS_X509_KU_DIGITAL_SIGNATURE == LIBSPDM_CRYPTO_X509_KU_DIGITAL_SIGNATURE &&
               MBEDTLS_X509_KU_NON_REPUDIATION == LIBSPDM_CRYPTO_X509_KU_NON_REPUDIATION &&
               MBEDTLS_X509_KU_KEY_ENCIPHERMENT == LIBSPDM_CRYPTO_X509_KU_KEY_ENCIPHERMENT &&
               MBEDTLS_X509_KU_DATA_ENCIPHERMENT == LIBSPDM_CRYPTO_X509_KU_DATA_ENCIPHERMENT &&
               MBEDTLS_X509_KU_KEY_AGREEMENT == LIBSPDM_CRYPTO_X509_KU_KEY_AGREEMENT &&
               MBEDTLS_X509_KU_KEY_CERT_SIGN == LIBSPDM_CRYPTO_X509_KU_KEY_CERT_SIGN &&
               MBEDTLS_X509_KU_CRL_SIGN == LIBSPDM_CRYPTO_X509_KU_CRL_SIGN &&
               MBEDTLS_X509_KU_ENCIPHER_ONLY == LIBSPDM_CRYPTO_X509_KU_ENCIPHER_ONLY &&
               MBEDTLS_X509_KU_DECIPHER_ONLY == LIBSPDM_CRYPTO_X509_KU_DECIPHER_ONLY,
               "review pinned bit order");
bool libspdm_x509_get_key_usage(const uint8_t *cert, size_t size, size_t *usage)
{
    if (!usage || overlaps(usage, sizeof(*usage), cert, size)) return false;
    mbedtls_x509_crt *crt = cert_parse(cert, size);
    if (!crt) return false;
    Extension ext;
    unsigned int value = 0;
    bool ok = find_extension(crt, (const uint8_t *)MBEDTLS_OID_KEY_USAGE,
                             sizeof(MBEDTLS_OID_KEY_USAGE) - 1, &ext);
    if (ok && ext.oid) {
        if (!ext.data_size || !in_cert(crt, ext.data, ext.data_size)) ok = false;
        else {
            uint8_t *p = (uint8_t *)ext.data;
            const uint8_t *end = p + ext.data_size;
            const unsigned int known_usage = LIBSPDM_CRYPTO_X509_KU_DIGITAL_SIGNATURE |
                LIBSPDM_CRYPTO_X509_KU_NON_REPUDIATION | LIBSPDM_CRYPTO_X509_KU_KEY_ENCIPHERMENT |
                LIBSPDM_CRYPTO_X509_KU_DATA_ENCIPHERMENT | LIBSPDM_CRYPTO_X509_KU_KEY_AGREEMENT |
                LIBSPDM_CRYPTO_X509_KU_KEY_CERT_SIGN | LIBSPDM_CRYPTO_X509_KU_CRL_SIGN |
                LIBSPDM_CRYPTO_X509_KU_ENCIPHER_ONLY | LIBSPDM_CRYPTO_X509_KU_DECIPHER_ONLY;
            ok = mbedtls_x509_get_key_usage(&p, end, &value) == 0 && p == end && !(value & ~known_usage);
        }
    }
    if (ok) *usage = value; // zero if absent, not a trust or usage grant
    cert_free(crt);
    return ok;
}

bool libspdm_x509_get_validity(const uint8_t *cert, size_t size,
                              uint8_t *from, size_t *from_size, uint8_t *to, size_t *to_size)
{
    if (!output_args(cert, size, from, from_size) || !output_args(cert, size, to, to_size) ||
        overlaps(from_size, sizeof(*from_size), to_size, sizeof(*to_size)) ||
        overlaps(from_size, sizeof(*from_size), to, to ? *to_size : 0) ||
        overlaps(to_size, sizeof(*to_size), from, from ? *from_size : 0) ||
        overlaps(from, from ? *from_size : 0, to, to ? *to_size : 0)) return false;
    size_t fcap = *from_size, tcap = *to_size;
    mbedtls_x509_crt *crt = cert_parse(cert, size);
    if (!crt) { *from_size = *to_size = 0; return false; }
    const size_t n = sizeof(mbedtls_x509_time);
    *from_size = *to_size = n;
    bool ok = from && to && fcap >= n && tcap >= n;
    if (ok) {
        memcpy(from, &crt->valid_from, n);
        memcpy(to, &crt->valid_to, n);
    }
    cert_free(crt);
    return ok;
}

// date_time is a library-specific opaque mbedtls_x509_time in libspdm's
// byte buffers. Parse explicit UTC text via official GeneralizedTime syntax,
// not local RTC, and compare only the supplied validated calendar fields.
static bool parse_date(const char *text, mbedtls_x509_time *out)
{
    if (!text || !buffer_ok(text, 16)) return false;
    for (size_t i = 0; i < 14; ++i) if (text[i] < '0' || text[i] > '9') return false;
    if (text[14] != 'Z' || text[15] != 0) return false;
    uint8_t der[17] = {MBEDTLS_ASN1_GENERALIZED_TIME, 15};
    memcpy(der + 2, text, 15);
    uint8_t *p = der;
    return mbedtls_x509_get_time(&p, der + sizeof(der), out) == 0 && p == der + sizeof(der);
}
static void two_digits(char *out, int value)
{
    out[0] = (char)('0' + value / 10);
    out[1] = (char)('0' + value % 10);
}
static bool validated_date(const void *data, mbedtls_x509_time *time)
{
    if (!buffer_ok(data, sizeof(*time))) return false;
    memcpy(time, data, sizeof(*time)); // handle opaque byte buffer alignment
    if (time->year < 0 || time->year > 9999 || time->mon < 1 || time->mon > 12 ||
        time->day < 1 || time->day > 31 || time->hour < 0 || time->hour > 23 ||
        time->min < 0 || time->min > 59 || time->sec < 0 || time->sec > 59) return false;
    char text[16] = {0};
    two_digits(text, time->year / 100);
    two_digits(text + 2, time->year % 100);
    two_digits(text + 4, time->mon);
    two_digits(text + 6, time->day);
    two_digits(text + 8, time->hour);
    two_digits(text + 10, time->min);
    two_digits(text + 12, time->sec);
    text[14] = 'Z';
    mbedtls_x509_time checked = {0};
    // The official helper checks calendar days/leap years before compare.
    return parse_date(text, &checked) && mbedtls_x509_time_cmp(time, &checked) == 0;
}
bool libspdm_x509_set_date_time(const char *text, void *date, size_t *size)
{
    if (!size || (date && !buffer_ok(date, *size)) ||
        overlaps(size, sizeof(*size), text, text ? 16 : 0) ||
        overlaps(size, sizeof(*size), date, date ? *size : 0) ||
        overlaps(date, date ? *size : 0, text, text ? 16 : 0)) return false;
    mbedtls_x509_time time = {0};
    if (!parse_date(text, &time)) { *size = 0; return false; }
    return commit_bytes((const uint8_t *)&time, sizeof(time), date, size);
}
int32_t libspdm_x509_compare_date_time(const void *a, const void *b)
{
    mbedtls_x509_time left, right;
    if (!validated_date(a, &left) || !validated_date(b, &right)) return -2;
    int cmp = mbedtls_x509_time_cmp(&left, &right);
    return cmp < 0 ? -1 : cmp > 0 ? 1 : 0;
}

bool libspdm_x509_get_cert_from_cert_chain(const uint8_t *chain, size_t size, const int32_t index,
                                          const uint8_t **cert, size_t *length)
{
    if (!chain || !size || size > MAX_CERT_BYTES || !buffer_ok(chain, size) || !cert || !length || index < -1 ||
        overlaps(cert, sizeof(*cert), chain, size) || overlaps(length, sizeof(*length), chain, size) ||
        overlaps(cert, sizeof(*cert), length, sizeof(*length))) return false;
    uint8_t *p = (uint8_t *)chain;
    const uint8_t *end = chain + size;
    const uint8_t *found = NULL;
    size_t found_size = 0;
    unsigned count = 0;
    while (p < end) {
        uint8_t *first = p;
        size_t n;
        if (count >= MAX_CERT_COUNT || !tag(&p, end, &n, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE)) return false;
        p += n;
        size_t span = (size_t)(p - first);
        mbedtls_x509_crt *crt = cert_parse(first, span);
        if (!crt) return false; // even an unselected element must parse
        cert_free(crt);
        if (index == -1 || count == (unsigned)index) { found = first; found_size = span; }
        ++count;
    }
    if (!found) return false;
    // Borrow the original input span only after the complete concatenated
    // DER sequence has parsed. This does not verify any issuing relation.
    *cert = found;
    *length = found_size;
    return true;
}

// Public keys are owned separately from the parsed certificate and are not
// trusted merely because extraction succeeds. Contexts are opaque to the
// caller; the libspdm owner serializes use and releases its successful
// extraction exactly once. Public verification and ephemeral ECDHE use
// separate typed allocation records; neither imports a private key.
_Static_assert(LIBSPDM_ECDSA_P384_SUPPORT && !LIBSPDM_ECDSA_P256_SUPPORT && !LIBSPDM_ECDSA_P521_SUPPORT &&
               LIBSPDM_RSA_PSS_3072_SUPPORT && !LIBSPDM_RSA_PSS_2048_SUPPORT && !LIBSPDM_RSA_PSS_4096_SUPPORT &&
               LIBSPDM_SHA256_SUPPORT && LIBSPDM_SHA384_SUPPORT && !LIBSPDM_SHA512_SUPPORT,
               "review pinned public verification capability policy");
typedef enum { PublicEc = 1, PublicRsa = 2, EphemeralEc = 3 } KeyKind;
// Each opaque allocation starts with its actual kind. Public containers
// cannot become key-generation/derivation contexts, and vice versa.
typedef struct { KeyKind kind; } KeyHeader;
typedef struct {
    KeyHeader header;
    mbedtls_pk_context pk;
} PublicKey;
typedef struct {
    KeyHeader header;
    mbedtls_ecdh_context ecdh;
    bool generated;
    bool entropy_attempted, entropy_denied;
} EphemeralKey;
static KeyKind key_kind(const void *context)
{ return context ? ((const KeyHeader *)context)->kind : 0; }

static void ephemeral_reset(EphemeralKey *key)
{
    // Official Mbed TLS frees/zeroizes private scalar, cached shared MPI,
    // and all other owned crypto state. No caller-facing private export.
    mbedtls_ecdh_free(&key->ecdh);
    mbedtls_ecdh_init(&key->ecdh);
    key->generated = false;
}
static void ephemeral_destroy(EphemeralKey *key)
{
    if (!key) return;
    mbedtls_ecdh_free(&key->ecdh);
    mbedtls_platform_zeroize(key, sizeof(*key));
    neko_spdm_free(key);
}


static PublicKey *public_key_new(KeyKind kind)
{
    PublicKey *key = neko_spdm_calloc(1, sizeof(*key));
    if (key) {
        mbedtls_pk_init(&key->pk);
        key->header.kind = kind;
    }
    return key;
}
static void public_key_destroy(PublicKey *key)
{
    if (!key) return;
    mbedtls_pk_free(&key->pk);
    mbedtls_platform_zeroize(key, sizeof(*key));
    neko_spdm_free(key);
}
static bool public_key_matches(const PublicKey *key, KeyKind kind)
{
    if (key_kind(key) != kind) return false;
    mbedtls_pk_type_t type = mbedtls_pk_get_type(&key->pk);
    if (kind == PublicRsa) return type == MBEDTLS_PK_RSA;
    return kind == PublicEc && (type == MBEDTLS_PK_ECKEY || type == MBEDTLS_PK_ECDSA);
}
static bool supported_ec(PublicKey *key)
{
    if (!public_key_matches(key, PublicEc)) return false;
    mbedtls_ecp_keypair *ec = mbedtls_pk_ec(key->pk);
    // This exact pinned protocol configuration enables only ECDSA P-384.
    return ec && mbedtls_ecp_keypair_get_group_id(ec) == MBEDTLS_ECP_DP_SECP384R1 &&
           mbedtls_pk_get_bitlen(&key->pk) == 384;
}
static bool valid_rsa_public(PublicKey *key)
{
    if (!public_key_matches(key, PublicRsa)) return false;
    mbedtls_rsa_context *rsa = mbedtls_pk_rsa(key->pk);
    if (!rsa || mbedtls_rsa_check_pubkey(rsa) != 0) return false;
    size_t bits = mbedtls_rsa_get_bitlen(rsa);
    // Extraction itself creates only public metadata. The actual PSS
    // verifier below enforces the narrower pinned RSA3072 protocol policy.
    return bits == 2048 || bits == 3072 || bits == 4096;
}
static bool public_from_cert(const uint8_t *cert, size_t size, void **out, KeyKind kind)
{
    if (!out || overlaps(out, sizeof(*out), cert, size)) return false;
    mbedtls_x509_crt *crt = cert_parse(cert, size);
    if (!crt) return false;
    PublicKey *key = NULL;
    bool ok = false;
    // Parse an exact public SubjectPublicKeyInfo copy with the documented PK
    // API. No struct-private field access or transfer of parser internals.
    if (crt->pk_raw.len && in_cert(crt, crt->pk_raw.p, crt->pk_raw.len)) {
        key = public_key_new(kind);
        if (key && mbedtls_pk_parse_public_key(&key->pk, crt->pk_raw.p, crt->pk_raw.len) == 0)
            ok = kind == PublicEc ? supported_ec(key) : valid_rsa_public(key);
    }
    cert_free(crt); // extracted public components have independent lifetime
    if (!ok) { public_key_destroy(key); return false; }
    *out = key; // publish only after a fully validated public import
    return true;
}

bool libspdm_ec_get_public_key_from_x509(const uint8_t *cert, size_t size, void **context)
{ return public_from_cert(cert, size, context, PublicEc); }
void libspdm_ec_free(void *context)
{
    if (key_kind(context) == EphemeralEc) ephemeral_destroy(context);
    else if (public_key_matches(context, PublicEc)) public_key_destroy(context);
}
bool libspdm_rsa_get_public_key_from_x509(const uint8_t *cert, size_t size, void **context)
{ return public_from_cert(cert, size, context, PublicRsa); }
void libspdm_rsa_free(void *context)
{
    PublicKey *key = context;
    if (public_key_matches(key, PublicRsa)) public_key_destroy(key);
}

// Exact negotiated hash NIDs and lengths (no legacy/other digest fallback).
static mbedtls_md_type_t public_verify_hash(size_t nid, size_t length)
{
    if (nid == LIBSPDM_CRYPTO_NID_SHA256 && length == 32) return MBEDTLS_MD_SHA256;
    if (nid == LIBSPDM_CRYPTO_NID_SHA384 && length == 48) return MBEDTLS_MD_SHA384;
    return MBEDTLS_MD_NONE;
}
bool libspdm_ecdsa_verify(void *context, size_t hash_nid,
                         const uint8_t *hash, size_t hash_size,
                         const uint8_t *signature, size_t sig_size)
{
    PublicKey *key = context;
    if (public_verify_hash(hash_nid, hash_size) == MBEDTLS_MD_NONE || !buffer_ok(hash, hash_size) ||
        sig_size != 96 || !buffer_ok(signature, sig_size) || !supported_ec(key)) return false;
    mbedtls_ecp_group group;
    mbedtls_ecp_point public_point;
    mbedtls_mpi r, s;
    mbedtls_ecp_group_init(&group);
    mbedtls_ecp_point_init(&public_point);
    mbedtls_mpi_init(&r);
    mbedtls_mpi_init(&s);
    // Exact libspdm raw P-384 R||S encoding. Official export receives NULL
    // for the private scalar: only public group/point enter verification.
    int result = mbedtls_ecp_export(mbedtls_pk_ec(key->pk), &group, NULL, &public_point);
    if (!result) result = mbedtls_ecp_check_pubkey(&group, &public_point);
    if (!result) result = mbedtls_mpi_read_binary(&r, signature, 48);
    if (!result) result = mbedtls_mpi_read_binary(&s, signature + 48, 48);
    if (!result) result = mbedtls_ecdsa_verify(&group, hash, hash_size, &public_point, &r, &s);
    mbedtls_mpi_free(&s);
    mbedtls_mpi_free(&r);
    mbedtls_ecp_point_free(&public_point);
    mbedtls_ecp_group_free(&group);
    return result == 0;
}
bool libspdm_rsa_pss_verify(void *context, size_t hash_nid,
                           const uint8_t *hash, size_t hash_size,
                           const uint8_t *signature, size_t sig_size)
{
    PublicKey *key = context;
    mbedtls_md_type_t md = public_verify_hash(hash_nid, hash_size);
    if (md == MBEDTLS_MD_NONE || !buffer_ok(hash, hash_size) || sig_size != 384 ||
        !buffer_ok(signature, sig_size) || !valid_rsa_public(key)) return false;
    mbedtls_rsa_context *rsa = mbedtls_pk_rsa(key->pk);
    if (mbedtls_rsa_get_bitlen(rsa) != 3072 || mbedtls_rsa_get_len(rsa) != sig_size) return false;
    // libspdm's PSS contract uses MGF1 with the same digest and salt length
    // exactly equal to the digest length. Never accept ANY-salt or degrade
    // to PKCS#1 v1.5. This checks signature mathematics, NOT certificate trust.
    return mbedtls_rsa_rsassa_pss_verify_ext(rsa, md, (unsigned int)hash_size, hash,
                                            md, (int)hash_size, signature) == 0;
}

// Pinned libspdm negotiates only P-384 ECDHE. It consumes raw X||Y and a
// fixed-width shared key, unlike Mbed TLS's TLS ECPoint framing. No secret
// scalar is read/exported by this adapter. Context use is serialized by the
// owning libspdm session, which performs one derive per generated key.
_Static_assert(LIBSPDM_ECDHE_P384_SUPPORT && !LIBSPDM_ECDHE_P256_SUPPORT && !LIBSPDM_ECDHE_P521_SUPPORT,
               "review pinned ephemeral curve policy");
#define ECDHE_PUBLIC_BYTES 96u
#define ECDHE_SHARED_BYTES 48u
#define ECDHE_TLS_POINT_BYTES (ECDHE_PUBLIC_BYTES + 2u)

static int ephemeral_rng(void *ctx, unsigned char *output, size_t len)
{
    EphemeralKey *key = ctx;
    key->entropy_attempted = true;
    if (len && libspdm_random_bytes(output, len)) return 0;
    // No fallback, no deterministic/randomness injection path in the native
    // provider. The approved RNG zeroes partial requests; ensure it here too.
    key->entropy_denied = true;
    if (output && len) mbedtls_platform_zeroize(output, len);
    return MBEDTLS_ERR_ECP_RANDOM_FAILED;
}
void *libspdm_ec_new_by_nid(size_t nid)
{
    if (nid != LIBSPDM_CRYPTO_NID_SECP384R1) return NULL;
    EphemeralKey *key = neko_spdm_calloc(1, sizeof(*key));
    if (!key) return NULL;
    key->header.kind = EphemeralEc;
    mbedtls_ecdh_init(&key->ecdh);
    if (mbedtls_ecdh_setup(&key->ecdh, MBEDTLS_ECP_DP_SECP384R1) != 0) {
        ephemeral_destroy(key);
        return NULL;
    }
    return key;
}
static bool valid_ephemeral_size(EphemeralKey *key, size_t *size)
{
    return key_kind(key) == EphemeralEc && buffer_ok(size, sizeof(*size)) &&
           !overlaps(key, sizeof(*key), size, sizeof(*size));
}
bool libspdm_ec_generate_key(void *context, uint8_t *public_key, size_t *public_size)
{
    EphemeralKey *key = context;
    if (!valid_ephemeral_size(key, public_size)) return false;
    size_t capacity = *public_size;
    size_t span = capacity < ECDHE_PUBLIC_BYTES ? capacity : ECDHE_PUBLIC_BYTES;
    if (overlaps(public_key, span, public_size, sizeof(*public_size)) ||
        overlaps(public_key, span, key, sizeof(*key))) return false;
    if (capacity < ECDHE_PUBLIC_BYTES) { *public_size = ECDHE_PUBLIC_BYTES; return false; }
    if (!buffer_ok(public_key, ECDHE_PUBLIC_BYTES)) return false;

    // Regeneration replaces any old ephemeral key. Failure never leaves a
    // previous key or a partially generated key available to later derive.
    ephemeral_reset(key);
    key->entropy_attempted = key->entropy_denied = false;
    uint8_t tls_point[ECDHE_TLS_POINT_BYTES] = {0};
    size_t written = 0;
    int status = mbedtls_ecdh_setup(&key->ecdh, MBEDTLS_ECP_DP_SECP384R1);
    if (!status) status = mbedtls_ecdh_make_public(&key->ecdh, &written, tls_point, sizeof(tls_point),
                                                   ephemeral_rng, key);
    const bool ok = !status && key->entropy_attempted && !key->entropy_denied &&
                    written == sizeof(tls_point) && tls_point[0] == ECDHE_PUBLIC_BYTES + 1u && tls_point[1] == 4;
    if (ok) {
        memcpy(public_key, tls_point + 2, ECDHE_PUBLIC_BYTES);
        *public_size = ECDHE_PUBLIC_BYTES;
        key->generated = true;
    } else ephemeral_reset(key);
    mbedtls_platform_zeroize(tls_point, sizeof(tls_point));
    return ok;
}
bool libspdm_ec_compute_key(void *context, const uint8_t *peer_public, size_t peer_size,
                            uint8_t *shared, size_t *shared_size)
{
    EphemeralKey *key = context;
    if (!valid_ephemeral_size(key, shared_size) || !key->generated || peer_size != ECDHE_PUBLIC_BYTES ||
        !buffer_ok(peer_public, peer_size) || overlaps(peer_public, peer_size, key, sizeof(*key)) ||
        overlaps(peer_public, peer_size, shared_size, sizeof(*shared_size))) return false;
    size_t capacity = *shared_size;
    size_t span = capacity < ECDHE_SHARED_BYTES ? capacity : ECDHE_SHARED_BYTES;
    if (overlaps(shared, span, peer_public, peer_size) || overlaps(shared, span, key, sizeof(*key)) ||
        overlaps(shared, span, shared_size, sizeof(*shared_size))) return false;
    if (capacity < ECDHE_SHARED_BYTES) { *shared_size = ECDHE_SHARED_BYTES; return false; }
    if (!buffer_ok(shared, ECDHE_SHARED_BYTES)) return false;

    // Convert the pinned raw X||Y to the exact official uncompressed
    // ECPoint representation accepted by Mbed TLS's ECDH importer.
    uint8_t tls_point[ECDHE_TLS_POINT_BYTES] = { ECDHE_PUBLIC_BYTES + 1u, 4 };
    memcpy(tls_point + 2, peer_public, peer_size);
    uint8_t result[ECDHE_SHARED_BYTES] = {0};
    size_t written = 0;
    key->entropy_attempted = key->entropy_denied = false;
    int status = mbedtls_ecdh_read_public(&key->ecdh, tls_point, sizeof(tls_point));
    // Official ECDH shared computation uses ECP multiplication, which
    // validates the peer public point and local private key before math.
    // Its RNG argument is mandatory here for the native blinding policy.
    if (!status) status = mbedtls_ecdh_calc_secret(&key->ecdh, &written, result, sizeof(result),
                                                   ephemeral_rng, key);
    const bool ok = !status && key->entropy_attempted && !key->entropy_denied && written == sizeof(result);
    // This consumer uses a fresh ephemeral key per derivation. Consume it
    // on either result from the real backend; do not retain a shared MPI or
    // reuse a private key after a malformed peer or partial entropy failure.
    ephemeral_reset(key);
    if (ok) {
        memcpy(shared, result, sizeof(result));
        *shared_size = sizeof(result);
    }
    mbedtls_platform_zeroize(result, sizeof(result));
    mbedtls_platform_zeroize(tls_point, sizeof(tls_point));
    return ok;
}

// No libspdm_x509_verify_cert(_chain), rsa_new/set_key, signing, private
// key import, device trust or backend-ready provider. ECDHE is not auth.

// Public fixture tests: metadata and syntactic rejection only. The fixture
// certificates can be expired, unrelated or untrusted; none is an anchor.
static bool unchanged(const uint8_t *data, size_t size, uint8_t value)
{
    for (size_t i = 0; i < size; ++i) if (data[i] != value) return false;
    return true;
}
static bool encoded_name(uint8_t *out, size_t size)
{
    uint8_t *p = out;
    size_t n;
    return tag(&p, out + size, &n, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) &&
           n && p + n == out + size;
}

static bool check_public_fields(bool negative)
{
    // Public ecdsa_secp384r1.crt: v1, serial=4D, ECDSA-with-SHA384 OID.
    static const uint8_t sign_oid[] = {0x2a, 0x86, 0x48, 0xce, 0x3d, 0x04, 0x03, 0x03};
    static const uint8_t eku[] = {0x30,0x14,0x06,0x08,0x2b,0x06,0x01,0x05,0x05,0x07,0x03,0x01,
                                  0x06,0x08,0x2b,0x06,0x01,0x05,0x05,0x07,0x03,0x02};
    uint8_t value[128];
    size_t version = 99, usage = 99, n = sizeof(value);
    if (!libspdm_x509_get_version(public_ec384, sizeof(public_ec384), &version) || version != 0 ||
        !libspdm_x509_get_serial_number(public_ec384, sizeof(public_ec384), value, &n) || n != 1 || value[0] != 0x4d)
        return false;
    n = sizeof(value);
    if (!libspdm_x509_get_signature_algorithm(public_ec384, sizeof(public_ec384), value, &n) ||
        n != sizeof(sign_oid) || memcmp(value, sign_oid, n)) return false;
    n = sizeof(value);
    if (!libspdm_x509_get_subject_name(public_ec384, sizeof(public_ec384), value, &n) || !encoded_name(value, n)) return false;
    n = sizeof(value);
    if (!libspdm_x509_get_issuer_name(public_ec384, sizeof(public_ec384), value, &n) || !encoded_name(value, n)) return false;
    // Official public RSA-usage and EC-EKU certificates. Parsing these
    // fields makes no claim about their key strength or trust chain.
    if (!libspdm_x509_get_version(public_rsa_usage, sizeof(public_rsa_usage), &version) || version != 2 ||
        !libspdm_x509_get_key_usage(public_rsa_usage, sizeof(public_rsa_usage), &usage) ||
        usage != (LIBSPDM_CRYPTO_X509_KU_DIGITAL_SIGNATURE | LIBSPDM_CRYPTO_X509_KU_KEY_ENCIPHERMENT)) return false;
    n = sizeof(value);
    if (!libspdm_x509_get_extended_basic_constraints(public_rsa_usage, sizeof(public_rsa_usage), value, &n) ||
        n != 2 || value[0] != 0x30 || value[1] != 0) return false;
    n = sizeof(value);
    if (!libspdm_x509_get_extended_key_usage(public_ec_eku, sizeof(public_ec_eku), value, &n) ||
        n != sizeof(eku) || memcmp(value, eku, n)) return false;
    memset(value, 0xa5, sizeof(value));
    n = sizeof(value);
    // No key usage extension on this public EC test certificate.
    usage = 99;
    if (!libspdm_x509_get_key_usage(public_ec384, sizeof(public_ec384), &usage) || usage ||
        !libspdm_x509_get_extension_data(public_ec384, sizeof(public_ec384), (const uint8_t *)MBEDTLS_OID_KEY_USAGE,
                                        sizeof(MBEDTLS_OID_KEY_USAGE) - 1, value, &n) || n ||
        !unchanged(value, sizeof(value), 0xa5)) return false;
    if (!negative) return true;
    n = 1;
    if (libspdm_x509_get_subject_name(public_ec384, sizeof(public_ec384), value, &n) || n <= 1 ||
        !unchanged(value, sizeof(value), 0xa5)) return false;
    n = sizeof(value);
    if (!libspdm_x509_get_subject_name(public_ec384, sizeof(public_ec384), value, &n) || !encoded_name(value, n)) return false;
    size_t expected = n;
    n = 0;
    if (libspdm_x509_get_subject_name(public_ec384, sizeof(public_ec384), NULL, &n) || n != expected) return false;
    memset(value, 0xa5, sizeof(value));
    const uint8_t invalid_oid = 0x80;
    n = sizeof(value);
    version = 99;
    return !libspdm_x509_get_version(public_ec384, sizeof(public_ec384) - 1, &version) && version == 99 &&
           !libspdm_x509_get_extension_data(public_rsa_usage, sizeof(public_rsa_usage), &invalid_oid, 1, value, &n) &&
           !n && unchanged(value, sizeof(value), 0xa5);
}

static bool check_dates(bool negative)
{
    // Actual explicit validity data in the public fixture; compare exact
    // calendar instants only, never the machine clock/current trust status.
    uint8_t from[sizeof(mbedtls_x509_time)], to[sizeof(mbedtls_x509_time)], explicit_time[sizeof(mbedtls_x509_time)];
    size_t f = sizeof(from), t = sizeof(to), n = sizeof(explicit_time);
    if (!libspdm_x509_get_validity(public_ec384, sizeof(public_ec384), from, &f, to, &t) ||
        f != sizeof(from) || t != sizeof(to) || !libspdm_x509_set_date_time("20211130030801Z", explicit_time, &n) ||
        libspdm_x509_compare_date_time(from, explicit_time) != 0 ||
        libspdm_x509_compare_date_time(from, to) != -1 || libspdm_x509_compare_date_time(to, from) != 1)
        return false;
    n = sizeof(explicit_time);
    if (!libspdm_x509_set_date_time("20311201030801Z", explicit_time, &n) ||
        libspdm_x509_compare_date_time(to, explicit_time) != 0) return false;
    if (!negative) return true;
    memset(from, 0xa5, sizeof(from));
    memset(to, 0xa5, sizeof(to));
    memset(explicit_time, 0xa5, sizeof(explicit_time));
    f = 1; t = sizeof(to);
    if (libspdm_x509_get_validity(public_ec384, sizeof(public_ec384), from, &f, to, &t) ||
        f != sizeof(from) || t != sizeof(to) || !unchanged(from, sizeof(from), 0xa5) || !unchanged(to, sizeof(to), 0xa5)) return false;
    n = 0;
    if (libspdm_x509_set_date_time("20240229000000Z", NULL, &n) || n != sizeof(explicit_time)) return false;
    n = sizeof(explicit_time);
    return !libspdm_x509_set_date_time("20230229000000Z", explicit_time, &n) && !n &&
           unchanged(explicit_time, sizeof(explicit_time), 0xa5) &&
           libspdm_x509_compare_date_time(NULL, explicit_time) == -2 &&
           libspdm_x509_compare_date_time(explicit_time, explicit_time) == -2;
}

static bool check_chain(bool negative)
{
    // Two independently public DER test certificates, merely concatenated.
    // Indexing does not establish issuing relation or validate signatures.
    const size_t size = sizeof(public_ec384) + sizeof(public_rsa_usage);
    uint8_t *chain = neko_spdm_calloc(1, size + 1);
    if (!chain) return false;
    memcpy(chain, public_ec384, sizeof(public_ec384));
    memcpy(chain + sizeof(public_ec384), public_rsa_usage, sizeof(public_rsa_usage));
    const uint8_t *cert = NULL;
    size_t n = 0;
    bool ok = libspdm_x509_get_cert_from_cert_chain(chain, size, 0, &cert, &n) &&
              cert == chain && n == sizeof(public_ec384) &&
              libspdm_x509_get_cert_from_cert_chain(chain, size, -1, &cert, &n) &&
              cert == chain + sizeof(public_ec384) && n == sizeof(public_rsa_usage);
    if (ok && negative) {
        cert = NULL; n = 17;
        ok = !libspdm_x509_get_cert_from_cert_chain(chain, size, 2, &cert, &n) && !cert && n == 17 &&
             !libspdm_x509_get_cert_from_cert_chain(chain, size - 1, 0, &cert, &n) && !cert && n == 17 &&
             !libspdm_x509_get_cert_from_cert_chain(chain, size + 1, 0, &cert, &n) && !cert && n == 17;
    }
    neko_spdm_free(chain);
    return ok;
}

static bool check_bad_extensions(void)
{
    // Synthetic elementary Extensions SEQUENCE: repeated public OID 1.2,
    // never a certificate. Validate our duplicate-OID schema guard directly.
    uint8_t duplicate[] = {0x30,0x10, 0x30,0x06,0x06,0x01,0x2a,0x04,0x01,0x00,
                                     0x30,0x06,0x06,0x01,0x2a,0x04,0x01,0x00};
    uint8_t *begin = NULL;
    const uint8_t *end = NULL;
    if (extension_sequence(duplicate, sizeof(duplicate), &begin, &end)) return false;

    // A deliberately invalid public test DER: replace the known *critical*
    // KeyUsage OID with an unsupported same-size OID. No new signature or
    // trust assertion is created, and the official parser must reject it.
    mbedtls_x509_crt *crt = cert_parse(public_rsa_usage, sizeof(public_rsa_usage));
    if (!crt) return false;
    Extension ext;
    bool ok = find_extension(crt, (const uint8_t *)MBEDTLS_OID_KEY_USAGE,
                             sizeof(MBEDTLS_OID_KEY_USAGE) - 1, &ext) &&
              ext.critical && ext.oid_size == 3 && in_cert(crt, ext.oid, ext.oid_size);
    size_t offset = ok ? (size_t)(ext.oid - crt->raw.p) : 0;
    cert_free(crt);
    if (!ok) return false;
    uint8_t *bad = neko_spdm_calloc(1, sizeof(public_rsa_usage) + 1);
    if (!bad) return false;
    memcpy(bad, public_rsa_usage, sizeof(public_rsa_usage));
    bad[offset + 2] = 0x7e; // unsupported extension, critical bit unchanged
    size_t version = 99;
    ok = !libspdm_x509_get_version(bad, sizeof(public_rsa_usage), &version) && version == 99;
    memcpy(bad, public_rsa_usage, sizeof(public_rsa_usage));
    ok = ok && !libspdm_x509_get_version(bad, sizeof(public_rsa_usage) + 1, &version) && version == 99;
    neko_spdm_free(bad);
    return ok;
}

int neko_nv_spdm_x509_check_vectors(void)
{
    return check_public_fields(false) && check_dates(false) && check_chain(false);
}
int neko_nv_spdm_x509_check(void)
{
    return check_public_fields(true) && check_dates(true) && check_chain(true) && check_bad_extensions();
}

// Fixed public mathematical signature fixtures. This is deliberately not
// x509_verify_cert or certificate-chain/attestation validation.
static bool check_public_ec(bool negative)
{
    void *issuer = NULL;
    if (!libspdm_ec_get_public_key_from_x509(verify_public_ca_ec384, sizeof(verify_public_ca_ec384), &issuer)) return false;
    // Both existing public signatures verified independently before storing
    // the fixed raw R||S test values: SHA256 self-signature and SHA384 child
    // signature. Their validity dates and issuing trust are not evaluated.
    bool ok = libspdm_ecdsa_verify(issuer, LIBSPDM_CRYPTO_NID_SHA256, ec384_sha256_hash, sizeof(ec384_sha256_hash),
                                   ec384_sha256_sig, sizeof(ec384_sha256_sig)) &&
              libspdm_ecdsa_verify(issuer, LIBSPDM_CRYPTO_NID_SHA384, ec384_sha384_hash, sizeof(ec384_sha384_hash),
                                   ec384_sha384_sig, sizeof(ec384_sha384_sig));
    if (ok && negative) {
        uint8_t altered[96];
        memcpy(altered, ec384_sha384_sig, sizeof(altered));
        altered[sizeof(altered) - 1] ^= 1;
        ok = !libspdm_ecdsa_verify(issuer, LIBSPDM_CRYPTO_NID_SHA384, ec384_sha384_hash, sizeof(ec384_sha384_hash),
                                  altered, sizeof(altered)) &&
             !libspdm_ecdsa_verify(issuer, LIBSPDM_CRYPTO_NID_SHA384, ec384_sha384_hash, sizeof(ec384_sha384_hash),
                                  ec384_sha384_sig, 95) &&
             !libspdm_ecdsa_verify(issuer, LIBSPDM_CRYPTO_NID_SHA256, ec384_sha384_hash, sizeof(ec384_sha384_hash),
                                  ec384_sha384_sig, sizeof(ec384_sha384_sig)) &&
             !libspdm_ecdsa_verify(issuer, LIBSPDM_CRYPTO_NID_SHA512, ec384_sha384_hash, sizeof(ec384_sha384_hash),
                                  ec384_sha384_sig, sizeof(ec384_sha384_sig));
        uint8_t wrong_hash[48];
        memcpy(wrong_hash, ec384_sha384_hash, sizeof(wrong_hash)); wrong_hash[0] ^= 1;
        ok = ok && !libspdm_ecdsa_verify(issuer, LIBSPDM_CRYPTO_NID_SHA384, wrong_hash, sizeof(wrong_hash),
                                        ec384_sha384_sig, sizeof(ec384_sha384_sig));
        // This other public certificate uses the same curve, but has its
        // own public key. It cannot verify the issuer's signature.
        void *leaf = NULL;
        if (!libspdm_ec_get_public_key_from_x509(public_ec384, sizeof(public_ec384), &leaf)) ok = false;
        else {
            ok = ok && !libspdm_ecdsa_verify(leaf, LIBSPDM_CRYPTO_NID_SHA384, ec384_sha384_hash, sizeof(ec384_sha384_hash),
                                            ec384_sha384_sig, sizeof(ec384_sha384_sig));
            libspdm_ec_free(leaf);
        }
        void *out = NULL;
        // The actual configured curve is P-384, not the public P-256 fixture.
        ok = ok && !libspdm_ec_get_public_key_from_x509(public_ec_eku, sizeof(public_ec_eku), &out) && !out;
        if (out) libspdm_ec_free(out);
        out = NULL;
        ok = ok && !libspdm_ec_get_public_key_from_x509(verify_public_ca_ec384, sizeof(verify_public_ca_ec384) - 1, &out) && !out;
        if (out) libspdm_ec_free(out);
    }
    libspdm_ec_free(issuer);
    return ok;
}

// Private *test helper* for the one immutable public N/E verification
// vector. No ABI for caller-provided raw key components, no P/Q/D import.
static PublicKey *public_rsa3072_fixture(void)
{
    PublicKey *key = public_key_new(PublicRsa);
    if (!key) return NULL;
    bool ok = mbedtls_pk_setup(&key->pk, mbedtls_pk_info_from_type(MBEDTLS_PK_RSA)) == 0;
    if (ok) {
        mbedtls_rsa_context *rsa = mbedtls_pk_rsa(key->pk);
        ok = mbedtls_rsa_import_raw(rsa, verify_rsa3072_n, sizeof(verify_rsa3072_n),
                                    NULL, 0, NULL, 0, NULL, 0,
                                    verify_rsa3072_e, sizeof(verify_rsa3072_e)) == 0 &&
             mbedtls_rsa_complete(rsa) == 0 && valid_rsa_public(key) && mbedtls_rsa_get_bitlen(rsa) == 3072;
    }
    if (!ok) { public_key_destroy(key); return NULL; }
    return key;
}

static bool check_public_rsa(bool negative)
{
    // Actual official public RSA-2048 certificate extraction/free exercises
    // the real ABI; it is NOT accepted under the pinned RSA3072 PSS policy.
    void *metadata = NULL;
    if (!libspdm_rsa_get_public_key_from_x509(public_rsa_usage, sizeof(public_rsa_usage), &metadata)) return false;
    bool ok = valid_rsa_public(metadata) &&
              !libspdm_rsa_pss_verify(metadata, LIBSPDM_CRYPTO_NID_SHA256, verify_rsa3072_hash, sizeof(verify_rsa3072_hash),
                                      verify_rsa3072_sig, sizeof(verify_rsa3072_sig));
    PublicKey *key = public_rsa3072_fixture();
    if (!key) ok = false;
    else {
        // Official C2SP Wycheproof public RSA3072/SHA256/MGF1 salt32 tcId1.
        ok = ok && libspdm_rsa_pss_verify(key, LIBSPDM_CRYPTO_NID_SHA256, verify_rsa3072_hash, sizeof(verify_rsa3072_hash),
                                         verify_rsa3072_sig, sizeof(verify_rsa3072_sig));
        if (ok && negative) {
            uint8_t altered[384];
            memcpy(altered, verify_rsa3072_sig, sizeof(altered)); altered[sizeof(altered) - 1] ^= 1;
            ok = !libspdm_rsa_pss_verify(key, LIBSPDM_CRYPTO_NID_SHA256, verify_rsa3072_hash, sizeof(verify_rsa3072_hash),
                                         altered, sizeof(altered)) &&
                 !libspdm_rsa_pss_verify(key, LIBSPDM_CRYPTO_NID_SHA256, verify_rsa3072_hash, sizeof(verify_rsa3072_hash),
                                         verify_rsa3072_sig, sizeof(verify_rsa3072_sig) - 1) &&
                 !libspdm_rsa_pss_verify(key, LIBSPDM_CRYPTO_NID_SHA384, verify_rsa3072_hash, sizeof(verify_rsa3072_hash),
                                         verify_rsa3072_sig, sizeof(verify_rsa3072_sig));
            uint8_t wrong_hash[32];
            memcpy(wrong_hash, verify_rsa3072_hash, sizeof(wrong_hash)); wrong_hash[0] ^= 1;
            ok = ok && !libspdm_rsa_pss_verify(key, LIBSPDM_CRYPTO_NID_SHA256, wrong_hash, sizeof(wrong_hash),
                                              verify_rsa3072_sig, sizeof(verify_rsa3072_sig));
            // A real valid public salt32 signature must be rejected if the
            // official strict verifier is asked for salt31. The production
            // wrapper always requests the exact digest length (never ANY).
            ok = ok && mbedtls_rsa_rsassa_pss_verify_ext(mbedtls_pk_rsa(key->pk), MBEDTLS_MD_SHA256, 32,
                            verify_rsa3072_hash, MBEDTLS_MD_SHA256, 31, verify_rsa3072_sig) != 0;
            ok = ok && !libspdm_ecdsa_verify(key, LIBSPDM_CRYPTO_NID_SHA384, ec384_sha384_hash, sizeof(ec384_sha384_hash),
                                            ec384_sha384_sig, sizeof(ec384_sha384_sig));
        }
        libspdm_rsa_free(key);
    }
    if (negative) {
        void *other = NULL;
        ok = ok && !libspdm_ec_get_public_key_from_x509(public_rsa_usage, sizeof(public_rsa_usage), &other) && !other;
        if (other) libspdm_ec_free(other);
        other = NULL;
        ok = ok && !libspdm_rsa_get_public_key_from_x509(public_ec384, sizeof(public_ec384), &other) && !other;
        if (other) libspdm_rsa_free(other);
        other = NULL;
        if (!libspdm_ec_get_public_key_from_x509(verify_public_ca_ec384, sizeof(verify_public_ca_ec384), &other)) ok = false;
        else {
            ok = ok && !libspdm_rsa_pss_verify(other, LIBSPDM_CRYPTO_NID_SHA256, verify_rsa3072_hash, sizeof(verify_rsa3072_hash),
                                              verify_rsa3072_sig, sizeof(verify_rsa3072_sig));
            libspdm_ec_free(other);
        }
    }
    libspdm_rsa_free(metadata);
    return ok;
}

int neko_nv_spdm_public_verify_check_vectors(void)
{
    return check_public_ec(false) && check_public_rsa(false);
}
int neko_nv_spdm_public_verify_check(void)
{
    return check_public_ec(true) && check_public_rsa(true);
}


static bool bytes_are(const uint8_t *bytes, size_t size, uint8_t expected)
{
    for (size_t i = 0; i < size; ++i) if (bytes[i] != expected) return false;
    return true;
}
int neko_nv_spdm_ecdh_check(void)
{
    // The exact same provider runs here. An isolated host harness links an
    // actual host CSPRNG separately; signed guest builds have only the native
    // RNG and on QEMU must prove denial, never generate from test entropy.
    void *a = libspdm_ec_new_by_nid(LIBSPDM_CRYPTO_NID_SECP384R1);
    void *b = libspdm_ec_new_by_nid(LIBSPDM_CRYPTO_NID_SECP384R1);
    void *wrong_curve = libspdm_ec_new_by_nid(LIBSPDM_CRYPTO_NID_SECP256R1);
    void *public_only = NULL;
    uint8_t ap[ECDHE_PUBLIC_BYTES], bp[ECDHE_PUBLIC_BYTES], as[ECDHE_SHARED_BYTES], bs[ECDHE_SHARED_BYTES];
    memset(ap, 0xa5, sizeof(ap)); memset(bp, 0x5a, sizeof(bp));
    memset(as, 0xa5, sizeof(as)); memset(bs, 0x5a, sizeof(bs));
    int result = 0;
    if (!a || !b || wrong_curve ||
        !libspdm_ec_get_public_key_from_x509(verify_public_ca_ec384, sizeof(verify_public_ca_ec384), &public_only)) goto out;
    size_t n = sizeof(ap) - 1;
    if (libspdm_ec_generate_key(a, ap, &n) || n != sizeof(ap) || !bytes_are(ap, sizeof(ap), 0xa5)) goto out;
    if (libspdm_ec_generate_key(a, NULL, &n) || n != sizeof(ap) ||
        libspdm_ec_generate_key(public_only, ap, &n) || n != sizeof(ap)) goto out;
    size_t z = sizeof(as);
    if (libspdm_ec_compute_key(a, bp, sizeof(bp), as, &z) || z != sizeof(as) || !bytes_are(as, sizeof(as), 0xa5)) goto out;
    enum NekoNvRngResult initial = neko_nv_rng_status();
    bool generated = libspdm_ec_generate_key(a, ap, &n);
    if (initial != NEKO_NV_RNG_OK) {
        EphemeralKey *state = a;
        // Actual library called the actual RNG and received refusal. An
        // allocation failure before reaching it is not evidence of this.
        if (!generated && state->entropy_attempted && state->entropy_denied && !state->generated &&
            n == sizeof(ap) && bytes_are(ap, sizeof(ap), 0xa5) &&
            !libspdm_ec_compute_key(a, bp, sizeof(bp), as, &z) && bytes_are(as, sizeof(as), 0xa5) &&
            neko_nv_rng_status() != NEKO_NV_RNG_OK) result = 1;
        goto out;
    }
    if (!generated || n != sizeof(ap)) goto out;
    n = sizeof(bp);
    if (!libspdm_ec_generate_key(b, bp, &n) || n != sizeof(bp)) goto out;
    z = sizeof(as) - 1;
    if (libspdm_ec_compute_key(a, bp, sizeof(bp), as, &z) || z != sizeof(as) || !bytes_are(as, sizeof(as), 0xa5) ||
        libspdm_ec_compute_key(a, bp, sizeof(bp) - 1, as, &z) || z != sizeof(as)) goto out;
    if (!libspdm_ec_compute_key(a, bp, sizeof(bp), as, &z) || z != sizeof(as)) goto out;
    z = sizeof(bs);
    if (!libspdm_ec_compute_key(b, ap, sizeof(ap), bs, &z) || z != sizeof(bs) ||
        mbedtls_ct_memcmp(as, bs, sizeof(as)) != 0) goto out;
    // Both actual contexts consumed their private and shared-state owner.
    z = sizeof(bs);
    if (libspdm_ec_compute_key(a, bp, sizeof(bp), bs, &z)) goto out;
    // Fresh actual ephemeral key, full-sized but invalid public point.
    // Official curve validation must reject, never return a shared key.
    n = sizeof(ap);
    if (!libspdm_ec_generate_key(a, ap, &n)) goto out;
    memset(bp, 0, sizeof(bp)); memset(bs, 0x5a, sizeof(bs));
    z = sizeof(bs);
    if (libspdm_ec_compute_key(a, bp, sizeof(bp), bs, &z) ||
        !bytes_are(bs, sizeof(bs), 0x5a) || ((EphemeralKey *)a)->generated) goto out;
    if (libspdm_ec_compute_key(public_only, ap, sizeof(ap), bs, &z) ||
        libspdm_ecdsa_verify(a, LIBSPDM_CRYPTO_NID_SHA384, ec384_sha384_hash, sizeof(ec384_sha384_hash),
                             ec384_sha384_sig, sizeof(ec384_sha384_sig))) goto out;
    result = 2;
out:
    libspdm_ec_free(public_only); libspdm_ec_free(wrong_curve); libspdm_ec_free(b); libspdm_ec_free(a);
    mbedtls_platform_zeroize(ap, sizeof(ap)); mbedtls_platform_zeroize(bp, sizeof(bp));
    mbedtls_platform_zeroize(as, sizeof(as)); mbedtls_platform_zeroize(bs, sizeof(bs));
    return result;
}
