#!/usr/bin/env python3
"""Exercise the final x86 restart in a private Q35/KVM guest.

The test derivative hides the two legacy reset routes from the selector
and makes the last call of the EFI bridge return. The guest must announce
the final reset, produce KVM_EXIT_SHUTDOWN and boot the same image again.
"""
import argparse
import os
from pathlib import Path
import re
import resource
import runpy
import shutil

HERE = Path(__file__).resolve().parent
RETURN = runpy.run_path(str(HERE/'test-firmware-return.py'))
UEFI, POWER, BUILD = RETURN['UEFI'], RETURN['POWER'], RETURN['BUILD']
check, sha, save = POWER['check'], POWER['sha'], POWER['save']
inventory = BUILD['inventory']
KVM_EXIT_SHUTDOWN = 8


def build(args, receipt, sources):
    out = args.output
    tree, control = BUILD['build'](out, sources, False, boot_menu=args.boot_menu)
    receipt['control'] = control
    RETURN['compact'](tree/'hobbyos.img')
    original = BUILD['payloads'](args.image, out/'production-payload', control)

    # Apply the same synthetic input loss as the EFI-only restart test.
    staging = out/'unavailable-ports'
    for name in sources:
        target = staging/name
        target.parent.mkdir(exist_ok=True, parents=True)
        shutil.copyfile(tree/name, target)
    check(inventory(staging) == sources, 'control changed before port masking')
    masked = {**sources, UEFI['SEQUENCE']:UEFI['reset_source'](staging)}
    check(inventory(staging) == masked, 'unexpected port mask delta')
    receipt['mask_patch'] = sha(out/'reset.patch')
    image, derived = RETURN['derivative'](out, staging, control, masked, 'restart')
    final = inventory(image.parent)
    check(final.keys() == sources.keys() and
          {k for k in final if final[k] != sources[k]} == {UEFI['SEQUENCE'], RETURN['BRIDGE']} and
          final[UEFI['SEQUENCE']] == masked[UEFI['SEQUENCE']] and
          derived['source'] == BUILD['source_id'](final), 'unexpected terminal fixture inputs')
    modified = BUILD['payloads'](image, out/'derived-payload', derived)
    check({k for k in original if original[k] != modified[k]} == {'kernel.elf'},
          'unexpected FAT payload change')
    receipt['derived'] = derived
    return image, derived


class Fixture(UEFI['Fixture']):
    def __init__(self, build):
        super().__init__('restart', build)

    def options(self, folder, inputs):
        self.witness = folder/'return.bin'
        self.trace = folder/'kvm.trace'
        return super().options(folder, inputs) + [
            '-chardev', 'file,id=returned,path=return.bin',
            '-device', f'isa-debugcon,iobase={RETURN["PORT"]:#x},chardev=returned',
            '-trace', 'enable=kvm_run_exit,file=kvm.trace']

    def observe(self, reset):
        # KVM reports an x86 triple fault as a shutdown exit. QEMU turns
        # that exit into a guest RESET event. Port resets alone cannot
        # satisfy both observations. Permit only a single such exit.
        check(self.witness.read_bytes() == (b'\x00' if reset else b''),
              'expected exactly one returning EFI cold reset between boots')
        exits = []
        with self.trace.open('rb') as stream:
            for line in stream:
                if b'kvm_run_exit' not in line:
                    continue
                match = re.search(rb'kvm_run_exit cpu_index (\d+), reason (\d+)\n$', line)
                if not match:
                    check(not line.endswith(b'\n'), 'unrecognized KVM trace format')
                    continue
                if int(match[2]) == KVM_EXIT_SHUTDOWN:
                    exits.append(int(match[1]))
        check(len(exits) == int(reset) and all(cpu < 4 for cpu in exits),
              'wrong KVM shutdown exits '+repr(exits))
        return exits

    def inspect(self, folder, data, capture, root, regions):
        self.observe(bool(self.attributes))
        super().inspect(folder, data, capture, root, regions)


def power_proof(boot, tail, role, smp, baseline, fixture):
    check(not baseline and role == 'restart', 'terminal reset reserved for restart')
    extra = ['[POWER] request=restart stage=fallback method=x86-triple-fault reason=no-effect polls=0',
             '[POWER] request=restart stage=execute method=x86-triple-fault port=0x0 polls=0']
    suffix = '\n'.join(extra)+'\n'
    check(tail.endswith(suffix), 'no terminal x86 reset '+repr(tail[-340:]))
    primary = tail[:-len(suffix)]
    proof = POWER['power_proof'](boot, primary, role, smp, baseline, fixture)
    check(primary.endswith(proof['markers'][-1]+'\n'), 'unexpected data after EFI request')
    proof['markers'].extend(extra)
    return proof


def run(args, receipt):
    tools = [*BUILD['READERS'], Path(__file__), HERE/'test-platform-power.py',
             HERE/'test-uefi-power.py', HERE/'test-firmware-return.py', HERE/'memory_evidence.py',
             Path(shutil.which('qemu-system-x86_64'))]
    receipt['tools'] = {p.name:sha(p) for p in tools}
    sources = inventory(HERE.parent)
    receipt['image_sha256'] = sha(args.image)
    image, derived = build(args, receipt, sources)
    opts = argparse.Namespace(output=args.output, image=image, firmware=args.firmware,
                              smp=4, baseline=False)
    fixture = Fixture(derived)
    # Bound the optional QEMU trace even if the guest cannot return.
    limit = resource.getrlimit(resource.RLIMIT_FSIZE)
    cap = 128 * 1024 * 1024
    if limit[0] != resource.RLIM_INFINITY:
        cap = min(cap, limit[0])
    namespace = POWER['replay'].__globals__
    previous = namespace['power_proof']
    try:
        resource.setrlimit(resource.RLIMIT_FSIZE, (cap, limit[1]))
        namespace['power_proof'] = power_proof
        row = POWER['collect'](opts, 'restart', fixture)
    finally:
        namespace['power_proof'] = previous
        resource.setrlimit(resource.RLIMIT_FSIZE, limit)
    check(sha(image) == derived['hashes']['hobbyos.img'] == row['inputs']['disk.img'] and
          len(fixture.attributes) == len(row['boots']) == 2, 'wrong image or missing readback')
    receipt.update(row=row, attributes=fixture.attributes, reset_cpus=fixture.observe(True),
                   witness=sha(fixture.witness), trace=sha(fixture.trace))
    RETURN['compact'](args.output/'restart/disk.img')
    check(inventory(HERE.parent) == sources and sha(args.image) == receipt['image_sha256'] and
          receipt['tools'] == {p.name:sha(p) for p in tools}, 'input drift')


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('--image', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--firmware', type=Path, default=Path('/usr/share/OVMF'))
    parser.add_argument('--boot-menu', action='store_true')
    args = parser.parse_args()
    args.image = args.image.resolve(strict=True)
    check(args.image.is_file(), 'expected regular FAT image')
    args.firmware = args.firmware.resolve(strict=True)
    args.output = args.output.resolve()
    os.umask(0o077)
    args.output.mkdir(parents=True)
    receipt = dict(smp=4, hardware=False, synthetic_firmware_return=True, masked_ports=True)
    try:
        run(args, receipt)
    except Exception as exc:
        receipt.update(status='REFUSED', error=str(exc))
        save(args.output/'refusal.json', receipt)
        raise
    receipt['status'] = 'PASS_TERMINAL_RESET'
    save(args.output/'receipt.json', receipt)
    print(receipt['status'], sha(args.output/'receipt.json'))


if __name__ == '__main__':
    main()
