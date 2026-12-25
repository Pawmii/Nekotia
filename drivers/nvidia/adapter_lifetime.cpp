// Native signed module software lifetime only. A held ticket does not prove
// a PCI/IRQ/remapper owner or access grant. No registry lock crosses PCI,
// display, heap, vendor code, firmware I/O, other locks or logging.
#include <neko/runtime.hpp>
#include <neko/sched.hpp>
#include "adapter_lifetime.h"
#include "port.h"
#include "bridge.h"

using namespace neko;
extern "C" int neko_nv_init_fixture_allowed();
namespace {
constexpr uint32_t kOwners = 64, kRefs = 128;
enum class Role : uint8_t { None, Native, PrivateSoftware };
enum class Stage : uint8_t { Empty, Constructing, Live, Closing, Detaching, Retired, Reclaiming, Spent };
enum class Admission : uint8_t { Open, Sealed, Terminal };
enum class Key : uint8_t { Owner, Native, Pending };
struct Record {
    NekoNvAdapterView view;
    uint64_t generation;
    uint32_t refs;
    Role role;
    Stage stage;
};
struct Held { uint64_t token, generation; uint32_t index; Role role; };

bool empty(const NekoNvAdapterRef& ref) { return !ref.token && !ref.generation; }
bool empty(const NekoNvAdapterView& view) {
    return !view.owner && !view.native && !view.pending && !view.index;
}
class Registry {
    sync::SpinLock lock{};
    Record records[kOwners]{};
    Held refs[kRefs]{};
    uint64_t next_generation = 1, next_token = 1;
    Admission admission = Admission::Open;

