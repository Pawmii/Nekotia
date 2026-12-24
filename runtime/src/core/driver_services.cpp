#include <neko/driver_services.hpp>

namespace neko::driver_services {
Report report() {
    // Current native runtime has no I2C/SMBus adapter registration service,
    // no per-device runtime power-management controller and no suspend/
    // resume notifier framework. The platform power namespace exposes
    // only terminal reboot/shutdown/test_exit, not a resumable lifecycle.
    // These are service capabilities of this build, not CPU/PCI/ACPI facts.
    // If one of these services is implemented, update this report together
    // with the actual registration/ownership backend, not a capability bit
    // that pretends an existing physical device or power transition.
    return {Availability::Unavailable, Availability::Unavailable, Availability::Unavailable};
}
}
