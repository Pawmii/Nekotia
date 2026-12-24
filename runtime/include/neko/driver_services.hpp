// Native OS service capability report, not a statement about the physical
// presence of I2C devices, power resources, or a hardware suspend state.
#pragma once
#include <neko/types.hpp>

namespace neko::driver_services {
enum class Availability : uint8_t { Unknown, Unavailable, Available };
struct Report {
    Availability i2c_adapter_registration;
    Availability runtime_device_pm;
    Availability suspend_notifiers;
};
// Independent native service/build facts. A new actual backend must change
// this report and replace the corresponding absent-service vendor adapter.
Report report();
}