    Record* record(uint64_t gen) {
        if (!gen) return nullptr;
        for (auto& r : records) if (r.generation == gen) return &r;
        return nullptr;
    }
    Held* held(const NekoNvAdapterRef& ref) {
        if (!ref.token || !ref.generation) return nullptr;
        for (auto& h : refs) if (h.token == ref.token && h.generation == ref.generation) return &h;
        return nullptr;
    }
    Record* held_record(Held* h) {
        if (!h || h->index >= kOwners) return nullptr;
        auto& r = records[h->index];
        return r.generation == h->generation && r.role == h->role && r.refs && r.view.owner ? &r : nullptr;
    }
    bool aliases(void* pointer) const {
        if (!pointer) return false;
        for (const auto& r : records)
            if (r.view.owner == pointer || r.view.native == pointer || r.view.pending == pointer) return true;
        return false;
    }
    bool zero_refs() const {
        for (const auto& r : records) if (r.refs) return false;
        for (const auto& h : refs) if (h.token || h.generation || h.index || h.role != Role::None) return false;
        return true;
    }
    bool closed_for_reclaim() const {
        if (admission != Admission::Terminal || !zero_refs()) return false;
        for (const auto& r : records)
            if (r.stage != Stage::Empty && r.stage != Stage::Spent && r.stage != Stage::Retired) return false;
        return true;
    }
public:
    bool begin(Role role, uint32_t index, void* owner, void* native, NekoNvAdapterBuild& out) {
        sync::ScopedLock guard(lock);
        if (admission != Admission::Open || index >= kOwners || !owner || out.generation ||
            records[index].stage != Stage::Empty || aliases(owner) || aliases(native) ||
            !next_generation || next_generation == ~uint64_t(0) ||
            (role == Role::Native ? !native : role != Role::PrivateSoftware || native)) return false;
        // owner and native may be the same numerical address: nv_state_t
        // is the first member of the actual constructed C wrapper.
        const uint64_t gen = next_generation++;
        records[index] = {{owner, native, nullptr, index}, gen, 0, role, Stage::Constructing};
        out.generation = gen;
        return true;
    }
    bool construct_view(const NekoNvAdapterBuild& t, NekoNvAdapterView& out) {
        sync::ScopedLock guard(lock);
        auto* r = record(t.generation);
        if (!r || r->stage != Stage::Constructing || r->refs || admission != Admission::Open) return false;
        out = r->view; return true;
    }
    bool bind(const NekoNvAdapterBuild& t, void* pending) {
        sync::ScopedLock guard(lock);
        auto* r = record(t.generation);
        if (admission != Admission::Open || !r || r->stage != Stage::Constructing || r->role != Role::Native ||
            r->refs || r->view.pending || !pending || aliases(pending)) return false;
        r->view.pending = pending; return true;
    }
    bool publish(NekoNvAdapterBuild& t) {
        sync::ScopedLock guard(lock);
        auto* r = record(t.generation);
        if (admission != Admission::Open || !r || r->stage != Stage::Constructing || r->refs ||
            !r->view.owner || (r->role == Role::Native ? !r->view.native || !r->view.pending :
                r->role != Role::PrivateSoftware || r->view.native || r->view.pending)) return false;
        r->stage = Stage::Live; t = {}; return true;
    }
    bool hold(Role role, Key key, const void* value, NekoNvAdapterRef& out) {
        sync::ScopedLock guard(lock);
        if (!value || !empty(out) || admission == Admission::Terminal ||
            !next_token || next_token == ~uint64_t(0)) return false;
        Held* slot = nullptr;
        for (auto& h : refs) if (!h.token && !h.generation && !h.index && h.role == Role::None) { slot = &h; break; }
        if (!slot) return false;
        for (uint32_t i = 0; i < kOwners; ++i) {
            auto& r = records[i];
            if (r.stage != Stage::Live || r.role != role || r.refs >= kRefs) continue;
            const void* identity = key == Key::Owner ? r.view.owner : key == Key::Native ? r.view.native : r.view.pending;
            if (identity != value) continue;
            const uint64_t token = next_token++;
            *slot = {token, r.generation, i, r.role};
            ++r.refs;
            out = {token, r.generation}; return true;
        }
        return false;
    }
    bool view(const NekoNvAdapterRef& ref, NekoNvAdapterView& out) {
        sync::ScopedLock guard(lock);
        auto* r = held_record(held(ref));
        if (!r || r->stage != Stage::Live || admission == Admission::Terminal) return false;
        out = r->view; return true;
    }
    bool release(NekoNvAdapterRef& ref) {
        sync::ScopedLock guard(lock);
        Held* h = held(ref); Record* r = held_record(h);
        if (!r || (r->stage != Stage::Live && r->stage != Stage::Closing)) return false;
        --r->refs; *h = {}; ref = {}; return true;
    }
    bool abort(NekoNvAdapterBuild& t, NekoNvAdapterReclaim& reclaim, NekoNvAdapterView& out) {
        sync::ScopedLock guard(lock);
        auto* r = record(t.generation);
        if (admission != Admission::Open || !r || r->stage != Stage::Constructing || r->refs || reclaim.generation) return false;
        // No vendor admission occurred, and the actual private caller has
        // verified rollback of its pending descriptor/reservation.
        r->stage = Stage::Reclaiming;
        reclaim.generation = r->generation; out = r->view; t = {}; return true;
    }
    bool finish(NekoNvAdapterReclaim& reclaim) {
        sync::ScopedLock guard(lock);
        auto* r = record(reclaim.generation);
        if (!r || r->stage != Stage::Reclaiming || r->refs) return false;
        r->view = {}; r->role = Role::None; r->stage = Stage::Spent;
        reclaim = {}; return true;
    }
    bool seal(uint32_t expected_live) {
        sync::ScopedLock guard(lock);
        if (admission != Admission::Open) return false;
        uint32_t live = 0;
        for (const auto& r : records) {
            if (r.stage != Stage::Empty && r.stage != Stage::Spent && r.stage != Stage::Live) return false;
            if (r.stage == Stage::Live) ++live;
        }
        if (live != expected_live) return false;
        admission = Admission::Sealed; return true;
    }
    bool close_all() {
        sync::ScopedLock guard(lock);
        // Irreversible admission closure even when a held reference makes
        // teardown busy. Existing exact tickets can still release.
        admission = Admission::Terminal;
        for (auto& r : records) if (r.stage == Stage::Live) r.stage = Stage::Closing;
        if (!zero_refs()) return false;
        for (const auto& r : records)
            if (r.stage != Stage::Empty && r.stage != Stage::Spent && r.stage != Stage::Closing && r.stage != Stage::Retired) return false;
        return true;
    }
    int next_close(NekoNvAdapterClose& close, NekoNvAdapterView& out) {
        sync::ScopedLock guard(lock);
        if (admission != Admission::Terminal || !zero_refs() || close.generation) return -1;
        for (const auto& r : records)
            if (r.stage != Stage::Empty && r.stage != Stage::Spent && r.stage != Stage::Closing && r.stage != Stage::Retired) return -1;
        for (auto& r : records) if (r.stage == Stage::Closing) {
            r.stage = Stage::Detaching; close.generation = r.generation; out = r.view; return 1;
        }
        return 0;
    }
    bool close_view(const NekoNvAdapterClose& close, NekoNvAdapterView& out) {
        sync::ScopedLock guard(lock);
        auto* r = record(close.generation);
        if (admission != Admission::Terminal || !zero_refs() || !r || r->stage != Stage::Detaching) return false;
        out = r->view; return true;
    }
    bool closed(NekoNvAdapterClose& close) {
        sync::ScopedLock guard(lock);
        auto* r = record(close.generation);
        if (admission != Admission::Terminal || !zero_refs() || !r || r->stage != Stage::Detaching) return false;
        // Actual caller has already retired its exact cooperative reservation
        // and detached pending metadata. Retain both raw storage addresses
        // as tombstones until every record is retired and refs truly zero.
        r->stage = Stage::Retired; close = {}; return true;
    }
    int next_reclaim(NekoNvAdapterReclaim& reclaim, NekoNvAdapterView& out) {
        sync::ScopedLock guard(lock);
        if (!closed_for_reclaim() || reclaim.generation) return -1;
        for (auto& r : records) if (r.stage == Stage::Retired) {
            r.stage = Stage::Reclaiming; reclaim.generation = r.generation; out = r.view; return 1;
        }
        return 0;
    }
    bool cold() {
        sync::ScopedLock guard(lock);
        if (!zero_refs()) return false;
        for (const auto& r : records)
            if ((r.stage != Stage::Empty && r.stage != Stage::Spent) || r.role != Role::None || !empty(r.view)) return false;
        return true;
    }
    // Only a local private registry fixture calls this; no production reset.
    // Exhaustion leaves any existing exact references and outputs unchanged.
    void exhaust_fixture_tokens() { sync::ScopedLock guard(lock); next_token = ~uint64_t(0); }
};
Registry native_registry{};
}

