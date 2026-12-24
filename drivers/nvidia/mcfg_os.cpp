// Trusted kernel snapshot transport. No remapper/ECAM mapping, raw pointer
// to firmware memory, hardware change or table bytes returned to userspace.
#include <neko/runtime.hpp>
#include <neko/acpi_mcfg.hpp>
#include "mcfg_os.h"

using namespace neko;
using State = acpi_mcfg::State;
static_assert(acpi_mcfg::kBytes == NEKO_NV_MCFG_BYTES);
static_assert(uint32_t(State::Unknown) == NEKO_NV_MCFG_UNKNOWN);
static_assert(uint32_t(State::Absent) == NEKO_NV_MCFG_ABSENT);
static_assert(uint32_t(State::Invalid) == NEKO_NV_MCFG_INVALID);
static_assert(uint32_t(State::UnsupportedLayout) == NEKO_NV_MCFG_UNSUPPORTED_LAYOUT);
static_assert(uint32_t(State::Ready) == NEKO_NV_MCFG_READY);

extern "C" uint32_t neko_nv_mcfg_native_state() {
    return uint32_t(acpi_mcfg::state());
}
extern "C" int neko_nv_mcfg_native_copy(uint8_t* output, uint32_t bytes) {
    // Called only on a fixed local kernel buffer in the C trusted adapter,
    // never an ioctl-supplied pointer or a returned firmware address.
    if (!output || bytes != NEKO_NV_MCFG_BYTES) return 0;
    acpi_mcfg::Table local{};
    if (!acpi_mcfg::copy(local)) return 0;
    mem::copy(output, local.bytes, sizeof(local.bytes));
    return 1;
}
extern "C" int neko_nv_mcfg_native_check() {
    return acpi_mcfg::selftest();
}
