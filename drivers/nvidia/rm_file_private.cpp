// Private anonymous native File lifetime of a real empty RM file-private
// constructor, using the anonymous fixture role. The named control File now
// owns the same actual constructor in its separate role, never an RM
// client/device descriptor, producer, mapping, or authority.
#include <neko/runtime.hpp>
#include <neko/firmware_boot.hpp>
#include "port.h"
#include "rm_file_private.h"

using namespace neko;
namespace {
struct OpenRequest {
    uint32_t fail_stage;
    NekoNvEmptyFileAttempt attempt;
};
// One serialized boot-thread fixture. Node context is stable static storage,
// not a stack pointer that might outlive open; private ops are never named.
OpenRequest request{};
bool fixture_running, opening;
uint32_t completed;
uint64_t actual_poll_checks;

bool counts_match(uint32_t n) {
    NekoNvEmptyFileCounts c{};
    return neko_nv_empty_file_counts(NEKO_NV_EMPTY_ANONYMOUS, &c) &&
           c.records == n && c.event_locks == n && c.va_locks == n;
}

int64_t open_empty(void* supplied, uint32_t flags, void*& context) {
    context = nullptr;
    if (!fixture_running || !opening || supplied != &request || flags != vfs::kRead)
        return proc::kErrAccess;
    NekoNvEmptyFile* owner = nullptr;
    const int result = neko_nv_empty_file_create(request.fail_stage, &request.attempt, &owner);
    if (result == 1 && owner) { context = owner; return 0; }
    if (owner) panic("nvidia: unexpected partial private File owner");
    return result == 0 ? proc::kErrNoMemory : result == -2 ? proc::kErrLimit : proc::kErrIo;
}

void close_empty(void* context, uint32_t) {
    // Actual last File reference. A nonempty/private active record cannot be
    // silently freed or passed to uninitialized rm_cleanup_file_private.
    if (!neko_nv_empty_file_destroy(static_cast<NekoNvEmptyFile*>(context), NEKO_NV_EMPTY_ANONYMOUS))
        panic("nvidia: private empty File retirement invariant failed");
}

int64_t control_empty(void*, uint32_t, uint64_t, uint64_t) { return proc::kErrNotSupported; }
uint32_t poll_empty(void* context, uint32_t) {
    // The actual typed File callback reads its own real empty event state.
    // No producer or consumer is admitted, so a nonempty state is a bug;
    // never claim a synthetic GPU event or a writable/ready stream.
    if (neko_nv_empty_file_poll(static_cast<NekoNvEmptyFile*>(context), NEKO_NV_EMPTY_ANONYMOUS) != 0)
        panic("nvidia: unexpected event in unadmitted private File");
    __atomic_add_fetch(&actual_poll_checks, 1ull, __ATOMIC_RELAXED);
    return 0;
}
const vfs::PerOpenDeviceOps empty_ops{open_empty, close_empty, control_empty};

int64_t open_private(uint32_t fail_stage, vfs::File*& file, NekoNvEmptyFileAttempt& attempt) {
    file = nullptr;
    attempt = {};
    if (!fixture_running || opening) return proc::kErrIo;
    request = {fail_stage, {}};
    opening = true;
    int64_t result = vfs::open_per_open_poll_object(&empty_ops, poll_empty, &request, vfs::kRead, file);
    opening = false;
    attempt = request.attempt;
    request = {};
    return result;
}

void release(vfs::File*& held) {
    if (held) { vfs::close(held); held = nullptr; }
}

NekoNvEmptyFile* owner_of(vfs::File* held, uint64_t generation = 0) {
    // No descriptor, user pointer, or retired File is used. The native held
    // File pins the exact private ops context throughout every owner access.
    auto* owner = static_cast<NekoNvEmptyFile*>(vfs::per_open_context(held, &empty_ops));
    if (!owner || (generation && neko_nv_empty_file_generation(owner) != generation)) return nullptr;
    return owner;
}

bool open_checked(vfs::File*& f) {
    NekoNvEmptyFileAttempt attempt{};
    return open_private(0, f, attempt) == 0 && f && attempt.reached == 3 &&
           attempt.acquired == 7 && !attempt.released;
}

bool fail_checked(uint32_t stage) {
    vfs::File* f = nullptr;
    NekoNvEmptyFileAttempt attempt{};
    const int64_t result = open_private(stage, f, attempt);
    uint32_t prior = (1u << (stage - 1)) - 1;
    const bool expected = result == proc::kErrNoMemory && !f && attempt.reached == stage &&
                          attempt.acquired == prior && attempt.released == prior;
    release(f);
    return expected && counts_match(0);
}

bool lifetime_check() {
    vfs::File *a = nullptr, *b = nullptr, *alias = nullptr, *watched = nullptr,
              *fresh = nullptr, *wrong = nullptr, *unexpected = nullptr, *mapping = nullptr;
    vfs::FileWatch watch;
    NekoNvEmptyFile *pa = nullptr, *pb = nullptr, *pf = nullptr;
    uint64_t old_generation = 0, b_generation = 0;
    const uint64_t prior_polls = __atomic_load_n(&actual_poll_checks, __ATOMIC_RELAXED);
    bool ok = false;
    if (!counts_match(0) || !fail_checked(1) || !fail_checked(2) || !fail_checked(3)) goto done;
    if (!open_checked(a) || !counts_match(1) || !open_checked(b) || !counts_match(2)) goto done;
    pa = owner_of(a); pb = owner_of(b);
    if (!pa || !pb || pa == pb) goto done;
    old_generation = neko_nv_empty_file_generation(pa);
    b_generation = neko_nv_empty_file_generation(pb);
    if (!old_generation || b_generation <= old_generation ||
        owner_of(b, old_generation) || !neko_nv_empty_file_check(pa, NEKO_NV_EMPTY_ANONYMOUS) ||
        !neko_nv_empty_file_check(pb, NEKO_NV_EMPTY_ANONYMOUS) ||
        neko_nv_empty_file_check(pa, NEKO_NV_EMPTY_CONTROL) ||
        !neko_nv_empty_file_lock_check(pa, pb, NEKO_NV_EMPTY_ANONYMOUS)) goto done;
    if (vfs::open("/dev/null", vfs::kRead, wrong) < 0 || !wrong || owner_of(wrong) ||
        !vfs::supports_poll_events(a) || !vfs::supports_poll_events(b) ||
        vfs::control(a, 0, 0) != proc::kErrNotSupported ||
        vfs::retain_mapping(a, mapping) != proc::kErrNotSupported || mapping ||
        vfs::poll(a, vfs::kPollIn | vfs::kPollOut) || vfs::poll(b, vfs::kPollIn | vfs::kPollOut)) goto done;
    alias = vfs::try_dup(a);
    if (alias != a || owner_of(alias, old_generation) != pa || vfs::watch_attach(a, watch) < 0 ||
        !vfs::watch_matches(watch, a) || vfs::watch_matches(watch, b) || !vfs::watch_attached(watch)) goto done;
    watched = vfs::watch_acquire(watch);
    if (watched != a || owner_of(watched, old_generation) != pa) goto done;
    release(a);
    if (!counts_match(2) || !vfs::watch_attached(watch)) goto done;
    release(alias);
    if (!counts_match(2) || !neko_nv_empty_file_check(owner_of(watched, old_generation), NEKO_NV_EMPTY_ANONYMOUS) ||
        vfs::poll(watched, vfs::kPollIn)) goto done;
    release(watched); // actual last close of A, watch retires before its private state
    pa = nullptr;
    unexpected = vfs::watch_acquire(watch);
    if (!counts_match(1) || vfs::watch_attached(watch) || unexpected) goto done;
    if (!open_checked(fresh) || !counts_match(2) || owner_of(fresh, old_generation) || vfs::watch_matches(watch, fresh)) goto done;
    pf = owner_of(fresh);
    if (!pf || neko_nv_empty_file_generation(pf) <= b_generation || !vfs::supports_poll_events(fresh) ||
        !neko_nv_empty_file_check(pf, NEKO_NV_EMPTY_ANONYMOUS) || vfs::poll(fresh, vfs::kPollIn | vfs::kPollOut)) goto done;
    release(fresh);
    if (!counts_match(1) || !neko_nv_empty_file_check(owner_of(b, b_generation), NEKO_NV_EMPTY_ANONYMOUS)) goto done;
    release(b);
    ok = counts_match(0) && __atomic_load_n(&actual_poll_checks, __ATOMIC_RELAXED) == prior_polls + 4;
done:
    // All refs are real held Files, including on failure. A watch does not
    // grant a strong reference or keep a retired private owner alive.
    vfs::watch_detach(watch);
    if (mapping) vfs::release_mapping(mapping); // impossible on this typed File; no PTE installed
    release(unexpected); release(watched); release(alias); release(a);
    release(b); release(fresh); release(wrong);
    return ok && counts_match(0);
}
} // namespace

extern "C" int neko_nv_empty_file_idle() {
    return !opening && !fixture_running && neko_nv_empty_file_all_cold();
}

extern "C" int neko_nv_empty_file_fixture() {
    if (!sysinfo::integration_test_requested() || proc::current() || exc::state()->irq_depth ||
        !neko_nv_can_sleep() || !neko_nv_port_base_check() || !neko_nv_empty_file_idle()) return 0;
    fixture_running = true;
    bool ok = lifetime_check();
    fixture_running = false;
    if (!ok || !neko_nv_empty_file_idle()) return 0;
    __atomic_add_fetch(&completed, 1u, __ATOMIC_RELEASE);
    term::write("[nvidia] actual empty RM file-private constructor, three rollback stages, native VA locks and anonymous File retirement verified; no RM client or event\n");
    return 1;
}

extern "C" int neko_nv_empty_file_fixture_status() {
    // The actual two private startup passes, separated by base shutdown and
    // restart, must both have completed. Named control owners may now be
    // live; anonymous fixture state remains retired and immutable.
    return __atomic_load_n(&completed, __ATOMIC_ACQUIRE) == 2 && !opening &&
           !fixture_running && counts_match(0);
}