extern "C" int neko_nv_adapter_hold_state(const void* owner, NekoNvAdapterRef* out) {
    return out && native_registry.hold(Role::Native, Key::Owner, owner, *out);
}
extern "C" int neko_nv_adapter_hold_native(const void* native, NekoNvAdapterRef* out) {
    return out && native_registry.hold(Role::Native, Key::Native, native, *out);
}
extern "C" int neko_nv_adapter_hold_dma(const void* pending, NekoNvAdapterRef* out) {
    return out && native_registry.hold(Role::Native, Key::Pending, pending, *out);
}
extern "C" int neko_nv_adapter_ref_view(const NekoNvAdapterRef* ref, NekoNvAdapterView* out) {
    return ref && out && native_registry.view(*ref, *out);
}
extern "C" int neko_nv_adapter_ref_current(const NekoNvAdapterRef* ref) {
    NekoNvAdapterView view{};
    return neko_nv_adapter_ref_view(ref, &view);
}
extern "C" int neko_nv_adapter_ref_release(NekoNvAdapterRef* ref) {
    return ref && native_registry.release(*ref);
}
extern "C" int neko_nv_adapter_lifetime_begin(uint32_t index, void* owner, void* native, NekoNvAdapterBuild* out) {
    return out && native_registry.begin(Role::Native, index, owner, native, *out);
}
extern "C" int neko_nv_adapter_construct_view(const NekoNvAdapterBuild* build, NekoNvAdapterView* out) {
    return build && out && native_registry.construct_view(*build, *out);
}
extern "C" int neko_nv_adapter_bind_pending(const NekoNvAdapterBuild* build, void* pending) {
    return build && native_registry.bind(*build, pending);
}
extern "C" int neko_nv_adapter_lifetime_publish(NekoNvAdapterBuild* build) {
    return build && native_registry.publish(*build);
}
extern "C" int neko_nv_adapter_lifetime_abort(NekoNvAdapterBuild* build, NekoNvAdapterReclaim* reclaim, NekoNvAdapterView* out) {
    return build && reclaim && out && native_registry.abort(*build, *reclaim, *out);
}
extern "C" int neko_nv_adapter_lifetime_finish_reclaim(NekoNvAdapterReclaim* reclaim) {
    return reclaim && native_registry.finish(*reclaim);
}
extern "C" int neko_nv_adapter_lifetime_seal(uint32_t expected_live) { return native_registry.seal(expected_live); }
extern "C" int neko_nv_adapter_lifetime_close_all() { return native_registry.close_all(); }
extern "C" int neko_nv_adapter_lifetime_next_close(NekoNvAdapterClose* close, NekoNvAdapterView* out) {
    return close && out ? native_registry.next_close(*close, *out) : -1;
}
extern "C" int neko_nv_adapter_close_view(const NekoNvAdapterClose* close, NekoNvAdapterView* out) {
    return close && out && native_registry.close_view(*close, *out);
}
extern "C" int neko_nv_adapter_lifetime_closed(NekoNvAdapterClose* close) {
    return close && native_registry.closed(*close);
}
extern "C" int neko_nv_adapter_lifetime_next_reclaim(NekoNvAdapterReclaim* reclaim, NekoNvAdapterView* out) {
    return reclaim && out ? native_registry.next_reclaim(*reclaim, *out) : -1;
}
extern "C" int neko_nv_adapter_lifetime_cold() { return native_registry.cold(); }
extern "C" void neko_nv_adapter_lifetime_fault() {
    panic("NVIDIA adapter software owner invariant failed; storage retained");
}

