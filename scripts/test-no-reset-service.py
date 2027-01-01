#!/usr/bin/env python3
"""Prove the terminal x86 reset and reversible shutdown refusal on Q35/KVM.

The isolated EFI fixture masks the two optional firmware pointers in BootInfo
and removes ACPI reset and 8042 advertisements from a private FADT. No kernel
edit or firmware table write is needed. Both VMs boot the same FAT image.
"""
import argparse
import os
from pathlib import Path
import re
import runpy
import shutil
import struct
import zlib

HERE = Path(__file__).resolve().parent
TEST = runpy.run_path(str(HERE / 'test-reduced-power.py'))
POWER, BUILD, UEFI = TEST['POWER'], TEST['BUILD'], TEST['UEFI']
check, sha, save = POWER['check'], POWER['sha'], POWER['save']

# The existing EFI test adapter has already checked KVM, the two debug
# ports and Q35's firmware signature. Save the original service addresses
# in the private ACPI allocation for an independent readback.
MASK = r"""
static EFI_STATUS mask_service(EFI_HANDLE image, BootInfo *info)
{
    EFI_STATUS status = exit_with_map(image, info);
    if (status != EFI_SUCCESS) return status;
    if (!info->efi_runtime_table) return EFI_ABORTED;
    UINT64 *saved = (UINT64 *)((UINT8 *)info->rsdp + 80);
    saved[0] = info->efi_runtime_table;
    saved[1] = info->efi_memory_attributes;
    info->efi_runtime_table = 0;
    info->efi_memory_attributes = 0;
    return EFI_SUCCESS;
}
#define exit_with_map mask_service
"""


def build(args, receipt, inputs):
    adapter = TEST['ADAPTER']
    source = adapter.read_text()
    lo = source.index('    UINT32 size = 268, flags = ')
    hi = source.index('    seal_bytes(f, size, 9);', lo)
    patch = '''    UINT32 size = 244;
    if (!(f[113] & 4u) || (f[109] & 2u)) return FALSE;
    f[113] &= (UINT8)~4u;
    SetMem(f + 116, 13, 0);
'''
    output = args.output / adapter.name
    output.write_text((source[:lo] + patch + source[hi:]).replace('HOBRED01', 'HOBNOR01') + MASK)
    receipt['adapter'] = sha(output)
    namespace = TEST['build'].__globals__
    namespace['ADAPTER'] = output
    try:
        image, hashes = TEST['build'](args, receipt, inputs)
    finally:
        namespace['ADAPTER'] = adapter
    receipt['fixture_image'] = receipt.pop('reduced_image')
    receipt['fixture_payload'] = receipt.pop('reduced_payload')
    return image, hashes


def verify_runtime(folder, data, capture, table, mat):
    info = (folder/'original.bin').read_bytes()
    kept = (folder/'retained.bin').read_bytes()
    check(len(info) == len(kept) == 656 and info[320:] == kept[320:] and
          info[320:328] == info[648:] == bytes(8), 'unmasked BootInfo pointers')
    stride, = struct.unpack_from('<Q', (folder/'original-map.bin').read_bytes(), 16)
    raw = (folder/'efi-descriptors.bin').read_bytes()
    regions = []
    for i in range(0, len(raw), stride):
        kind, first, pages, attr = struct.unpack_from('<I4xQ8xQQ', raw, i)
        regions.append((kind, first, first + pages*4096, attr))
    # The descriptors are unchanged. No firmware page table was built.
    counts = UEFI['map_summary'](regions).split(' leaves_4k=')[0]
    check(data.count('[EFI_MAP]') == 1 and
          data.splitlines().count(counts + ' leaves_4k=0 leaves_2m=0') == 1,
          'runtime pages unexpectedly mapped')

    def covers(addr, size, kind):
        return any(k == kind and lo <= addr and addr+size <= hi and
                   attr & UEFI['RUNTIME'] and not attr & UEFI['READ_PROTECT']
                   for k, lo, hi, attr in regions)

    check(table and not table % 8 and covers(table, 24, 6), 'original service table absent')
    header = capture('ovmf-header', table, 24)
    sig, rev, size, crc, reserved = struct.unpack('<8s4I', header)
    check(sig == b'RUNTSERV' and rev and not reserved and 112 <= size <= 4096 and
          covers(table, size, 6), 'original service table invalid')
    body = capture('ovmf-service', table, size)
    check(body.startswith(header) and zlib.crc32(body[:16]+bytes(4)+body[20:]) == crc,
          'bad original service table CRC')
    entry, = struct.unpack_from('<Q', body, 104)
    check(covers(entry, 1, 5), 'original ResetSystem missing')
    return dict(table=table, entry=entry, attributes=UEFI['attributes'](capture, mat, entry, regions))


