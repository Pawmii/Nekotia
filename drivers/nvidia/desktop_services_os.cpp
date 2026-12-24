// Actual native service capability bridge. Never infer a device or
// hardware power state from a missing OS registration service.
#include <neko/runtime.hpp>
#include <neko/driver_services.hpp>
#include "desktop_services_os.h"

using namespace neko;
using driver_services::Availability;
static_assert(uint32_t(Availability::Unknown) == 0);
static_assert(uint32_t(Availability::Unavailable) == NEKO_NV_SERVICE_UNAVAILABLE);
static_assert(uint32_t(Availability::Available) == 2);

extern "C" uint32_t neko_nv_desktop_services_report() {
    const auto facts = driver_services::report();
    return (uint32_t(facts.i2c_adapter_registration) << NEKO_NV_SERVICE_I2C_SHIFT) |
           (uint32_t(facts.runtime_device_pm) << NEKO_NV_SERVICE_PM_SHIFT) |
           (uint32_t(facts.suspend_notifiers) << NEKO_NV_SERVICE_NOTIFIER_SHIFT);
}

extern "C" void neko_nv_desktop_service_contract_failure() {
    panic("nvidia: optional native service profile mismatch");
}
