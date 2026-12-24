// Native x86 random-byte provider for RM/SPDM. Intel Digital Random Number
// Generator Software Implementation Guide §5.2 and AMD 64-bit RDRAND:
// check CPUID.01H:ECX[30], use the 64-bit instruction, and accept a word ONLY
// when CF=1. RDRAND is designed for random-byte consumption, not a timing
// estimate. No software PRNG fallback, guest-provided source override,
// seed-from-clock, or authentication decision is made here.
//
// Current CPU/boot evidence gates this provider conservatively. Absence of
// an advertised hypervisor is not attestation of the physical host. The
// existing CC classifier must also establish a known nonconfidential CPU
// view. Test boots never hand emulated entropy to cryptographic consumers.
#include <neko/runtime.hpp>
#include <neko/cc_platform.hpp>
#include <neko/firmware_boot.hpp>
#include "rng_os.h"

using namespace neko;
namespace {
constexpr uint64_t kLimit = 65536;
constexpr unsigned kAttempts = 10;
sync::SpinLock rng_lock;
bool unhealthy; // sticky conservative repeated-pair guard; no raw bytes retained

void wipe(void* p, uint64_t size) {
    auto* dst = static_cast<volatile uint8_t*>(p);
    while (size--) *dst++ = 0;
}

bool valid_output(void* output, uint64_t size) {
    // Both ABIs consume writable *kernel* buffers. Reject user VA, null,
    // wrap, zero/oversize requests and completely unmapped destinations
    // before touching any byte. Writable ownership remains the RM caller's
    // kernel buffer contract, not a user-copy service.
    uint64_t start = reinterpret_cast<uint64_t>(output);
    if (!size || size > kLimit || start < 0xffff800000000000ull ||
        size - 1 > ~uint64_t(0) - start) return false;
    uint64_t last = start + size - 1;
    uint64_t page = start & ~(pmm::kPageSize - 1);
    uint64_t end = last & ~(pmm::kPageSize - 1);
    for (;;) {
        if (vmm::translate(page) == ~uint64_t(0)) return false;
        if (page == end) break;
        page += pmm::kPageSize;
    }
    return true;
}

NekoNvRngResult source_status_locked() {
    if (unhealthy) return NEKO_NV_RNG_HEALTH_FAILURE;
    auto report = cc_platform::inspect();
    using F = sysinfo::FirmwareBoot;
    F firmware = sysinfo::firmware_boot();
    if (sysinfo::integration_test_requested() || report.hypervisor != cc_platform::Hypervisor::None ||
        !cc_platform::permits_nonconfidential_config(report) ||
        (firmware != F::Bios && firmware != F::Efi32 && firmware != F::Efi64))
        return NEKO_NV_RNG_UNVERIFIED;
    if (report.max_basic_leaf < 1) return NEKO_NV_RNG_UNSUPPORTED;
    uint32_t a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    return (c & (1u << 30)) ? NEKO_NV_RNG_OK : NEKO_NV_RNG_UNSUPPORTED;
}

bool rdrand_attempt(uint64_t& word) {
    uint8_t valid;
    __asm__ volatile("rdrand %0; setc %1" : "=&r"(word), "=qm"(valid) : : "cc");
    return valid != 0;
}

template<class Attempt>
bool take_word(Attempt& attempt, uint64_t& word) {
    for (unsigned i = 0; i < kAttempts; ++i) {
        if (attempt(word)) return true;
        // Destination contents are not an availability indicator.
        wipe(&word, sizeof(word));
        cpu::pause();
    }
    return false;
}

// Check two independently carry-valid words per consumed word. A repeated
// pair is a conservative failure signal, not proof of an entropy source
// meeting a statistical test standard. Reject the whole request rather than
// invent a replacement. Don't retain previous raw words in module storage.
template<class Attempt>
NekoNvRngResult take_pair(Attempt& attempt, uint64_t& word) {
    uint64_t first = 0, second = 0;
    word = 0;
    NekoNvRngResult result = NEKO_NV_RNG_NOT_READY;
    if (take_word(attempt, first) && take_word(attempt, second)) {
        if (first == second) result = NEKO_NV_RNG_HEALTH_FAILURE;
        else {
            word = second;
            result = NEKO_NV_RNG_OK;
        }
    }
    wipe(&first, sizeof(first));
    wipe(&second, sizeof(second));
    return result;
}

NekoNvRngResult native_pair(uint64_t& word) {
    // SpinLock disables local interrupts, so CPUID and RDRAND are on the
    // same CPU. The lock is held for at most two bounded retry loops, not an
    // entire multi-KiB request. No unsupported instruction is run.
    sync::ScopedLock guard(rng_lock);
    auto result = source_status_locked();
    if (result != NEKO_NV_RNG_OK) { word = 0; return result; }
    auto attempt = [](uint64_t& v) { return rdrand_attempt(v); };
    result = take_pair(attempt, word);
    if (result == NEKO_NV_RNG_HEALTH_FAILURE) unhealthy = true;
    return result;
}

template<class Pair>
NekoNvRngResult fill_words(void* output, uint64_t size, Pair& pair) {
    auto* bytes = static_cast<uint8_t*>(output);
    for (uint64_t offset = 0; offset < size;) {
        uint64_t word = 0;
        NekoNvRngResult result = pair(word);
        if (result != NEKO_NV_RNG_OK) {
            wipe(&word, sizeof(word));
            // An error after any successful prefix leaves no partial usable
            // output. Volatile erase is not optimized out.
            wipe(bytes, size);
            return result;
        }
        uint64_t part = size - offset < sizeof(word) ? size - offset : sizeof(word);
        mem::copy(bytes + offset, &word, part);
        offset += part;
        wipe(&word, sizeof(word));
    }
    return NEKO_NV_RNG_OK;
}
} // namespace