class Fixture(TEST['Fixture']):
    ssdt = UEFI['SSDT']

    def __init__(self, hashes, source, *, shutdown=False):
        super().__init__('shutdown' if shutdown else 'restart', hashes, source, False)
        sleep = 'incomplete' if shutdown else 'ok'
        self.plan = ('[POWER_PLAN] reset=not_advertised port=0x0 value=0x0 control=ok '
                     f'pm1a=0x604 pm1b=0x0 s5={sleep} a=0 b=0')
        self.planned = 'x86-triple-fault port=0x0'
        self.executed = self.planned + ' polls=0'

    def verify(self, data, image):
        check(image == self.source and data.count('[POWER_FIRMWARE]') == 1 and
              data.splitlines().count('[POWER_FIRMWARE] reset-system=unavailable policy=default') == 1,
              'unexpected source or available firmware service')
        check(data.count('[POWER_PLAN]') == 1 and data.splitlines().count(self.plan) == 1 and
              '[RESET_REGISTER]' not in data, 'unexpected register plan')
        check(data.count('[AML]') == 1 + int(self.role == 'shutdown') and
              len(re.findall(r'^\[AML\] kind=DSDT physical=0x[0-9a-f]+ status=ok$', data, re.M)) == 1,
              'invalid AML inventory')

    def inspect(self, folder, data, capture, root, regions, *, rows=None):
        self.ports(False)
        self.verify(data, self.source)
        if rows is None:
            rows = UEFI['BOARD']['acpi']['firmware'](capture, root, regions)
        tables = [(addr, (folder/f'sdt-{i}.bin').read_bytes()) for i, t, addr, *_ in rows if t == 'SSDT']
        check([raw for _, raw in tables] == ([self.ssdt] if self.role == 'shutdown' else []),
              'wrong or extra SSDT')
        for addr, _ in tables:
            check(data.splitlines().count(f'[AML] kind=SSDT physical={addr:#x} status=unsupported') == 1,
                  'incomplete AML not attributed to test SSDT')
        rsdp, = struct.unpack_from('<Q', (folder/'original.bin').read_bytes(), 40)
        xsdt, fadt = rsdp+4096, rsdp+8192
        check(not rsdp % 4096 and any(lo <= rsdp and hi >= fadt+4096 and kind == 9
              for lo, hi, kind in regions), 'missing private ACPI copies')
        magic, origin, table, mat = struct.unpack('<8sQQQ', capture('mask', rsdp+64, 32))
        check(magic == b'HOBNOR01', 'wrong ACPI adapter')
        row, = [entry for entry in rows if entry[1] == 'FACP']
        check(tuple(row[2:]) == (fadt, 244, 3), 'unexpected FADT')
        slot = row[0]

        def load(name, addr, size):
            check((addr+size <= rsdp or addr >= fadt+4096) and
                  any(lo <= addr and hi >= addr+size and kind in (4, 6, 9, 10)
                      for lo, hi, kind in regions), 'unsafe source table')
            raw = bytearray(capture('ovmf-'+name, addr, size))
            check(sum(raw) % 256 == 0, 'wrong original checksum')
            return raw

        r = load('rsdp', origin, 36)
        old_x, = struct.unpack_from('<Q', r, 24)
        struct.pack_into('<IIQ', r, 16, 0, 36, xsdt)
        r[8] = (r[8] - sum(r[:20])) & 255
        r[32] = (r[32] - sum(r)) & 255
        check(r == root, 'unexpected RSDP delta')
        x = load('xsdt', old_x, 36 + 8*len(rows))
        old_f, = struct.unpack_from('<Q', x, 36 + 8*slot)
        struct.pack_into('<Q', x, 36 + 8*slot, fadt)
        x[9] = (x[9] - sum(x)) & 255
        check(x == (folder/'xsdt.bin').read_bytes(), 'unexpected XSDT delta')
        f = load('fadt', old_f, 244)
        check(f[:4] == b'FACP' and f[109:111] == bytes(2) and f[113] & 4 and
              f[116:118] == b'\x01\x08' and struct.unpack_from('<Q', f, 120)[0] == 0xcf9,
              'unexpected 8042 or reset register')
        f[113] &= ~4
        f[116:129] = bytes(13)
        f[9] = (f[9] - sum(f)) & 255
        check(f == (folder/f'sdt-{slot}.bin').read_bytes(), 'unexpected FADT delta')
        self.tables.append(dict(original=[origin, old_x, old_f], copy=[rsdp, xsdt, fadt],
                                masked=verify_runtime(folder, data, capture, table, mat)))


