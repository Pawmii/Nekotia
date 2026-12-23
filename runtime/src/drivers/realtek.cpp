// Realtek RTL8168H/8111H and RTL8139C+ (QEMU). Both use 16-byte C+ descriptors.
// One poller owns RX. TX never waits for a missing cable while holding the IP stack lock.
// Register references: Realtek RTL8139C+/RTL8169 manuals and Linux r8169_main.c (8168H OCP).
#include <neko/runtime.hpp>

namespace neko::drivers {
namespace {

constexpr unsigned kSlots = 64, kBuffer = 2048, kPages = kSlots * kBuffer / 4096;
constexpr uint32_t kOwn = 1u << 31, kEnd = 1u << 30, kWhole = 3u << 28, kRxError = 1u << 21;
constexpr unsigned kTxBase = 0x20, kCommand = 0x37, kMask = 0x3c, kStatus = 0x3e,
                   kTxConfig = 0x40, kRxConfig = 0x44, kConfig = 0x50, kPhyStatus = 0x6c,
                   kMacOcp = 0xb0, kPhyOcp = 0xb8, kMcu = 0xd3, kCPlus = 0xe0, kRxBase = 0xe4;

struct Descriptor {
    uint32_t flags, options;
    uint64_t address;
};
static_assert(sizeof(Descriptor) == 16);

struct Card {
    volatile uint8_t* regs;
    bool gigabit;
    uint32_t index, next;
    sync::SpinLock lock;
    Descriptor *rx, *tx;
    uint8_t *input, *output;

    volatile uint8_t& b(unsigned offset) { return regs[offset]; }
    volatile uint16_t& w(unsigned offset) { return *reinterpret_cast<volatile uint16_t*>(regs + offset); }
    volatile uint32_t& d(unsigned offset) { return *reinterpret_cast<volatile uint32_t*>(regs + offset); }

