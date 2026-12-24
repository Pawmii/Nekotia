#pragma once
#include <stdint.h>
// Integration-only, read-only diagnostic. 0 unavailable, 1 real flat host
// route, 2 real bridged PCIe route, -1 invariant or strict-profile failure.
extern "C" int neko_nv_pci_route_check(uint64_t profile);
