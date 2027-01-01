#!/usr/bin/env python3
"""Prove a reset write into a private QEMU ivshmem BAR and the UEFI fallback.

Only the isolated EFI test loader synthesizes a SystemMemory GAS and one
uncached descriptor for the test aperture. The production kernel stays intact.
The aperture records bytes but cannot reset the guest. QMP must separately
observe the guest reset and a second boot with the same kernel.
The control guest receives the identical FADT but no descriptor. It must
leave the aperture untouched and restart directly through firmware.
"""
import argparse
import os
from pathlib import Path
import re
import runpy
import shutil
import struct

HERE = Path(__file__).resolve().parent
TEST = runpy.run_path(str(HERE / 'test-reduced-power.py'))
POWER, UEFI, BUILD = TEST['POWER'], TEST['UEFI'], TEST['BUILD']
sha, check, save = POWER['sha'], POWER['check'], POWER['save']
OFFSET, VALUE = 0x1ffd, 0xa6
BEFORE = b'\xc3' * (1 << 20)
AFTER = BEFORE[:OFFSET] + bytes([VALUE]) + BEFORE[OFFSET+1:]

# On Q35 use only PCI 00:07.0 after the KVM, BOCHS and debug-port checks in
# the shared adapter. Preserve the BAR and all command bits except memory
# space enable. The host checks identity and the assigned BAR independently.
PROBE = r"""
#include <efipciio.h>
static UINT64 witness;
static BOOLEAN find_witness(void)
{
    EFI_HANDLE *handles = NULL;
    UINTN n = 0;
    if (uefi_call_wrapper(BS->LocateHandleBuffer, 5, ByProtocol, &gEfiPciIoProtocolGuid,
                          NULL, &n, &handles) != EFI_SUCCESS || !handles || n > 256)
        return FALSE;
    for (UINTN i = 0; i < n; ++i) {
        EFI_PCI_IO_PROTOCOL *pci = NULL;
        UINTN segment, bus, device, function;
        if (uefi_call_wrapper(BS->HandleProtocol, 3, handles[i], &gEfiPciIoProtocolGuid,
                              (void **)&pci) != EFI_SUCCESS || !pci ||
            uefi_call_wrapper(pci->GetLocation, 5, pci, &segment, &bus, &device, &function) ||
            segment || bus || device != 7 || function) continue;
        UINT32 cfg[8];
        if (uefi_call_wrapper(pci->Pci.Read, 5, pci, EfiPciIoWidthUint32, 0, 8, cfg) ||
            cfg[0] != 0x11101af4 || (cfg[2] >> 16) != 0x0500 ||
            (cfg[6] & 0xfffffu) != 12 || !cfg[7] || cfg[7] >= 0x10000) break;
        UINT16 enabled = (UINT16)cfg[1] | 2u, actual;
        if ((!(cfg[1] & 2u) && uefi_call_wrapper(pci->Pci.Write, 5, pci,
                EfiPciIoWidthUint16, 4, 1, &enabled)) ||
            uefi_call_wrapper(pci->Pci.Read, 5, pci, EfiPciIoWidthUint16, 4, 1, &actual) ||
            actual != enabled) break;
        witness = ((UINT64)cfg[7] << 32) | (cfg[6] & ~15u);
        break;
    }
    return !uefi_call_wrapper(BS->FreePool, 1, handles) && witness;
}
"""

