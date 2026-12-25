#!/usr/bin/env python3
"""Additional strict log check after the actual dual-firmware make test.

The underlying test must succeed with real debug-exit status 1 in both
modes before this checker runs. This checks genuine failed/retried loader
callback receipts, not a fake injected return or a full RM owner.
"""
import re
import sys
from pathlib import Path

CONTEXT = ("[drivers] isolated TCG flat PCI fixture and no enumerated NVIDIA function "
           "verified; no firmware-wide PCI absence claim")
INCOMPLETE = "[drivers] firmware-wide PCI inventory remains incomplete; using the closed emulated profile only"
PREPUB = ("[nvidia] actual control File prepublication empty nvfp ownership, "
          "independent locks and last-close verified; no RM admission or event channel")
TLS_PARENT = ("[nvidia] actual probe-only empty NvLog, thread DB and TLS retirement "
              "verified (TLS refs 2 -> 1 -> 0); no OBJSYS")
PROBE_RESTART = ("[nvidia] actual independent NVPort, control event, native sink and vendor "
                 "NvLog/DBG owners drained and restarted; no OBJSYS")
RECEIPT = "[drivers] authenticated NVIDIA load invocation owner verified and retired; no full RM admission"
ACTIVE = "[nvidia] actual active load epoch denied named control open; zero native File owners verified"
COMMITTED = ("[drivers] actual retired-precommit NVIDIA control open denied, committed same Device and File "
             "verified; no RM admission")
NEGATIVE = "[drivers] actual NVIDIA control namespace conflict returned -10; load receipt retired and image unmapped"
NEGATIVE_IMAGE = "[drivers] negative module image strict retirement and fresh native lease verified"
WARM_IMAGE = "[drivers] native module image strict retirement and fresh lease verified"
MSI_SELFTEST = "[irq] MSI self-IPI, owner checks and late IRQ quarantine passed"
DRIVER_SELFTEST = "signed drivers: tampering, wrong index, guard pages, unload, reload and ioctl"
RETRY = ("[drivers] actual NVIDIA control namespace collision, failed load image unmapped "
         "and fresh authenticated re-entry verified; no full RM admission")
LOADED = "[drivers] /lib/drivers/nvidia.drv verified and loaded"
UART = "[serial] native UART TX probe"
DRAIN = "[serial] local TX drain verified (not receiver)"
EMFILE = "nvtest: actual named control File EMFILE rollback, fresh open and historical fixture verified; no RM client"
OPENER = "nvtest: exact control opener subject/image across dup, fork, failed and successful exec verified; no authority"
RAM = ("nvtest: actual bounded per-open ordinary RAM views, rights, independent backing "
       "and inherited retirement verified; no GPU mapping")
CLOCK_JOIN = "[nvidia] actual clock handoff CPU worker joined before diagnostic owner release"
CONTENTION_JOIN = "[nvidia] actual contention CPU workers joined before diagnostic owner release"
TYPED_BACKING = "[nvidia] native typed compound/scatter CPU backing owner and exact map-frame metadata verified; no DMA grant"
ACPI_CONFIG = "nvtest: ACPI namespace service unavailable, battery unknown; private upstream static config "
BAR = "nvtest: QEMU pci-testdev BAR mapping and teardown passed"
NVTEST_DONE = "nvtest: version negotiation, PCI, firmware staging, NVPort, host-page mappings and RM TLS passed"


def need(condition, message):
    if not condition:
        raise ValueError(message)


