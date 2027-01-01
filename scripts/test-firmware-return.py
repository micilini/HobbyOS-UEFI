#!/usr/bin/env python3
"""Prove recovery when an EFI-first power request unexpectedly returns.

Only private Q35/KVM images run the injected return. The real assembly
bridge switches page tables and stacks. Its final call targets a returning
procedure that emits the received EFI reset type on a guest debug port.
The shutdown case also gives the simulated Acer an EFI-first preference.
"""
import argparse
import difflib
import os
from pathlib import Path
import runpy
import shutil
import subprocess

HERE = Path(__file__).resolve().parent
UEFI = runpy.run_path(str(HERE/'test-uefi-power.py'))
POWER, BUILD = UEFI['POWER'], UEFI['BUILD']
check, sha, save = POWER['check'], POWER['sha'], POWER['save']
inventory = BUILD['inventory']
BRIDGE = 'kernel/src/power/efi_reset_call.S'
POLICY = 'kernel/src/power/platform_policy.h'
PORT = 0xa43
PROBE = f"""    call .Lreturn_probe
    jmp .Lafter_probe
.Lreturn_probe:
    movb %cl,%al
    movw ${PORT:#x},%dx
    outb %al,%dx
    ret
.Lafter_probe:
"""


def compact(path):
    """Only reclaim zero blocks created in the private test directories."""
    before = sha(path)
    subprocess.run(['fallocate', '--dig-holes', path], timeout=20, check=True)
    check(before == sha(path), 'test disk changed during compaction')


def derivative(out, control_tree, control, sources, role):
    """Limit each source delta to the observed call and optional model preference."""
    edits = {BRIDGE: ('    call *%r11\n', PROBE)}
    if role == 'shutdown':
        rule = '.name = "acer-x514-51t", .prefer_efi_restart = true'
        edits[POLICY] = (rule, rule+', .prefer_efi_shutdown = true')
    tree = out/'source'
    expected = sources.copy()
    delta = []
    for name in sources:
        target = tree/name
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(control_tree/name, target)
        check(sha(target) == sources[name], 'control changed '+name)
        if name in edits:
            old, new = edits[name]
            text = target.read_text()
            check(text.count(old) == 1 and new not in text, 'fixture target changed '+name)
            updated = text.replace(old, new)
            target.write_text(updated)
            expected[name] = sha(target)
            delta.extend(difflib.unified_diff(text.splitlines(True), updated.splitlines(True),
                                              'a/'+name, 'b/'+name))
    source = BUILD['source_id'](expected)
    check(source != control['source'] and inventory(tree) == expected and
          {k for k in sources if sources[k] != expected[k]} == edits.keys(),
          'unexpected derivative inputs')
    (out/'fixture.patch').write_text(''.join(delta))
    save(out/'inputs.json', expected)
    env = dict(PATH='/usr/bin:/bin', HOME=str(tree), TMPDIR=str(tree), LC_ALL='C',
               HOBBYOS_VALIDATION_CONTRACT='guarded-kernel-stacks', PYTHONDONTWRITEBYTECODE='1')
    with (out/'build.log').open('wb') as stream:
        subprocess.run(control['command'], cwd=tree, env=env, stdout=stream,
                       stderr=subprocess.STDOUT, timeout=300, check=True)
    policy = tree/'artifacts/build/baremetal-boot-trace/production-test-policy.log'
    marker = BUILD['PRODUCTION'] + source.encode() + b' rx=0\n'
    elf = (tree/'kernel.elf').read_bytes()
    check(policy.read_text().count('[BOOT][PRODUCTION_TEST_POLICY] PASS ') == 1 and
          elf.count(BUILD['PRODUCTION']) == elf.count(marker) == 1 and inventory(tree) == expected,
          'wrong derivative identity or production policy')
    compact(tree/'hobbyos.img')
    result = dict(source=source, command=control['command'], policy=sha(policy),
                  patch=sha(out/'fixture.patch'), inputs=sha(out/'inputs.json'), log=sha(out/'build.log'),
                  hashes={k:sha(tree/k) for k in ('kernel.elf', 'BOOTX64.EFI', 'hobbyos.img')})
    return tree/'hobbyos.img', result


