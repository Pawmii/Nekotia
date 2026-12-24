"""Link a fixed-slot x86-64 module. Only signed, fully resolved images go into the initrd."""
import hashlib
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile

BASE = 0xffffffffa0000000
SLOT = 0x200000
CATALOG = re.findall(r'^DRIVER\((\w+)\)', Path('drivers/catalog.def').read_text(), re.M)


def run(*cmd):
    return subprocess.run(cmd, check=True, stdout=subprocess.PIPE).stdout


def symbols(path):
    result = {}
    for line in run('llvm-nm', '-g', '--defined-only', path).decode().splitlines():
        addr, kind, name = line.split(maxsplit=2)
        if kind in 'TDBRWSVA':
            result[name] = int(addr, 16)
    return result


def definitions(path, entries):
    path.write_text(''.join(f'PROVIDE({name} = {addr:#x});\n' for name, addr in entries.items()))


def platform_exports(elf):
    return {k: v for k, v in symbols(elf).items() if k.startswith('_ZN7Nekotia2OS7Drivers')}


def link(ld, out, base, objects, *options):
    run(ld, '-m', 'elf_x86_64', '-nostdlib', '-static', '-z', 'max-page-size=4096',
        f'--defsym=DRIVER_BASE={base:#x}', '-T', 'drivers/module.ld', *options, *objects, '-o', out)


def prepare(ld, output, *objects):
    # IRQ adapters need platform addresses before the kernel is linked. This preliminary
    # image is never packaged. The real link resolves all imports and checks the layout.
    elf = Path(output).with_suffix('.prelink')
    link(ld, elf, BASE, objects, '--unresolved-symbols=ignore-all')
    entries = platform_exports(elf)
    if not entries:
        sys.exit('empty platform export table')
    definitions(Path(output), entries)


def imports(kernel, out):
    entries = symbols(kernel)
    definitions(Path(out), {k: v for k, v in entries.items() if 0xffffffff80000000 <= v < BASE})


def public_header(pub, out):
    der = run('openssl', 'pkey', '-pubin', '-in', pub, '-outform', 'DER')
    if len(der) != 44 or der[:12] != bytes.fromhex('302a300506032b6570032100'):
        sys.exit('expected an Ed25519 public key')
    Path(out).write_text('static constexpr uint8_t kDriverKey[] = {' +
                         ','.join(map(str, der[12:])) + '};\n')


def build(ld, output, stage1, private, public, *objects):
    out = Path(output)
    index = CATALOG.index(out.stem)
    base = BASE + SLOT * index
    elf = out.with_suffix('.elf')
    link(ld, elf, base, objects, '-T', out.parent / 'kernel.ld')
    if index == 0 and platform_exports(elf) != platform_exports(out.parent / 'platform.prelink'):
        sys.exit('platform exports moved during final link')
    sym = symbols(elf)
    offsets = [sym[k] - base for k in ('__rx_end', '__ro_end', '__image_end',
                                      'driver_load', 'driver_unload', 'driver_ioctl')]
    tag = hashlib.sha256(Path(stage1).read_bytes()).digest()
    header = struct.pack('<8s7I32s', b'NEKOSYS1', index, *offsets, tag)
    with tempfile.TemporaryDirectory(dir=out.parent) as tmp:
        payload, sig = Path(tmp) / 'image', Path(tmp) / 'signature'
        run('llvm-objcopy', '-O', 'binary', elf, payload)
        data = payload.read_bytes()
        if not 0 < len(data) <= offsets[2] <= SLOT or not all(0 <= x < offsets[0] for x in offsets[3:]):
            sys.exit(f'{out}: invalid module layout')
        payload.write_bytes(header + data)
        # The signer is the only reader of the private key.
        run('openssl', 'pkeyutl', '-sign', '-rawin', '-inkey', private, '-in', payload, '-out', sig)
        run('openssl', 'pkeyutl', '-verify', '-rawin', '-pubin', '-inkey', public,
            '-in', payload, '-sigfile', sig)
        with payload.open('ab') as f:
            f.write(sig.read_bytes())
        payload.replace(out)


if __name__ == '__main__':
    {'prepare': prepare, 'imports': imports, 'public': public_header, 'build': build}[sys.argv[1]](*sys.argv[2:])
