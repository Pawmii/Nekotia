#!/usr/bin/env python3
"""Inventory a non-shippable native RM startup closure against real module ABI.

Counts are symbol-level link prerequisites, not proof of calling semantics,
initialization order, hardware support, firmware authentication or isolation.
Never feed this diagnostic artifact into the signed driver build.
"""
import argparse
from collections import Counter, defaultdict
import hashlib
import json
from pathlib import Path
import re
import subprocess

ROOTS = ("rm_init_rm", "rm_shutdown_rm")
DRIVER_ROOTS = ("driver_load", "driver_unload", "driver_ioctl")
NVLINK_HOST = {
    "nvlink_acquireLock", "nvlink_assert", "nvlink_free", "nvlink_malloc",
    "nvlink_memcpy", "nvlink_memset", "nvlink_releaseLock", "nvlink_sleep",
    "nvlink_allocLock", "nvlink_freeLock", "nvlink_isLockOwner", "nvlink_print",
}
RUNTIME = {"memcpy", "memmove", "memset", "memcmp", "strlen", "strcmp",
           "strncpy", "strnlen", "_GLOBAL_OFFSET_TABLE_"}
WEAK_OR_COMMON = set("WwVvCc")


def classify(name):
    if name.startswith(("__x86_indirect_thunk_", "__x86_return_thunk",
                        "__stack_chk_", "__udiv", "__div", "__umod", "__mod",
                        "__mul", "__fix", "__float", "__atomic_", "__sync_")):
        return "compiler-runtime"
    if name in RUNTIME or name.startswith("_ZN4neko"):
        return "kernel-runtime"
    if (name.startswith(("os_", "nv_", "neko_nv_")) or name in NVLINK_HOST
            or name in {"nvidia_caps_root", "nv_parms", "cur_debuglevel"}):
        return "os-adapter-abi"
    if name.startswith(("libspdm_", "mbedtls_", "libos", "spdm_")):
        return "external-vendor-library"
    if name.startswith(("__nvoc_", "Rm", "rmapi", "rmLocks", "gpumgr")):
        return "vendor-internal"
    return "unclassified"


def nm(path, undefined=False):
    args = ["llvm-nm", "-P", "-g", "--undefined-only" if undefined else "--defined-only", str(path)]
    lines = subprocess.run(args, check=True, text=True, stdout=subprocess.PIPE).stdout.splitlines()
    result = {}
    for line in lines:
        fields = line.split()
        if len(fields) < 2:
            raise ValueError(f"unrecognized llvm-nm line for {path}: {line!r}")
        name, kind = fields[:2]
        if len(kind) != 1:
            raise ValueError(f"unrecognized symbol type for {path}: {line!r}")
        result[name] = kind
    return result


def describe(vendor_defined, imports, providers, prelink_defined, final_defined, kernel_exports, raw_providers=None):
    by_name = defaultdict(list)
    for provider, symbols in providers.items():
        for name, kind in symbols.items():
            # Only real definitions retained in *both* native links count.
            if name in prelink_defined and name in final_defined:
                by_name[name].append({"object": provider, "type": kind})
    module_matches = {n: by_name[n] for n in sorted(imports) if n in by_name}
    kernel_matches = sorted(set(imports) & kernel_exports - set(module_matches))
    missing = sorted(set(imports) - set(module_matches) - set(kernel_matches))
    raw_by_name = defaultdict(list)
    for provider, symbols in {**providers, **(raw_providers or {})}.items():
        for name, kind in symbols.items():
            raw_by_name[name].append({"object": provider, "type": kind})
    unretained = {n: raw_by_name[n] for n in missing if n in raw_by_name}
    absent = [n for n in missing if n not in unretained]
    overlaps = []
    for name in sorted(set(vendor_defined) & set(by_name)):
        kind = vendor_defined[name]
        defs = by_name[name]
        strong = kind not in WEAK_OR_COMMON and any(x["type"] not in WEAK_OR_COMMON for x in defs)
        # Equal symbol names or sizes alone do not establish equivalent
        # providers. Never suppress a strong duplicate or replace an upstream
        # vendor definition. Let the real linker test collisions.
        overlaps.append({"symbol": name, "vendor_type": kind, "module": defs,
                         "link_risk": "strong-duplicate-candidate" if strong else "weak-or-common-overlap"})
    return {
        "vendor_import_count": len(imports),
        "vendor_defined_count": len(vendor_defined),
        "resolved_by_native_module": module_matches,
        "resolved_by_kernel_export_table": kernel_matches,
        "unimplemented_or_unretained": [
            {"symbol": n, "class": classify(n),
             "disposition": "present-before-gc-not-retained-export" if n in unretained else "no-native-provider-found"}
            for n in missing],
        "present_before_gc_not_retained_export": unretained,
        "no_native_provider_found": [{"symbol": n, "class": classify(n)} for n in absent],
        "missing_counts_by_class": dict(sorted(Counter(classify(n) for n in missing).items())),
        "unimplemented_counts_by_class": dict(sorted(Counter(classify(n) for n in absent).items())),
        "vendor_module_definition_overlaps": overlaps,
        "external_linux_thunks": sorted(n for n in imports if n.startswith(("__x86_indirect_thunk_", "__x86_return_thunk"))),
    }