    void ring(unsigned offset, Descriptor* entries) {
        uint64_t address = pmm::virt_to_phys(entries);
        d(offset + 4) = uint32_t(address >> 32);
        d(offset) = uint32_t(address);
    }
};

bool link(void* context) {
    auto& c = *static_cast<Card*>(context);
    return c.gigabit ? (c.b(kPhyStatus) & 2) != 0 : (c.b(0x58) & 4) == 0;  // 8139 MediaStatus.LinkBad
}

void submit(Descriptor& desc, unsigned slot, uint32_t flags) {
    desc.options = 0;
    __atomic_store_n(&desc.flags, flags | kOwn | (slot == kSlots - 1 ? kEnd : 0), __ATOMIC_RELEASE);
}

int64_t send_frame(void* context, const void* frame, uint64_t length) {
    auto& c = *static_cast<Card*>(context);
    if (!link(context)) return proc::kErrIo;
    sync::ScopedLock guard(c.lock);
    unsigned i = c.next;
    if (__atomic_load_n(&c.tx[i].flags, __ATOMIC_ACQUIRE) & kOwn) return proc::kErrBusy;
    mem::copy(c.output + i * kBuffer, frame, length);
    submit(c.tx[i], i, kWhole | uint32_t(length));
    c.next = (i + 1) % kSlots;
    c.b(c.gigabit ? 0x38 : 0xd9) = 0x40;  // poll normal-priority TX
    return 0;
}

void poll_rx(uint64_t context) {
    auto& c = *reinterpret_cast<Card*>(context);
    unsigned i = 0;
    for (;;) {
        uint16_t events = c.w(kStatus);
        if (events) c.w(kStatus) = events;
        // 8168 can miss adjacent TX polls. Re-kick a still-owned tail after a burst.
        if (c.gigabit && (events & 0x0c)) {
            sync::ScopedLock guard(c.lock);
            unsigned last = (c.next + kSlots - 1) % kSlots;
            if (__atomic_load_n(&c.tx[last].flags, __ATOMIC_ACQUIRE) & kOwn) c.b(0x38) = 0x40;
        }
        for (unsigned n = 0; n < kSlots; ++n) {
            uint32_t flags = __atomic_load_n(&c.rx[i].flags, __ATOMIC_ACQUIRE);
            if (flags & kOwn) break;
            uint32_t length = flags & 0x3fff;  // includes the Ethernet FCS
            if ((flags & (kWhole | kRxError)) == kWhole && length >= 18 && length <= net::kMaxFrame + 4)
                net::deliver(c.index, c.input + i * kBuffer, length - 4);
            submit(c.rx[i], i, kBuffer);
            i = (i + 1) % kSlots;
        }
        sched::sleep_ms(1);
    }
}

// Extended MAC registers. Byte enables let us leave unrelated fields unchanged.
bool eri_write(Card& c, unsigned offset, unsigned enable, uint32_t value) {
    c.d(0x70) = value;
    c.d(0x74) = 0x80000000u | (enable << 12) | offset;
    uint64_t deadline = time::uptime_ms() + 20;
    while (c.d(0x74) & 0x80000000u) {
        if (time::uptime_ms() >= deadline) return false;
        cpu::pause();
    }
    return true;
}

// On the H revision, standard MII registers are at PHY OCP base 0xa400.
bool phy_write(Card& c, unsigned reg, uint16_t value) {
    c.d(kPhyOcp) = kOwn | ((0xa400u + 2 * reg) << 15) | value;
    uint64_t deadline = time::uptime_ms() + 10;
    while (c.d(kPhyOcp) & kOwn) {
        if (time::uptime_ms() >= deadline) return false;
        cpu::pause();
    }
    return true;
}

bool wake_8168h(Card& c) {
    c.b(0x6f) |= 0xc0;  // keep the PHY PLL on
    c.d(0xf0) |= 1u << 19;  // gate RX while leaving out-of-band mode
    c.b(kCommand) = 0;
    time::sleep_ms(1);
    c.b(kMcu) &= ~0x80;
    constexpr uint32_t fifo = 0xe8deu << 15;
    for (unsigned stage = 0; stage < 2; ++stage) {
        c.d(kMacOcp) = fifo;
        uint16_t state = uint16_t(c.d(kMacOcp));
        c.d(kMacOcp) = kOwn | fifo | (stage ? state | 0x8000 : state & ~0x4000);
        uint64_t deadline = time::uptime_ms() + 100;
        while (!(c.b(kMcu) & 2)) {
            if (time::uptime_ms() >= deadline) return false;
            cpu::pause();
        }
    }
    return true;
}

const net::Ops kOps = {send_frame, link};

}  // namespace

void probe_realtek(uint32_t pci_index) {
    const auto* dev = pci::get(pci_index);
    bool gigabit = dev->device_id == 0x8168;
    unsigned bar = gigabit ? 2 : 1;
    if (dev->bar_size[bar] < 256 || net::count() >= net::kMaxInterfaces) return;
    pci::enable(pci_index, true, false, false);
    auto* regs = static_cast<volatile uint8_t*>(pci::map_bar(pci_index, bar));
    if (!regs) return;
    // Many incompatible revisions share 10ec:8168. Only touch the H silicon.
    if (gigabit && ((reinterpret_cast<volatile uint32_t*>(regs)[kTxConfig / 4] >> 20) & 0x7cf) != 0x541) {
        term::write("[neko] rtl8168: unsupported MAC revision (expected RTL8168H)\n");
        return;
    }
    auto* card = static_cast<Card*>(heap::alloc_zeroed(sizeof(Card)));
    if (!card) return;
    Card& c = *card;
    c.regs = regs;
    c.gigabit = gigabit;
    auto fail = [&](const char* why) {
        term::write("[neko] realtek: ");
        term::write(why);
        term::write("\n");
        if (c.input) pmm::free_contiguous(c.input, kPages);
        if (c.output) pmm::free_contiguous(c.output, kPages);
        if (c.rx) pmm::free_page(c.rx);
        heap::free(card);
    };
    c.w(kMask) = 0;
    if (gigabit && !wake_8168h(c)) return fail("MAC FIFO not ready");
    c.b(kCommand) = 0x10;
    uint64_t deadline = time::uptime_ms() + 200;
    while (c.b(kCommand) & 0x10) {
        if (time::uptime_ms() >= deadline) return fail("reset timeout");
        cpu::pause();
    }
    c.w(kMask) = 0;
    c.w(kStatus) = 0xffff;
    uint8_t mac[6], any = 0;
    for (unsigned i = 0; i < 6; ++i) any |= (mac[i] = c.b(i));
    if (!any || (mac[0] & 1)) return fail("no valid station address");
    if (gigabit) {
        // RTL8168H static/dynamic RX and TX FIFO sizes and flow-control watermarks.
        if (!eri_write(c, 0xc8, 15, 0x00080002) || !eri_write(c, 0xe8, 15, 0x00100006) ||
            !eri_write(c, 0xcc, 1, 0x38) || !eri_write(c, 0xd0, 1, 0x48))
            return fail("FIFO configuration timeout");
        c.d(0xf0) &= ~(1u << 19);
        // Advertise 10/100 and gigabit full duplex, restart auto-negotiation.
        if (!phy_write(c, 4, 0x01e1) || !phy_write(c, 9, 0x0200) || !phy_write(c, 0, 0x1200))
            return fail("PHY timeout");
    } else {
        c.w(kCPlus) = 0x1b;
        if ((c.w(kCPlus) & 3) != 3) return fail("RTL8139 without C+ mode");
    }
    static_assert(2 * kSlots * sizeof(Descriptor) <= 4096);
    c.rx = static_cast<Descriptor*>(pmm::alloc_page());
    c.input = static_cast<uint8_t*>(pmm::alloc_contiguous(kPages));
    c.output = static_cast<uint8_t*>(pmm::alloc_contiguous(kPages));
    if (!c.rx || !c.input || !c.output) return fail("out of DMA memory");
    c.tx = c.rx + kSlots;
    for (unsigned i = 0; i < kSlots; ++i) {
        c.rx[i].address = pmm::virt_to_phys(c.input + i * kBuffer);
        c.tx[i].address = pmm::virt_to_phys(c.output + i * kBuffer);
        submit(c.rx[i], i, kBuffer);
    }
    char name[] = "eth0";
    name[3] += net::count();
    int32_t index = net::add(name, mac, &kOps, card);
    if (index < 0) return fail("cannot register interface");
    c.index = uint32_t(index);
    c.b(kConfig) = 0xc0;
    if (gigabit) {
        c.w(kCPlus) = 0;
        c.b(0xec) = 0x27;  // early transmit threshold
        c.w(0xda) = kBuffer;
        c.w(0xe2) = 0;
    }
    c.ring(kTxBase, c.tx);
    c.ring(kRxBase, c.rx);
    c.b(kConfig) = 0;
    pci::enable(pci_index, true, false, true);
    c.b(kCommand) = 0x0c;
    c.d(kRxConfig) = (gigabit ? 0xcf00u : 0xe700u) | 0x0a;  // station and broadcast
    c.d(kTxConfig) = 0x03000700u | (gigabit ? 0x80 : 0);
    term::write(gigabit ? "[neko] RTL8168H/8111H: " : "[neko] RTL8139C+: ");
    term::write(name);
    term::write(", polling\n");
    if (!sched::spawn("realtek rx", poll_rx, reinterpret_cast<uint64_t>(card), sched::Priority::High))
        term::write("[neko] realtek: cannot start receive thread\n");
}

}  // namespace neko::drivers