# The last descriptor must fit in the remaining bytes of the loader's
# page allocation. No firmware memory or service calls after exit.
APPEND = r"""
static EFI_STATUS witness_exit(EFI_HANDLE image, BootInfo *info)
{
    UINT8 mode = probe_byte(0xa42);
    if (mode != 0x44 && mode != 0x33) return EFI_ABORTED;
    EFI_STATUS status = exit_with_map(image, info);
    if (status != EFI_SUCCESS) return status;
    MemoryMap *m = info->memory_map;
    UINTN count = mmap_get_entry_count(m);
    if (!witness || !count || count >= HOBBYOS_EFI_DESCRIPTORS ||
        ((UINTN)m->Base & 4095) || !(m->Size & 4095) ||
        m->DescriptorSize > 4096 - (m->Size & 4095)) return EFI_ABORTED;
    for (UINTN i = 0; i < count; ++i) {
        const EfiMemoryDescriptor *d = mmap_get_descriptor(m, i);
        if (d->PhysicalStart < witness + (1u << 20) &&
            witness < d->PhysicalStart + (d->NumberOfPages << 12)) return EFI_ABORTED;
    }
    if (mode == 0x33) return EFI_SUCCESS;
    EfiMemoryDescriptor *extra = mmap_get_descriptor(m, count);
    for (UINTN i = 0; i < m->DescriptorSize; ++i) ((UINT8 *)extra)[i] = 0;
    extra->Type = EFI_MEMORY_MAPPED_IO;
    extra->PhysicalStart = witness;
    extra->NumberOfPages = 256;
    extra->Attribute = 1;
    m->Size += m->DescriptorSize;
    return EFI_SUCCESS;
}
#define exit_with_map witness_exit
"""


def make_loader(args, receipt, inputs):
    """Reuse the stock-loader check and private RSDP, XSDT and FADT copies."""
    base = TEST['ADAPTER'].read_text()
    stem = 'static BOOLEAN reduced_handoff('
    check(base.count(stem) == 1, 'unexpected adapter')
    lo, hi = base.index('    UINT32 size = 268'), base.index('    seal_bytes(f, size, 9);')
    patch = f'''    if (!(get_u32(f + 112) & (1u << 10)) || !find_witness()) return FALSE;
    UINT32 size = 244;
    UINT64 target = witness + {OFFSET:#x};
    f[116] = 0; f[117] = 8; f[118] = 0; f[119] = 1;
    CopyMem(f + 120, &target, 8);
    f[128] = {VALUE:#x};
'''
    adapter = args.output / TEST['ADAPTER'].name
    code = (base[:lo] + patch + base[hi:]).replace(stem, PROBE + stem)
    adapter.write_text(code.replace('HOBRED01', 'HOBMMI01') + APPEND)
    receipt['adapter'] = sha(adapter)
    build = TEST['build']
    build.__globals__['ADAPTER'] = adapter
    try:
        image, hashes = build(args, receipt, inputs)
    finally:
        build.__globals__['ADAPTER'] = TEST['ADAPTER']
    receipt['fixture_image'] = receipt.pop('reduced_image')
    receipt['fixture_payload'] = receipt.pop('reduced_payload')
    return image, hashes


