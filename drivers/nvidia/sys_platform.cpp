// Live PCI observation and immutable boot firmware facts; no device/ACPI control.
#include <neko/runtime.hpp>
#include <neko/pci.hpp>
#include <neko/system_facts.hpp>
#include "sys_platform.h"

using namespace neko;
using system_facts::Fact;
namespace {
static_assert(uint32_t(Fact::Unknown)==NEKO_NV_FACT_UNKNOWN &&
              uint32_t(Fact::No)==NEKO_NV_FACT_NO && uint32_t(Fact::Yes)==NEKO_NV_FACT_YES);
Fact switch_fact() {
    bool complete=pci::inventory_complete() && system_facts::acpi_inventory_complete();
    for (uint32_t i=0;i<pci::count();++i) {
        const pci::Device* d=pci::get(i);
        uint32_t cls=0;
        // Checked config_read confirms the retained identity is still present.
        if (!d || pci::config_read(i,0x08,4,cls)!=pci::ConfigResult::Ok) {
            complete=false; continue;
        }
        uint32_t expected=(uint32_t(d->class_code)<<16)|(uint32_t(d->subclass)<<8)|d->prog_if;
        if ((cls>>8)!=expected) { complete=false; continue; }
        // Pinned Linux os_is_nvswitch_present: NVIDIA, exact PCI_CLASS_BRIDGE_OTHER << 8.
        if (d->vendor_id==0x10de && (cls>>8)==0x068000u) return Fact::Yes;
    }
    return complete ? Fact::No : Fact::Unknown;
}
}

extern "C" uint32_t neko_nv_nvswitch_fact() { return uint32_t(switch_fact()); }
extern "C" uint32_t neko_nv_s0ix_fact() { return uint32_t(system_facts::low_power_s0()); }
extern "C" uint32_t neko_nv_notebook_fact() { return uint32_t(system_facts::notebook_chassis()); }
extern "C" uint32_t neko_nv_sys_platform_report() {
    return neko_nv_nvswitch_fact() | (neko_nv_s0ix_fact()<<2) | (neko_nv_notebook_fact()<<4);
}
extern "C" int neko_nv_sys_platform_known() {
    uint32_t r=neko_nv_sys_platform_report();
    return (r&3u) && ((r>>2)&3u) && ((r>>4)&3u);
}
extern "C" int neko_nv_sys_platform_parser_check() { return system_facts::parser_selftest(); }