def unique_exact_inputs(paths):
    # Coalesce duplicate inputs only when byte-for-byte the exact compiled
    # object. Identical symbol names aren't evidence of an identical object.
    known = {}
    unique, aliases = [], []
    for path in paths:
        digest = hashlib.sha256(path.read_bytes()).hexdigest()
        if digest in known and known[digest].read_bytes() == path.read_bytes():
            aliases.append({"same_object": known[digest].name, "duplicate_input": path.name,
                            "sha256": digest})
        else:
            known[digest] = path
            unique.append(path)
    return unique, aliases


def link_attempt(ld, out, objects, label):
    image = out / (label + ".audit.o")
    image.unlink(missing_ok=True)
    args = [ld, "-r", "--gc-sections"]
    if "lld" in Path(ld).name:
        args.append("--error-limit=0")
    for name in ROOTS + DRIVER_ROOTS:
        args += ["-u", name]
    args += ["-o", str(image)] + [str(p) for p in objects]
    result = subprocess.run(args, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    log = label + "-link.log"
    (out / log).write_text(result.stdout)
    summary = {"returncode": result.returncode, "diagnostics": log}
    if result.returncode:
        image.unlink(missing_ok=True)
        summary["status"] = "link-blocked"
    else:
        subprocess.run(["llvm-objcopy", "--strip-unneeded", str(image)], check=True)
        remaining = nm(image, undefined=True)
        summary.update(status="relocatable-only-not-a-driver",
                       artifact=image.name,
                       unresolved=[{"symbol": n, "class": classify(n)} for n in sorted(remaining)])
    return summary


# These are explicit alternative *translation-unit* providers, not a list
# of symbols to suppress. If the adapter actually includes the pinned
# upstream C source, compiling its standalone unit a second time is wrong.
# Verify that exact inclusion in the adapter source before selecting it.
SOURCE_REPLACEMENTS = {
    "osapi.o": ("bridge.c", "arch/nvalloc/unix/src/osapi.c", "bridge.o"),
    "kernel_gsp.o": ("gsp.c", "src/kernel/gpu/gsp/kernel_gsp.c", "gsp.o"),
    "nvlog_printf.o": ("log_boot.c", "src/kernel/diagnostics/nvlog_printf.c", "log_boot.o"),
}


def select_raw(vendor_units, raw, providers, source_dir):
    raw_names = {p.name for p in raw}
    selected, replacements = [], []
    for p in vendor_units:
        replacement = SOURCE_REPLACEMENTS.get(p.name)
        if replacement:
            source, include, object_name = replacement
            text = (source_dir / source).read_text()
            exact = re.search(r'^\s*#\s*include\s*"' + re.escape(include) + r'"\s*$', text, re.M)
            if exact and object_name in raw_names:
                replacements.append({"vendor_unit": p.name, "replacement_object": object_name,
                                     "adapter_source": source, "included_pinned_source": include})
                continue
        selected.append(p)
    # Do not feed the separately prelinked C closures into the raw link;
    # vendor units + raw adapter C objects supply their actual constituents.
    selected += list(raw) + [p for p in providers if p.name not in {"nvidia.rm.o", "nvidia.port.o"}]
    unique, aliases = unique_exact_inputs(selected)
    return unique, replacements, aliases


def test():
    report = describe({"dup": "T", "weak": "W"},
                      {"os_map": "U", "libspdm_crypto": "U", "memcpy": "U",
                       "__x86_indirect_thunk_rax": "U", "os_unused": "U"},
                      {"adapter.o": {"os_map": "T", "dup": "T", "weak": "T", "os_unused": "T"}},
                      {"os_map": "T", "dup": "T", "weak": "T"},
                      {"os_map": "T", "dup": "T", "weak": "T"},
                      {"memcpy"}, {"before-gc.o": {"os_unused": "T"}})
    assert set(report["resolved_by_native_module"]) == {"os_map"}
    assert report["resolved_by_kernel_export_table"] == ["memcpy"]
    assert report["missing_counts_by_class"] == {
        "compiler-runtime": 1, "external-vendor-library": 1, "os-adapter-abi": 1}
    assert report["unimplemented_counts_by_class"] == {
        "compiler-runtime": 1, "external-vendor-library": 1}
    assert set(report["present_before_gc_not_retained_export"]) == {"os_unused"}
    assert set(x["symbol"] for x in report["no_native_provider_found"]) == {
        "libspdm_crypto", "__x86_indirect_thunk_rax"}
    assert report["external_linux_thunks"] == ["__x86_indirect_thunk_rax"]
    assert [x["link_risk"] for x in report["vendor_module_definition_overlaps"]] == [
        "strong-duplicate-candidate", "weak-or-common-overlap"]
    assert classify("__nvoc_class_def_OBJSYS") == "vendor-internal"
    assert classify("nvlink_malloc") == "os-adapter-abi"
    assert classify("_ZN4neko4heap5allocEm") == "kernel-runtime"
    print("native audit classification/provider tests passed")


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--ld")
    ap.add_argument("--out", type=Path)
    ap.add_argument("--vendor", type=Path)
    ap.add_argument("--prelink", type=Path)
    ap.add_argument("--final", type=Path)
    ap.add_argument("--kernel-ld", type=Path)
    ap.add_argument("--raw-provider", type=Path, action="append", default=[])
    ap.add_argument("--vendor-manifest", type=Path)
    ap.add_argument("--source-dir", type=Path)
    ap.add_argument("providers", type=Path, nargs="*")
    a = ap.parse_args()
    if a.self_test:
        test()
        return
    if not all((a.ld, a.out, a.vendor, a.prelink, a.final, a.kernel_ld, a.providers)):
        ap.error("audit requires linker, output, vendor closure, real prelink/final links, kernel exports and object providers")
    a.out.mkdir(parents=True, exist_ok=True)
    providers, aliases = unique_exact_inputs(a.providers)
    vendor_defined = nm(a.vendor)
    imports = nm(a.vendor, undefined=True)
    if any(name not in vendor_defined for name in ROOTS):
        raise RuntimeError("actual RM initialization/shutdown roots absent from native closure")
    prelink = nm(a.prelink)
    final = nm(a.final)
    kernel = set(re.findall(r"^PROVIDE\(([^\s=]+)\s*=", a.kernel_ld.read_text(), re.M))
    if not kernel:
        raise RuntimeError("kernel export table empty or unrecognized")
    report = describe(vendor_defined, imports, {p.name: nm(p) for p in providers}, prelink, final, kernel,
                      {p.name: nm(p) for p in a.raw_provider})
    report.update(schema_version=1, roots=list(ROOTS),
                  vendor_artifact=a.vendor.name, module_provider_artifacts=[p.name for p in providers],
                  raw_pre_gc_provider_artifacts=[p.name for p in a.raw_provider],
                  coalesced_byte_identical_inputs=aliases,
                  limitations=["symbol presence is not a functional ABI or hardware guarantee",
                               "no native provider found means absent from inspected native source-object and release exports, not proof the semantic port is impossible",
                               "pre-GC provider presence does not certify that activating it is safe or compatible",
                               "vendor-only namespace collisions require real provider selection, not symbol subtraction",
                               "no artifact produced by this audit is shipped or signed"])
    report["combined_link"] = link_attempt(a.ld, a.out, [a.vendor, *providers], "combined")
    if a.vendor_manifest and a.source_dir:
        vendor_units = [Path(line) for line in a.vendor_manifest.read_text().splitlines() if line]
        if not vendor_units or any(not p.is_file() for p in vendor_units):
            raise RuntimeError("native upstream object manifest missing or incomplete")
        raw_inputs, replacements, raw_aliases = select_raw(vendor_units, a.raw_provider, providers, a.source_dir)
        report["raw_combined_link"] = link_attempt(a.ld, a.out, raw_inputs, "raw-combined")
        report["raw_combined_link"]["vendor_unit_count"] = len(vendor_units)
        report["raw_combined_link"]["input_object_count"] = len(raw_inputs)
        report["raw_combined_link"]["explicit_source_unit_replacements"] = replacements
        report["raw_combined_link"]["coalesced_byte_identical_inputs"] = raw_aliases
    (a.out / "native.json").write_text(json.dumps(report, indent=2, sort_keys=True) + "\n")
    (a.out / "startup-native.imports").write_text("".join(n+"\n" for n in sorted(imports)))
    (a.out / "startup-native.remaining").write_text("".join(x["symbol"]+"\n" for x in report["unimplemented_or_unretained"]))
    print("native full-closure audit:",
          report["vendor_import_count"], "vendor imports,",
          len(report["resolved_by_native_module"]), "retained module providers,",
          len(report["resolved_by_kernel_export_table"]), "kernel providers,",
          len(report["no_native_provider_found"]), "no native provider names,",
          len(report["present_before_gc_not_retained_export"]), "present but unretained exports,",
          len(report["vendor_module_definition_overlaps"]), "definition overlaps;",
          report["combined_link"]["status"])
    if "raw_combined_link" in report:
        print("raw link:", report["raw_combined_link"]["status"],
              len(report["raw_combined_link"]["explicit_source_unit_replacements"]),
              "explicit source-unit replacements")
    print("report:", a.out / "native.json")
    if report["external_linux_thunks"]:
        raise SystemExit("native codegen unexpectedly requires external Linux thunks")


if __name__ == "__main__":
    main()