extern "C" int neko_nv_adapter_lifetime_check() {
    if (!neko_nv_init_fixture_allowed() || !neko_nv_can_sleep() || !native_registry.cold()) return 0;
    // Same actual bounded registry, independent private role. There is no
    // fabricated nv_state_t, PCI handle, GPU, pending DMA device or grant.
    auto* owner = static_cast<uint64_t*>(heap::alloc(sizeof(uint64_t)));
    auto* aborted = static_cast<uint64_t*>(heap::alloc(sizeof(uint64_t)));
    void* storage = heap::alloc(sizeof(Registry));
    if (!owner || !aborted || !storage) {
        if (owner) heap::free(owner);
        if (aborted) heap::free(aborted);
        if (storage) heap::free(storage);
        return 0;
    }
    *owner = 0x123456789abcdef0ull;
    *aborted = 0xfedcba9876543210ull;
    const uint64_t owner_address = reinterpret_cast<uint64_t>(owner);
    auto* book = new (storage) Registry{};
    NekoNvAdapterBuild build{}, private_build{};
    NekoNvAdapterRef a{}, b{}, denied{};
    NekoNvAdapterView view{};
    NekoNvAdapterClose closing{};
    NekoNvAdapterReclaim reclaim{};
    // Same real private construction abort: owner stays retained until the
    // exact reclaim receipt. No native callback or hardware role exists.
    if (!book->begin(Role::PrivateSoftware, 1, aborted, nullptr, private_build) ||
        book->hold(Role::Native, Key::Native, aborted, denied) ||
        book->hold(Role::PrivateSoftware, Key::Owner, aborted, denied) ||
        !book->abort(private_build, reclaim, view) || private_build.generation ||
        view.owner != aborted || view.native || view.pending || view.index != 1 ||
        *aborted != 0xfedcba9876543210ull || book->cold()) neko_nv_adapter_lifetime_fault();
    heap::free(aborted);
    if (!book->finish(reclaim) || reclaim.generation || !book->cold() ||
        book->begin(Role::PrivateSoftware, 1, owner, nullptr, private_build)) neko_nv_adapter_lifetime_fault();
    const auto owner_match = [&] { return view.owner == owner && !view.native && !view.pending && view.index == 0; };
    // Failure after publication may not silently release a still-owned
    // actual allocation. This is an internal test invariant, not a GPU test.
    if (!book->begin(Role::PrivateSoftware, 0, owner, nullptr, build) ||
        book->seal(0) || !book->construct_view(build, view) || !owner_match() ||
        book->hold(Role::Native, Key::Owner, owner, denied) ||
        book->hold(Role::PrivateSoftware, Key::Owner, owner, denied) ||
        !book->publish(build) || build.generation || book->seal(0) || !book->seal(1) ||
        book->hold(Role::Native, Key::Native, owner, denied) ||
        book->hold(Role::Native, Key::Pending, owner, denied) ||
        book->hold(Role::Native, Key::Owner, owner, denied) || !empty(denied) ||
        !book->hold(Role::PrivateSoftware, Key::Owner, owner, a) ||
        !book->hold(Role::PrivateSoftware, Key::Owner, owner, b) ||
        a.generation != b.generation || a.token == b.token ||
        !book->view(a, view) || !owner_match()) neko_nv_adapter_lifetime_fault();
    auto stale = a;
    auto wrong = b; ++wrong.generation;
    if (book->release(wrong) || wrong.token != b.token || !book->release(a) || !empty(a) ||
        book->release(stale) || !book->view(b, view) || !owner_match()) neko_nv_adapter_lifetime_fault();
    book->exhaust_fixture_tokens();
    if (book->hold(Role::PrivateSoftware, Key::Owner, owner, denied) || !empty(denied) ||
        book->close_all() || book->view(b, view) || book->next_close(closing, view) != -1 ||
        *owner != 0x123456789abcdef0ull || !book->release(b) || !empty(b) ||
        !book->close_all() || book->next_close(closing, view) != 1 || !owner_match() ||
        !book->close_view(closing, view) || !owner_match() ||
        book->next_reclaim(reclaim, view) != -1 ||
        !book->closed(closing) || closing.generation || book->next_close(closing, view) != 0 ||
        book->next_reclaim(reclaim, view) != 1 || !owner_match() || book->cold()) neko_nv_adapter_lifetime_fault();
    // Actual allocation returned only after precise last-ticket retirement.
    // The terminal registry remains nonadmitting even after freeing backing.
    heap::free(owner);
    const auto* retired_identity = reinterpret_cast<const void*>(owner_address);
    if (!book->finish(reclaim) || reclaim.generation || !book->cold() ||
        book->release(stale) || book->hold(Role::PrivateSoftware, Key::Owner, retired_identity, denied) ||
        book->begin(Role::PrivateSoftware, 2, const_cast<void*>(retired_identity), nullptr, build)) neko_nv_adapter_lifetime_fault();
    heap::free(storage);
    neko_nv_log("[nvidia] actual private software adapter ticket lifetime and terminal retirement verified; no GPU or device grant\n");
    return 1;
}