class Fixture(TEST['Fixture']):
    def __init__(self, hashes, source, admitted):
        super().__init__('restart', hashes, source, False)
        self.admitted = admitted
        self.plan = POWER['PLAN'].replace('port=0xcf9 value=0xf', f'port=0x0 value={VALUE:#x}')
        if admitted:
            self.planned = 'acpi-reset-mmio port=0x0'
            self.executed = self.planned + ' polls=1000000'
        else:
            self.planned = 'uefi-reset port=0x0 reason=reset-unavailable'
            self.executed = 'uefi-reset port=0x0 polls=0'

    def options(self, folder, inputs):
        opts = super().options(folder, inputs)
        self.path = folder / 'witness.bin'
        self.path.write_bytes(BEFORE)
        mode = 0x44 if self.admitted else 0x33
        return opts + ['-chardev', 'null,id=mode',
                       '-device', f'isa-debugcon,iobase=0xa42,readback={mode:#x},chardev=mode',
                       '-object', 'memory-backend-file,id=probe,share=on,mem-path=witness.bin,size=1M',
                       '-device', 'ivshmem-plain,id=witness,addr=0x7,memdev=probe']

    def inspect(self, folder, data, capture, root, regions):
        self.ports(False)
        check(self.path.read_bytes() == (AFTER if self.admitted and self.tables else BEFORE),
              'unexpected contents of MMIO witness')
        pci = capture('witness-pci', 0xe0038000, 32)
        ident, command = struct.unpack_from('<IH', pci)
        bar, = struct.unpack_from('<Q', pci, 24)
        base = bar & ~15
        check(ident == 0x11101af4 and command & 2 and bar & 0xfffff == 12 and base >> 32,
              'unexpected test BAR')
        covering = [(lo, hi, t) for lo, hi, t in regions if lo < base+len(BEFORE) and base < hi]
        check(covering == ([(base, base + len(BEFORE), 11)] if self.admitted else []),
              'unexpected MMIO descriptor')
        if self.admitted:
            stride, = struct.unpack_from('<Q', (folder/'original-map.bin').read_bytes(), 16)
            entry = (folder/'efi-descriptors.bin').read_bytes()[-stride:]
            check(entry == struct.pack('<IIQQQQ', 11, 0, base, 0, 256, 1).ljust(stride, b'\0'),
                  'unexpected MMIO attributes')
        check(len(re.findall(r'^\[PCI_INSTANCE\] source=boot bdf=0000:00:07\.0 .*'
                             rf' driver=none .*2:mmio64@{base:#x}$', data, re.M)) == 1,
              'missing unclaimed witness')
        check(data.splitlines().count(f'[RESET_REGISTER] space=mmio address={base+OFFSET:#x}') == 1,
              'reset target mismatch')
        items = UEFI['BOARD']['acpi']['firmware'](capture, root, regions)
        rsdp, = struct.unpack_from('<Q', (folder/'original.bin').read_bytes(), 40)
        entry, = [row for row in items if row[1] == 'FACP']
        check(tuple(entry[2:]) == (rsdp+8192, 244, 3), 'wrong fixture FADT')
        slot = entry[0]
        check(any(lo <= rsdp and hi >= rsdp + 12288 and t == 9 for lo, hi, t in regions),
              'missing fixture ACPI pages')
        marker, origin = struct.unpack('<8sQ', capture('witness-root', rsdp + 64, 16))
        check(marker == b'HOBMMI01', 'wrong private root marker')

        def original(label, addr, size):
            check((addr + size <= rsdp or addr >= rsdp + 12288) and
                  any(lo <= addr and hi >= addr+size and t in (4, 6, 9, 10)
                      for lo, hi, t in regions), 'invalid original ACPI storage')
            raw = bytearray(capture('ovmf-' + label, addr, size))
            check(sum(raw) % 256 == 0, 'bad original checksum')
            return raw

        r = original('root', origin, 36)
        xsdt, = struct.unpack_from('<Q', r, 24)
        struct.pack_into('<I', r, 16, 0)
        struct.pack_into('<Q', r, 24, rsdp+4096)
        r[8] = (r[8] - sum(r[:20])) & 255
        r[32] = (r[32] - sum(r)) & 255
        check(r == root, 'unexpected RSDP delta')
        x = original('xsdt', xsdt, 36 + 8*len(items))
        fadt, = struct.unpack_from('<Q', x, 36 + 8*slot)
        struct.pack_into('<Q', x, 36 + 8*slot, rsdp+8192)
        x[9] = (x[9] - sum(x)) & 255
        check(x == (folder/'xsdt.bin').read_bytes(), 'unexpected XSDT delta')
        f = original('fadt', fadt, 244)
        check(f[:4] == b'FACP' and f[116:118] == b'\x01\x08' and
              struct.unpack_from('<Q', f, 120)[0] == 0xcf9, 'unexpected OVMF reset')
        struct.pack_into('<4BQB', f, 116, 0, 8, 0, 1, base+OFFSET, VALUE)
        f[9] = (f[9] - sum(f)) & 255
        check(f == (folder/f'sdt-{slot}.bin').read_bytes(), 'unexpected FADT delta')
        self.tables.append(dict(mmio=base+OFFSET, witness=sha(self.path), gas=f[116:129].hex(),
                                runtime=UEFI['runtime'](folder, capture, False, data)))