class ReturnFixture(UEFI['Fixture']):
    def __init__(self, build, role):
        # Both roles use the unmodified Q35 tables and Acer SMBIOS. The
        # normal UEFI shutdown fixture would inject an incomplete S5.
        super().__init__('restart', build, model=True)
        self.role = role
        self.expected = b'\x00' if role == 'restart' else b'\x02'
        if role == 'shutdown':
            self.planned = 'uefi-shutdown port=0x0 reason=platform-preference'
            self.executed = 'uefi-shutdown port=0x0 polls=0'

    def options(self, folder, inputs):
        self.channel = folder/'return.bin'
        return super().options(folder, inputs) + [
            '-chardev', 'file,id=returned,path=return.bin',
            '-device', f'isa-debugcon,iobase={PORT:#x},chardev=returned']

    def inspect(self, folder, data, capture, root, regions):
        expected = self.expected if self.attributes else b''
        check(self.channel.read_bytes() == expected, 'unexpected probe during boot')
        super().inspect(folder, data, capture, root, regions)


def power_proof(boot, tail, role, smp, baseline, fixture):
    check(not baseline and role == fixture.role, 'wrong return fixture')
    method, port = ('acpi-reset', '0xcf9') if role == 'restart' else ('acpi-s5', '0x604')
    prefix = f'[POWER] request={role} stage='
    extra = [prefix+f'fallback method={method} reason=no-effect polls=1000000',
             prefix+f'execute method={method} port={port} polls=1000000']
    suffix = '\n'.join(extra)+'\n'
    check(tail.endswith(suffix), 'missing terminal ACPI fallback '+repr(tail[-340:]))
    primary = tail[:-len(suffix)]
    proof = POWER['power_proof'](boot, primary, role, smp, baseline, fixture)
    check(primary.endswith(proof['markers'][-1]+'\n'), 'unexpected data after EFI request')
    proof['markers'].extend(extra)
    return proof


def run(args, receipt):
    out = args.output
    tools = [*BUILD['READERS'], Path(__file__), HERE/'test-platform-power.py',
             HERE/'test-uefi-power.py', HERE/'memory_evidence.py', Path(shutil.which('qemu-system-x86_64'))]
    receipt['tools'] = {p.name:sha(p) for p in tools}
    sources = inventory(HERE.parent)
    receipt['image_sha256'] = sha(args.image)
    tree, control = BUILD['build'](out, sources, False, boot_menu=args.boot_menu)
    receipt['control'] = control
    compact(tree/'hobbyos.img')
    original = BUILD['payloads'](args.image, out/'production-payload', control)
    for role in ('restart', 'shutdown'):
        folder = out/('return-'+role)
        folder.mkdir()
        image, build = derivative(folder, tree, control, sources, role)
        modified = BUILD['payloads'](image, folder/'payload', build)
        check({k for k in original if original[k] != modified[k]} == {'kernel.elf'},
              'unexpected FAT payload change')
        opts = argparse.Namespace(image=image, output=folder, firmware=args.firmware,
                                  smp=4, baseline=False)
        fixture = ReturnFixture(build, role)
        # Only the two terminal ACPI records extend the shared replay
        # grammar. All QMP, boot, framing and USB ownership checks remain.
        namespace = POWER['replay'].__globals__
        previous = namespace['power_proof']
        try:
            namespace['power_proof'] = power_proof
            row = POWER['collect'](opts, role, fixture)
        finally:
            namespace['power_proof'] = previous
        check(sha(image) == build['hashes']['hobbyos.img'] == row['inputs']['disk.img'] and
              len(fixture.attributes) == len(row['boots']), 'wrong image or missing readback')
        probe = fixture.channel.read_bytes()
        check(probe == fixture.expected, 'wrong or repeated EFI reset type '+repr(probe))
        compact(folder/role/'disk.img')
        receipt['rows'].append(dict(efi_type=probe[0], witness=sha(fixture.channel),
                                    build=build, attributes=fixture.attributes, **row))
    first, last = receipt['rows']
    check(first['uuid'] != last['uuid'] and first['image_source'] != last['image_source'] and
          inventory(HERE.parent) == sources and sha(args.image) == receipt['image_sha256'] and
          receipt['tools'] == {p.name:sha(p) for p in tools}, 'guest identity or input drift')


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
    receipt = dict(rows=[], smp=4, hardware=False, synthetic_firmware_return=True)
    try:
        run(args, receipt)
    except Exception as exc:
        receipt.update(status='REFUSED', error=str(exc))
        save(args.output/'refusal.json', receipt)
        raise
    receipt['status'] = 'PASS_FIRMWARE_RETURN'
    save(args.output/'receipt.json', receipt)
    print(receipt['status'], sha(args.output/'receipt.json'))


if __name__ == '__main__':
    main()