def run(args, receipt):
    tools = [*BUILD['READERS'], Path(__file__), TEST['ADAPTER'], HERE/'test-reduced-power.py',
             HERE/'test-platform-power.py', HERE/'test-uefi-power.py', HERE/'memory_evidence.py',
             Path(shutil.which('qemu-system-x86_64'))]
    receipt['tools'] = {p.name:sha(p) for p in tools}
    inputs = BUILD['inventory'](args.source)
    save(args.output/'inputs.json', inputs)
    image, hashes = build(args, receipt, inputs)
    opts = argparse.Namespace(output=args.output, image=image, firmware=args.firmware, smp=4,
                              accel='kvm', timeout=120, legacy_loader=None, baseline=False)
    restart = Fixture(hashes, receipt['source'])
    row = POWER['collect'](opts, 'restart', restart)
    check(len(restart.tables) == len(row['boots']) == 2, 'missing second boot')
    receipt['restart'] = dict(**row, tables=restart.tables, ports=restart.ports(False))
    shutdown = Fixture(hashes, receipt['source'], shutdown=True)
    info = dict(hashes=hashes, source=receipt['source'])
    refused = BUILD['guest'](opts, BUILD['NO_SERVICE'], image, info, no_service=shutdown)
    check(len(shutdown.tables) == 1 and sha(image) == receipt['fixture_image'] ==
          row['inputs']['disk.img'] == refused['inputs']['disk.img'], 'changed fixture or wrong boot count')
    receipt['shutdown'] = dict(**refused, tables=shutdown.tables, ports=shutdown.ports(False))
    check(inputs == BUILD['inventory'](args.source) and sha(args.image) == receipt['image'] and
          receipt['tools'] == {p.name:sha(p) for p in tools}, 'input drift')


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('--image', required=True, type=Path)
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--firmware', type=Path, default=Path('/usr/share/OVMF'))
    parser.add_argument('--boot-menu', action='store_true')
    args = parser.parse_args()
    args.image = args.image.resolve(strict=True)
    check(args.image.is_file() and args.image.stat().st_size == 64*1024*1024, 'expected FAT image')
    args.firmware = args.firmware.resolve(strict=True)
    args.source = args.image.parent
    args.output = args.output.resolve()
    args.shutdown_only = False
    os.umask(0o077)
    args.output.mkdir(parents=True)
    receipt = dict(hardware=False, image=sha(args.image), smp=4, synthetic_missing_service=True)
    try:
        run(args, receipt)
    except Exception as exc:
        save(args.output/'refusal.json', dict(**receipt, status='REFUSED', error=str(exc)))
        raise
    receipt['status'] = 'PASS_NO_RESET_SERVICE'
    save(args.output/'receipt.json', receipt)
    print(receipt['status'], sha(args.output/'receipt.json'))


if __name__ == '__main__':
    main()
