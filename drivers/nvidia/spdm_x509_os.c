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
#include "mbedtls/platform_util.h"
// Exact declarations from 3.6.2 library/x509_internal.h for two official
// syntax helpers. Keep the adapter on public certificate fields; importing
// that entire internal header would require unrelated private PK access.
// Neither helper performs wallclock or trust verification.
_Static_assert(MBEDTLS_VERSION_NUMBER == 0x03060200, "review pinned X.509 parser API");
extern int mbedtls_x509_get_time(unsigned char **p, const unsigned char *end, mbedtls_x509_time *t);
extern int mbedtls_x509_get_key_usage(unsigned char **p, const unsigned char *end, unsigned int *key_usage);
#include "spdm_x509_os.h"
#include "spdm_x509_public_test.h"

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

// No libspdm_x509_verify_cert(_chain), public/private-key operation, device
// trust acceptance or libspdm_check_crypto_backend provider in this subset.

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
