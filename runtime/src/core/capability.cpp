// Permanent kernel-owned typed capability File/ref foundation. This is
// not a user credential implementation: no authority/grant is exported,
// no FD is issued, no rights are conferred and no vendor FD ABI is supplied.
#include <neko/runtime.hpp>
#include <neko/capability.hpp>
#include <neko/firmware_boot.hpp>

namespace neko::capability {

struct Authority {
    uint64_t generation;
    bool live;
    // The only currently registered purpose is an unprivileged fixture.
    // No NVIDIA, fabric, storage, process or other operational issuer.
    bool fixture_only;
};
struct Object {
    const Authority* issuer;
    uint64_t issuer_generation;
    uint64_t generation;
    bool live;
};

namespace {
constexpr unsigned kIssuers = 8, kObjects = 32;
Authority issuers[kIssuers];
Object objects[kObjects];
uint64_t next_generation = 1;
sync::SpinLock registry_lock;
sync::Mutex fixture_lock;
uint64_t live_token_files;

struct Token {
    // Immutable before publication. Permanent registry slots are never
    // deallocated; generations prevent an old File matching a reused slot.
    Identity identity;
};

void release_token(void* context) {
    // Runs at the last VFS node/File reference, possibly under the VFS
    // lock. No authority lock, user process state or signed module call.
    heap::free(context);
    __atomic_sub_fetch(&live_token_files, 1ull, __ATOMIC_ACQ_REL);
}
const vfs::DeviceOps token_ops{
    nullptr, nullptr, nullptr, nullptr, release_token,
    nullptr, nullptr, nullptr, nullptr
};

uint64_t generation_locked() {
    // Never wrap or reuse an identity: exhaustion is explicit failure.
    if (next_generation == ~uint64_t(0)) return 0;
    return next_generation++;
}

Authority* issuer_locked(const Authority* key, uint64_t generation) {
    // Pointer equality only until the address matches a real registry
    // member. A caller cannot make an arbitrary pointer dereference occur.
    if (!key || !generation) return nullptr;
    for (auto& issuer : issuers)
        if (&issuer == key && issuer.live && issuer.generation == generation)
            return &issuer;
    return nullptr;
}
Object* object_locked(const Identity& key) {
    if (!issuer_locked(key.issuer, key.issuer_generation) || !key.object || !key.object_generation)
        return nullptr;
    for (auto& object : objects)
        if (&object == key.object && object.live && object.generation == key.object_generation &&
            object.issuer == key.issuer && object.issuer_generation == key.issuer_generation)
            return &object;
    return nullptr;
}
bool identical(const Identity& a, const Identity& b) {
    return a.issuer == b.issuer && a.issuer_generation == b.issuer_generation &&
           a.object == b.object && a.object_generation == b.object_generation;
}

// These creation/issuance functions are private to the native test. No
// external kernel/module registration hook or user syscall exists. They
// cannot create an operational issuer or attach a hardware authorization.
Identity fixture_issuer() {
    sync::ScopedLock guard(registry_lock);
    for (auto& issuer : issuers) {
        if (issuer.live) continue;
        uint64_t generation = generation_locked();
        if (!generation) break;
        issuer = {generation, true, true};
        return {&issuer, generation, nullptr, 0};
    }
    return {};
}
Identity fixture_object(const Identity& key) {
    sync::ScopedLock guard(registry_lock);
    auto* issuer = issuer_locked(key.issuer, key.issuer_generation);
    if (!issuer || !issuer->fixture_only || key.object || key.object_generation) return {};
    for (auto& object : objects) {
        if (object.live) continue;
        uint64_t generation = generation_locked();
        if (!generation) break;
        object = {issuer, issuer->generation, generation, true};
        return {issuer, issuer->generation, &object, generation};
    }
    return {};
}
bool revoke_object(const Identity& key) {
    sync::ScopedLock guard(registry_lock);
    auto* object = object_locked(key);
    if (!object) return false;
    object->live = false;
    return true;
}
bool revoke_issuer(const Identity& key) {
    sync::ScopedLock guard(registry_lock);
    auto* issuer = issuer_locked(key.issuer, key.issuer_generation);
    if (!issuer || key.object || key.object_generation) return false;
    for (auto& object : objects)
        if (object.live && object.issuer == issuer && object.issuer_generation == key.issuer_generation)
            object.live = false;
    issuer->live = false;
    return true;
}

vfs::File* fixture_file(const Identity& identity) {
    {
        sync::ScopedLock guard(registry_lock);
        if (!object_locked(identity) || !identity.issuer->fixture_only) return nullptr;
    }
    auto* token = static_cast<Token*>(heap::alloc(sizeof(Token)));
    if (!token) return nullptr;
    token->identity = identity;
    __atomic_add_fetch(&live_token_files, 1ull, __ATOMIC_RELAXED);
    // Anonymous file only: never linked into a namespace, installed in a
    // process fd table, or readable/writable as an operational device.
    vfs::File* file = vfs::open_object("capability-fixture", &token_ops, token, vfs::kRead);
    if (!file) {
        release_token(token);
        return nullptr;
    }
    // A racing revocation during object creation cannot publish a useful
    // stale File. No authority lock is held while allocating/closing VFS.
    if (!matches(identity, file)) {
        vfs::close(file);
        return nullptr;
    }
    return file;
}

const Token* typed_token(vfs::File* file) {
    // object_context checks the exact permanent DeviceOps identity, not
    // metadata names, path, minor number, public handle, or user pointer.
    return static_cast<const Token*>(vfs::object_context(file, &token_ops));
}
uint64_t token_files() { return __atomic_load_n(&live_token_files, __ATOMIC_ACQUIRE); }

bool integration_fixture_allowed() {
#if NEKO_HOSTED
    // The hosted kernel has no native Limine integration-test boot fact.
    return false;
#else
    return sysinfo::integration_test_requested();
#endif
}

} // namespace

bool matches(const Identity& expected, vfs::File* file) {
    const Token* token = typed_token(file);
    if (!token || !identical(expected, token->identity)) return false;
    sync::ScopedLock guard(registry_lock);
    return object_locked(expected) != nullptr;
}
vfs::File* retain(const Identity& expected, vfs::File* file) {
    const Token* token = typed_token(file);
    if (!token || !identical(expected, token->identity)) return nullptr;
    sync::ScopedLock guard(registry_lock);
    if (!object_locked(expected)) return nullptr;
    // Atomic File ref increment while the registry identity is live.
    // Revocation denies future matching even for held File references.
    return vfs::try_dup(file);
}

bool fixture_check(vfs::File* metadata, vfs::File* untrusted) {
    if (!integration_fixture_allowed() || !metadata) return false;
    sync::MutexGuard fixture_guard(fixture_lock);
    const uint64_t before = token_files();
    Identity issuer = {}, other_issuer = {}, first = {}, other = {}, same_issuer_other = {};
    Identity replacement = {}, fresh_issuer = {}, fresh_object = {};
    vfs::File *original = nullptr, *alias = nullptr, *fresh = nullptr, *wrong = nullptr, *last = nullptr;
    // Wrong-type rejection is a genuine VFS file, in addition to the
    // actual protected metadata and optional current guest file supplied
    // by the diagnostic caller. No supplied File is transferred or closed.
    if (vfs::open("/dev/null", vfs::kRead, wrong) < 0) return false;

    bool ok = [&]() {
        issuer = fixture_issuer();
        other_issuer = fixture_issuer();
        if (!issuer.issuer || !other_issuer.issuer || issuer.issuer == other_issuer.issuer) return false;
        first = fixture_object(issuer);
        other = fixture_object(other_issuer);
        same_issuer_other = fixture_object(issuer);
        if (!first.object || !other.object || !same_issuer_other.object || same_issuer_other.object == first.object) return false;
        original = fixture_file(first);
        if (!original || token_files() != before + 1 || !matches(first, original)) return false;
        Identity stale = first;
        ++stale.object_generation;
        Identity wrong_issuer = first;
        wrong_issuer.issuer = other_issuer.issuer;
        wrong_issuer.issuer_generation = other_issuer.issuer_generation;
        Identity wrong_authority_generation = first;
        ++wrong_authority_generation.issuer_generation;
        if (matches(first, metadata) || matches(first, wrong) || matches(first, untrusted) ||
            matches(other, original) || matches(same_issuer_other, original) || matches(stale, original) || matches(wrong_issuer, original) ||
            matches(wrong_authority_generation, original)) return false;
        // Real acquire denial must not manufacture a reference either.
        auto rejected = [&](const Identity& key, vfs::File* f) {
            vfs::File* held = retain(key, f);
            if (held) vfs::close(held);
            return held == nullptr;
        };
        if (!rejected(first, metadata) || !rejected(first, wrong) || !rejected(first, untrusted) ||
            !rejected(other, original) || !rejected(same_issuer_other, original) || !rejected(stale, original)) return false;
        uint8_t byte = 0x71;
        if (vfs::read(original, &byte, 1) != proc::kErrNotSupported || byte != 0x71 ||
            vfs::write(original, &byte, 1) != proc::kErrAccess ||
            vfs::control(original, 0, 0) != proc::kErrNotSupported) return false;
        alias = retain(first, original);
        if (!alias || alias != original) return false;
        vfs::close(original);
        original = nullptr;
        if (token_files() != before + 1 || !matches(first, alias)) return false;
        if (!revoke_object(first) || matches(first, alias) || !rejected(first, alias)) return false;
        replacement = fixture_object(issuer);
        if (!replacement.object || replacement.object != first.object ||
            replacement.object_generation == first.object_generation) return false;
        fresh = fixture_file(replacement);
        if (!fresh || !matches(replacement, fresh) || matches(first, fresh) ||
            matches(replacement, alias) || !rejected(first, fresh) || !rejected(replacement, alias)) return false;
        if (!revoke_issuer(issuer) || matches(replacement, fresh) || !rejected(replacement, fresh)) return false;
        // Reuse the exact authority slot while both old File refs still
        // exist. Both issuer and object generations must change.
        fresh_issuer = fixture_issuer();
        if (!fresh_issuer.issuer || fresh_issuer.issuer != issuer.issuer ||
            fresh_issuer.issuer_generation == issuer.issuer_generation) return false;
        fresh_object = fixture_object(fresh_issuer);
        if (!fresh_object.object) return false;
        last = fixture_file(fresh_object);
        if (!last || !matches(fresh_object, last) || matches(replacement, last) ||
            matches(fresh_object, fresh) || matches(fresh_object, alias)) return false;
        return token_files() == before + 3;
    }();

    // All failure paths revoke only exact owned generations and release
    // only references acquired by this fixture, never supplied descriptors.
    if (issuer.issuer) revoke_issuer(issuer);
    if (other_issuer.issuer) revoke_issuer(other_issuer);
    if (fresh_issuer.issuer) revoke_issuer(fresh_issuer);
    vfs::close(original);
    vfs::close(alias);
    vfs::close(fresh);
    vfs::close(last);
    vfs::close(wrong);
    return ok && token_files() == before;
}
} // namespace neko::capability