def fallback(boot, tail, role, smp, baseline, fixture):
    if not fixture.admitted:
        return POWER['power_proof'](boot, tail, role, smp, baseline, fixture)
    extra = ['[POWER] request=restart stage=fallback method=uefi-reset reason=no-effect polls=0',
             '[POWER] request=restart stage=execute method=uefi-reset port=0x0 polls=0']
    suffix = '\n'.join(extra)+'\n'
    check(tail.endswith(suffix), 'missing exact firmware fallback')
    proof = POWER['power_proof'](boot, tail[:-len(suffix)], role, smp, baseline, fixture)
    proof['markers'].extend(extra)
    return proof


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('--image', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--firmware', type=Path, default=Path('/usr/share/OVMF'))
    parser.add_argument('--smp', type=int, choices=[1,4], default=4)
    parser.add_argument('--boot-menu', action='store_true')
    args = parser.parse_args()
    args.image = args.image.resolve(strict=True)
    check(args.image.is_file() and args.image.stat().st_size == 64*1024*1024, 'expected FAT image')
    args.source = args.image.parent
    args.firmware = args.firmware.resolve(strict=True)
    args.output = args.output.resolve()
    args.shutdown_only = False
    os.umask(0o077)
    args.output.mkdir(parents=True)
    tools = [*BUILD['READERS'], Path(__file__), TEST['ADAPTER'], HERE/'test-reduced-power.py',
             HERE/'test-platform-power.py', HERE/'test-uefi-power.py', HERE/'memory_evidence.py',
             Path(shutil.which('qemu-system-x86_64'))]
    receipt = dict(hardware=False, image=sha(args.image), smp=args.smp, synthetic_mmio=True,
                   rows=[], tools={p.name:sha(p) for p in tools})
    try:
        inputs = BUILD['inventory'](args.source)
        save(args.output/'inputs.json', inputs)
        image, hashes = make_loader(args, receipt, inputs)
        namespace = POWER['replay'].__globals__
        old = namespace['power_proof']
        try:
            namespace['power_proof'] = fallback
            for admitted in (True, False):
                dest = args.output / ('mapped' if admitted else 'absent')
                dest.mkdir()
                fixture = Fixture(hashes, receipt['source'], admitted)
                opts = argparse.Namespace(output=dest, image=image, firmware=args.firmware,
                                          smp=args.smp, baseline=False)
                row = POWER['collect'](opts, 'restart', fixture)
                check(len(fixture.tables) == len(row['boots']) == 2 and
                      fixture.path.read_bytes() == (AFTER if admitted else BEFORE) and
                      receipt['fixture_image'] == sha(image) == row['inputs']['disk.img'],
                      'changed inputs or invalid postcondition')
                receipt['rows'].append(dict(**row, tables=fixture.tables, admitted=admitted,
                                            ports=fixture.ports(True)))
        finally:
            namespace['power_proof'] = old
        check(len({r['uuid'] for r in receipt['rows']}) == 2 and
              len({t['gas'] for r in receipt['rows'] for t in r['tables']}) == 1 and
              receipt['image'] == sha(args.image) and BUILD['inventory'](args.source) == inputs and
              receipt['tools'] == {p.name:sha(p) for p in tools}, 'input drift or changed target')
        receipt['status'] = 'PASS_RESET_MMIO_GUEST'
        save(args.output/'receipt.json', receipt)
        print(receipt['status'], sha(args.output/'receipt.json'))
    except Exception as exc:
        receipt.update(status='REFUSED', error=str(exc))
        save(args.output/'refusal.json', receipt)
        raise


if __name__ == '__main__':
    main()
