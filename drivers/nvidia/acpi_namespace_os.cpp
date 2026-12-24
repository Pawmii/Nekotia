// Report the native table-only/no-namespace service capability. No AML,
// ACPI method execution, register access or physical battery inference.
#include <neko/runtime.hpp>
#include <neko/acpi_namespace.hpp>
#include "acpi_namespace_os.h"

using namespace neko;
static_assert(uint32_t(acpi_namespace::Service::Unavailable) == NEKO_NV_ACPI_NAMESPACE_UNAVAILABLE);
static_assert(uint32_t(acpi_namespace::RechargeableSlot::Unknown) == NEKO_NV_ACPI_RECHARGEABLE_UNKNOWN);

extern "C" uint32_t neko_nv_acpi_namespace_report() {
    const auto native = acpi_namespace::report();
    return uint32_t(native.service) | (uint32_t(native.slot) << 2);
}
extern "C" void neko_nv_acpi_namespace_contract_failure() {
    // The Boolean vendor fallback cannot encode Unknown. The full-init
    // precondition must reject a changed/missing service profile rather
    // than allowing false to be interpreted as physical battery absence.
    panic("nvidia: ACPI battery availability callback outside native no-namespace contract");
}
