// The firmware that actually handed control to the kernel (Limine response).
#pragma once
#include <neko/types.hpp>

namespace neko::sysinfo {
enum class FirmwareBoot : uint32_t { Bios = 0, Efi32 = 1, Efi64 = 2, Other = 3, Unknown = 0xffffffffu };
FirmwareBoot firmware_boot();
bool integration_test_requested();  // exact kernel BootArguments "test" token
}