def check(log: bytes, firmware: int):
    lines = [line.removesuffix(b"\r").decode("utf-8", "replace") for line in log.split(b"\n")]

    def positions(marker, count):
        found = [i for i, line in enumerate(lines) if line == marker]
        need(len(found) == count, f"expected {count} exact receipt(s): {marker}")
        return found

    first, second = positions(PREPUB, 2)
    parent_first, parent_negative, parent_retry = positions(TLS_PARENT, 3)
    restart_first, restart_retry = positions(PROBE_RESTART, 2)
    need([line for line in lines if line.startswith("[nvidia] actual probe-only empty NvLog, thread DB and TLS retirement")]
         == [TLS_PARENT] * 3, "duplicate or malformed private parent retirement receipt")
    need([line for line in lines if line.startswith("[nvidia] actual independent NVPort, control event, native sink")]
         == [PROBE_RESTART] * 2, "duplicate or malformed private parent restart receipt")
    receipt1, receipt2 = positions(RECEIPT, 2)
    active, = positions(ACTIVE, 1)
    committed, = positions(COMMITTED, 1)
    negative_image, = positions(NEGATIVE_IMAGE, 1)
    warm_image, = positions(WARM_IMAGE, 1)
    for prefix, receipt in (("[drivers] negative module image strict retirement", NEGATIVE_IMAGE),
                            ("[drivers] native module image strict retirement", WARM_IMAGE)):
        need([line for line in lines if line.startswith(prefix)] == [receipt],
             f"unexpected duplicate or malformed native image receipt: {prefix}")
    uart, = positions(UART, 1)
    context, = positions(CONTEXT, 1)
    incomplete = [i for i, line in enumerate(lines) if line == INCOMPLETE]
    need(not incomplete or incomplete == [context + 1],
         "unexpected additional or reordered inventory limitation receipt")
    drain, = positions(DRAIN, 1)
    fail, = positions(NEGATIVE, 1)
    retry, = positions(RETRY, 1)
    loaded, = positions(LOADED, 1)
    emfile, = positions(EMFILE, 1)
    opener, = positions(OPENER, 1)
    ram, = positions(RAM, 1)
    acpi = [i for i, line in enumerate(lines) if line.startswith(ACPI_CONFIG)]
    need(len(acpi) == 1 and lines[acpi[0]] in
         (ACPI_CONFIG + "checked", ACPI_CONFIG + "blocked by platform readiness"),
         "expected one actual platform/ACPI diagnostic receipt")
    clock_join, = positions(CLOCK_JOIN, 1)
    bar, = positions(BAR, 1)
    contention = positions(CONTENTION_JOIN, 16)
    backing = positions(TYPED_BACKING, 16)
    for prefix, receipt, count in (
        ("[nvidia] actual clock handoff CPU worker joined", CLOCK_JOIN, 1),
        ("[nvidia] actual contention CPU workers joined", CONTENTION_JOIN, 16),
        ("[nvidia] native typed compound/scatter CPU backing owner and exact map-frame metadata", TYPED_BACKING, 16),
        ("nvtest: QEMU pci-testdev BAR mapping and teardown", BAR, 1),
        ("nvtest: version negotiation, PCI, firmware staging, NVPort, host-page mappings and RM TLS", NVTEST_DONE, 1),
    ):
        need([line for line in lines if line.startswith(prefix)] == [receipt] * count,
             f"unexpected duplicate or malformed diagnostic receipt: {prefix}")
    # nvtest invokes d035 once and then sixteen d022/d023/d025 blocks.
    # Each contention join must precede its own typed backing receipt;
    # neither subcheck alone substitutes for the final full guest success.
    worker_pairs = [index for pair in zip(contention, backing) for index in pair]
    nvtest_done, = positions(NVTEST_DONE, 1)
    boot, = positions(f"nvtest: firmware boot type {firmware}", 1)
    heading, = positions("selftest:", 1)
    msi_selftest, = positions(MSI_SELFTEST, 1)
    driver_checks = [(i, re.sub(r"\x1b\[[0-9;]*[A-Za-z]", "", line))
                     for i, line in enumerate(lines) if DRIVER_SELFTEST in line]
    need(len(driver_checks) == 1 and driver_checks[0][1] == "  ok    " + DRIVER_SELFTEST,
         "complete actual ordinary signed-driver selftest required")
    driver_selftest = driver_checks[0][0]
    summaries = []
    for i, line in enumerate(lines):
        if line.startswith("selftest:") and line != "selftest:":
            # Match the ordinary integration summary without its known ANSI
            # color escape; never normalize actual receipt marker text.
            summaries.append((i, re.sub(r"\x1b\[[0-9;]*[A-Za-z]", "", line)))
    need(len(summaries) == 1 and summaries[0][1] == "selftest: ok — 243 passed, 0 failed",
         "complete actual 243/0 ordinary integration selftest required")
    summary = summaries[0][0]
    # Both authenticated callbacks execute one real private stop/restart.
    # Only the first then has a real unpublished negative cleanup before
    # returning to its loader, accounting for the third retirement receipt.
    sequence = [uart, drain, context, parent_first, restart_first, first,
                parent_negative, receipt1, fail, parent_retry, restart_retry,
                second, active, receipt2, committed,
                negative_image, retry, loaded, heading, msi_selftest, warm_image, driver_selftest,
                emfile, boot, opener, ram, acpi[0], clock_join, bar,
                *worker_pairs, nvtest_done, summary]
    need(all(a < b for a, b in zip(sequence, sequence[1:])),
         "actual rollback/re-entry/publication/guest marker order differs")
    need(not any(line.startswith("[panic-early]") or "NEKOTIA HAS STOPPED" in line
                 or line.startswith(("nvtest line ", "[drivers] NVIDIA negative-load fixture REFUSED/FAILED:",
                                     "[drivers] NVIDIA committed control publication check FAILED"))
                 for line in lines),
         "unexpected panic or guest assertion failure")
    # A signed ordinary final publication is required once. The dedicated
    # first negative must be conveyed by the real checked collision receipt,
    # not a signature failure, ordinary failed-module publication or skip.
    need([line for line in lines if line.startswith("[drivers] /lib/drivers/nvidia.drv ")] == [LOADED],
         "unexpected NVIDIA loader report or duplicate publication")


def main(argv):
    if len(argv) != 3:
        print("usage: check-nvidia-load-rollback.py BIOS_LOG UEFI_LOG", file=sys.stderr)
        return 2
    for firmware, path in zip((0, 2), map(Path, argv[1:])):
        try:
            need(path.stat().st_size <= 32*1024*1024, "serial log exceeds bounded parser size")
            check(path.read_bytes(), firmware)
        except (OSError, ValueError) as error:
            print(f"Signed NVIDIA loader rollback evidence NOT established ({path.name}): {error}",
                  file=sys.stderr)
            return 1
    print("NVIDIA load rollback: genuine collision and fresh authenticated re-entry receipts verified in both 243/0 integration logs; no full RM admission.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