extern "C" NekoNvRngResult neko_nv_rng_status() {
    sync::ScopedLock guard(rng_lock);
    return source_status_locked();
}

extern "C" NekoNvRngResult neko_nv_rng_fill(void* output, uint64_t size) {
    if (!valid_output(output, size)) return NEKO_NV_RNG_INVALID;
    auto native = [](uint64_t& word) { return native_pair(word); };
    return fill_words(output, size, native);
}

extern "C" int neko_nv_rng_private_check() {
    // These scripted words exist exclusively inside this private diagnostic.
    // A normal RNG request has no injection option, never calls these sources,
    // and cannot select this fixture. The probes are not entropy samples.
    unsigned count = 0;
    uint64_t word = 0x12345678;
    auto fails = [&](uint64_t& v) {
        ++count; v = 0xFEDCBA98ull; // nonzero destination but CF unavailable
        return false;
    };
    if (take_pair(fails, word) != NEKO_NV_RNG_NOT_READY || count != kAttempts || word != 0)
        return 0;
    count = 0;
    auto repeated = [&](uint64_t& v) { ++count; v = 0x123456789ABCDEF0ull; return true; };
    if (take_pair(repeated, word) != NEKO_NV_RNG_HEALTH_FAILURE || count != 2 || word != 0)
        return 0;

    uint8_t output[13];
    mem::set(output, 0xA5, sizeof(output));
    count = 0;
    auto partial = [&](uint64_t& v) {
        ++count;
        if (count == 1) { v = 0x54A1C3B289E210FEull; return true; }
        return false;
    };
    auto partial_pair = [&](uint64_t& v) {
        // First pair succeeds; second pair loses carry repeatedly.
        unsigned start = count;
        auto attempt = [&](uint64_t& x) {
            if (start == 0 && count == 1) { ++count; x = 0x9988776655443322ull; return true; }
            return partial(x);
        };
        return take_pair(attempt, v);
    };
    if (fill_words(output, sizeof(output), partial_pair) != NEKO_NV_RNG_NOT_READY ||
        count != 2 + kAttempts) return 0;
    for (uint8_t b : output) if (b) return 0;

    count = 0;
    auto scripted = [&](uint64_t& v) {
        const uint64_t words[] = {0, 0x0807060504030201ull, 0xFEDCBA9876543210ull, 0x100F0E0D0C0B0A09ull};
        if (count >= 4) return false;
        v = words[count++];
        return true; // a carry-valid zero first word is legitimate
    };
    auto scripted_pair = [&](uint64_t& v) { return take_pair(scripted, v); };
    bool ok = fill_words(output, sizeof(output), scripted_pair) == NEKO_NV_RNG_OK && count == 4;
    for (uint64_t i = 0; i < sizeof(output); ++i) ok &= output[i] == uint8_t(i + 1);
    wipe(output, sizeof(output));
    return ok;
}
