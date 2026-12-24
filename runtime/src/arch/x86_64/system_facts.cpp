// SMBIOS read-only snapshot. No SMBIOS strings or firmware pointers escape.
#include "arch.hpp"
#include <neko/system_facts.hpp>

namespace neko::system_facts {
namespace {
constexpr uint32_t kMaxTable = 1u << 20;
constexpr uint32_t kMaxStructures = 4096;
constexpr uint64_t kPhysLimit = 1ull << 52;
constexpr uint64_t kPage = 4096;
Fact chassis = Fact::Unknown;
struct BootMemory { uint64_t hhdm; const vmm::MemoryRange* ranges; size_t count; };

uint16_t u16(const uint8_t* p) { uint16_t v; mem::copy(&v,p,2); return v; }
uint32_t u32(const uint8_t* p) { uint32_t v; mem::copy(&v,p,4); return v; }
uint64_t u64(const uint8_t* p) { uint64_t v; mem::copy(&v,p,8); return v; }
bool checksum(const uint8_t* data,uint32_t n) {
    uint8_t sum=0;
    for (uint32_t i=0;i<n;++i) sum=uint8_t(sum+data[i]);
    return sum==0;
}

// Require an already mapped contiguous firmware/RAM span, or a small legacy
// BIOS ROM area. Never follow a table pointer into arbitrary unmapped MMIO.
const uint8_t* firmware_span(uint64_t phys,uint32_t n,const BootMemory& boot) {
    uint64_t hhdm=boot.hhdm;
    if (!phys || !n || n>kMaxTable || phys>=kPhysLimit || n>kPhysLimit-phys ||
        !hhdm || hhdm>=vmm::kHeapBase || phys>=vmm::kHeapBase-hhdm ||
        n>vmm::kHeapBase-hhdm-phys) return nullptr;
    uint64_t first=phys&~(kPage-1), last=(phys+n+kPage-1)&~(kPage-1);
    bool legacy_rom=first>=0xe0000 && last<=0x100000;
    bool within_ram=false;
    for (size_t i=0;i<boot.count;++i) {
        const auto& r=boot.ranges[i];
        if (!r.framebuffer && phys>=r.base && phys-r.base<=r.length && n<=r.length-(phys-r.base)) {
            within_ram=true; break;
        }
    }
    if (!within_ram && !legacy_rom) return nullptr;
    bool mapped=true;
    for (uint64_t p=first;p<last;p+=kPage)
        if (vmm::translate(hhdm+p)!=p) { mapped=false; break; }
    if (!mapped) {
        if (!legacy_rom) return nullptr;
        if (reinterpret_cast<uint64_t>(vmm::map_mmio(phys,n))!=hhdm+phys) return nullptr;
        for (uint64_t p=first;p<last;p+=kPage)
            if (vmm::translate(hhdm+p)!=p) return nullptr;
    }
    return reinterpret_cast<const uint8_t*>(hhdm+phys);
}

struct Chassis { bool valid; uint8_t type; };
Chassis scan(const uint8_t* table,uint32_t n,uint16_t declared_count) {
    if (!table || n<6 || n>kMaxTable) return {};
    uint32_t i=0,count=0; uint8_t type=0; bool seen=false;
    while (i<n) {
        if (++count>kMaxStructures || n-i<4) return {};
        const uint8_t* p=table+i;
        uint32_t len=p[1];
        if (len<4 || len>n-i || n-i-len<2) return {};
        if (p[0]==3) {
            if (len<6 || seen) return {}; // ambiguous multiple chassis records
            type=p[5]&0x7fu; // high bit is physical chassis lock
            seen=true;
        }
        uint32_t end=i+len;
        // String set ends with two adjacent NULs (even if it is empty).
        while (end+1<n && (table[end] || table[end+1])) ++end;
        if (end+1>=n) return {};
        if (p[0]==127) {
            if (end!=i+len || len!=4 || !seen || (declared_count && declared_count!=count)) return {};
            return {true,type};
        }
        i=end+2;
    }
    return {}; // missing end-of-table marker, even if type 3 was seen
}

Chassis from_entry(uint64_t phys,const BootMemory& boot,bool modern) {
    const uint32_t fixed=modern ? 24 : 31;
    const auto* p=firmware_span(phys,fixed,boot);
    if (!p || mem::compare(p,modern ? "_SM3_" : "_SM_",modern ? 5 : 4)) return {};
    uint32_t len=p[modern ? 6 : 5];
    if (len<fixed || len>64) return {};
    p=firmware_span(phys,len,boot);
    if (!p || !checksum(p,len)) return {};
    if (!modern && (mem::compare(p+16,"_DMI_",5) || !checksum(p+16,15))) return {};
    uint32_t bytes=modern ? u32(p+12) : u16(p+22);
    uint64_t address=modern ? u64(p+16) : u32(p+24);
    uint16_t count=modern ? 0 : u16(p+28);
    if (!modern && !count) return {};
    return scan(firmware_span(address,bytes,boot),bytes,count);
}

Fact fact(Chassis c) {
    // "Other" (1), "Unknown" (2), reserved/unrecognized codes aren't evidence
    // that the machine is not a notebook.
    if (!c.valid || c.type<3 || c.type>0x24) return Fact::Unknown;
    return c.type==9 || c.type==10 ? Fact::Yes : Fact::No;
}
}

Fact parse_fadt(const uint8_t* p,uint32_t n) {
    if (!p || n<116 || n>kMaxTable || mem::compare(p,"FACP",4) ||
        u32(p+4)!=n || !checksum(p,n)) return Fact::Unknown;
    bool low_power=bool(u32(p+112)&(1u<<21));
    // Flag introduced with ACPI 5. Older verified tables don't advertise it;
    // a set reserved bit on those tables is not trustworthy.
    if (low_power && p[8]<5) return Fact::Unknown;
    return low_power ? Fact::Yes : Fact::No;
}

void capture_chassis(uint64_t e32,uint64_t e64,uint64_t hhdm,
                     const vmm::MemoryRange* ranges,size_t count) {
    chassis=Fact::Unknown;
    const BootMemory boot{hhdm,ranges,count};
    Chassis a=e32 ? from_entry(e32,boot,false) : Chassis{};
    Chassis b=e64 ? from_entry(e64,boot,true) : Chassis{};
    if (e32 && e64) {
        if (a.valid && b.valid && a.type==b.type) chassis=fact(a);
    } else if (e32) chassis=fact(a);
    else if (e64) chassis=fact(b);
}
Fact notebook_chassis() { return chassis; }

bool parser_selftest() {
    uint8_t table[116]{};
    mem::copy(table,"FACP",4); uint32_t n=sizeof(table); mem::copy(table+4,&n,4);
    table[8]=6;
    auto fix=[&]() { table[9]=0; uint8_t sum=0; for (uint8_t b:table) sum=uint8_t(sum+b);
                     table[9]=uint8_t(0-sum); };
    fix(); if (parse_fadt(table,n)!=Fact::No) return false;
    table[114]=0x20;fix();
    if (parse_fadt(table,n)!=Fact::Yes || parse_fadt(table,n-1)!=Fact::Unknown) return false;
    table[8]=4;fix(); if (parse_fadt(table,n)!=Fact::Unknown) return false;
    table[8]=6;fix(); table[10]^=1;
    if (parse_fadt(table,n)!=Fact::Unknown) return false;

    uint8_t structures[]={3,6,1,0,0,0x89,0,0, 127,4,2,0,0,0};
    if (fact(scan(structures,sizeof(structures),2))!=Fact::Yes) return false;
    structures[5]=10; if (fact(scan(structures,sizeof(structures),0))!=Fact::Yes) return false;
    structures[5]=3; if (fact(scan(structures,sizeof(structures),2))!=Fact::No) return false;
    structures[5]=2; if (fact(scan(structures,sizeof(structures),2))!=Fact::Unknown) return false;
    structures[5]=9;
    if (scan(structures,sizeof(structures)-1,2).valid || scan(structures,sizeof(structures),1).valid) return false;
    structures[1]=3; return !scan(structures,sizeof(structures),2).valid;
}
}
