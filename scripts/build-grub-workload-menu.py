#!/usr/bin/env python3
"""Assemble five independently bound role directories and standalone GRUB.

Only regular files in a new output directory are written. Installation on the
identified physical FAT is a separate backed-up transaction.
"""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
from grub_menu_config import embedded_config, serial_config, uart_profile

ROLES = {'c3': 'C3 - referencia adaptada', 'current': 'HobbyOS atual',
         'prebalance': 'Referencia antes do balanceamento',
         'postbalance': 'Referencia depois do balanceamento', 'production': 'Producao'}
PAYLOADS = ['kernel.elf', 'EFI/BOOT/BOOTX64.EFI', 'EFI/fonts/zap-light16.psf',
            'EFI/images/logo.bmp', 'startup.nsh']


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def build(args):
    roles = json.loads(args.roles.read_text())
    assert set(roles) == set(ROLES), 'Five explicit, distinct role labels required'
    physical_uart = uart_profile(json.loads(args.physical_uart.read_text()))
    assert physical_uart['kind'] == 'pci-io', 'Physical menu requires the identified PCI UART'
    virtual_uart = dict(kind='isa-io', port=0x3f8)
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    stage = out / 'payload'
    (stage / 'HobbyOS/roles').mkdir(parents=True)
    bindings = {}
    for role in ROLES:
        source = Path(roles[role]['source']).resolve(strict=True)
        receipt_path = Path(roles[role]['receipt']).resolve(strict=True)
        receipt = json.loads(receipt_path.read_text())
        expected_status = 'PASS_CANONICAL_PRODUCTION_BUILD_AND_STACK' if role == 'production' else 'PASS_CANONICAL_BUILD_AND_STACK'
        assert receipt['status'] == expected_status
        assert 'BOOT_MENU=1' in receipt['flags'], 'EFI must support a separate role directory'
        if role != 'production':
            assert 'SERIAL_WORKLOAD_REBOOT=1' in receipt['flags']
        for name in ['kernel.elf', 'BOOTX64.EFI', 'hobbyos.img']:
            assert sha(source / name) == receipt['artifacts'][name]['sha256'], (role, name)
        dest = stage / 'HobbyOS/roles' / role
        dest.mkdir()
        for path in PAYLOADS:
            target = dest / path
            target.parent.mkdir(parents=True, exist_ok=True)
            subprocess.run(['mcopy', '-i', str(source / 'hobbyos.img'), '::/' + path, str(target)], check=True)
        assert sha(dest / 'kernel.elf') == sha(source / 'kernel.elf')
        assert sha(dest / 'EFI/BOOT/BOOTX64.EFI') == sha(source / 'BOOTX64.EFI')
        bindings[role] = dict(source_id=receipt['source_id'], receipt_sha256=sha(receipt_path),
            artifacts=receipt['artifacts'], flags=receipt['flags'],
            payloads={p: dict(bytes=(dest/p).stat().st_size, sha256=sha(dest/p)) for p in PAYLOADS})
    # EFI firmware may mirror its text console onto the very same UART.
    # Use a GOP graphics terminal plus one explicit serial terminal instead.
    font = stage / 'HobbyOS/grub-font.pf2'
    shutil.copy2('/usr/share/grub/unicode.pf2', font)
    identity_inputs = dict(roles=bindings, generator_sha256=sha(Path(__file__)),
                          config_generator_sha256=sha(Path(__file__).with_name('grub_menu_config.py')),
                          font_sha256=sha(font), terminal_profile='firmware-volume-pci-io-gfxterm-serial-v2',
                          physical_uart=physical_uart, virtual_uart=virtual_uart)
    identity = hashlib.sha256(json.dumps(identity_inputs, sort_keys=True).encode()).hexdigest()
    marker = 'menu-' + identity[:16] + '.id'
    (stage / 'HobbyOS' / marker).write_text(identity + '\n')
    # Same GRUB EFI and role payloads; hardware-specific UART initialization is
    # in the identified external profile. No PCI addresses are assigned.
    (stage / 'HobbyOS/serial.cfg').write_text(serial_config(physical_uart))
    (out / 'serial-qemu.cfg').write_text(serial_config(virtual_uart))
    embedded = out / 'embedded.cfg'
    embedded.write_text(embedded_config(identity))
    lines = ['set timeout=-1', 'set default=0', 'set pager=0', 'set lang=C',
             'function hobbyos_temperature {',
             '  if rdmsr 0x1a2 -v hobbyos_tj; then',
             '    if rdmsr 0x1b1 -v hobbyos_ts; then',
             '      echo HOBBYOS_GRUB_TEMP $1 $hobbyos_tj $hobbyos_ts',
             '    fi', '  fi', '}']
    for role, label in ROLES.items():
        lines += [f'function hobbyos_{role} {{',
            '  set root=$hobbyos_disk',
            f'  echo HOBBYOS_GRUB_BOOT $1 {role} {bindings[role]["source_id"]}',
            f'  if chainloader ($hobbyos_disk)/HobbyOS/roles/{role}/EFI/BOOT/BOOTX64.EFI; then',
            '    boot', '  fi', '}',
            f"menuentry '{label}' --id {role} {{", f'  hobbyos_{role} local', '}']
    (stage / 'HobbyOS/grub.cfg').write_text('\n'.join(lines) + '\n')
    efi = stage / 'EFI/BOOT/BOOTX64.EFI'
    efi.parent.mkdir(parents=True)
    modules = 'part_msdos part_gpt fat normal chain configfile serial terminal echo reboot halt rdmsr test sleep efi_gop gfxterm font regexp setpci'
    argv = ['grub-mkstandalone', '-O', 'x86_64-efi', '-o', str(efi), '--modules=' + modules,
            '--install-modules=' + modules, '--locales=', '--fonts=',
            'boot/grub/grub.cfg=' + str(embedded)]
    with (out / 'grub-build.out').open('xb') as log, (out / 'grub-build.err').open('xb') as err:
        result = subprocess.run(argv, stdout=log, stderr=err)
    assert result.returncode == 0, (out / 'grub-build.err').read_text()
    image = out / 'physical.img'
    # The root payload is retained as a recoverable single-image set. GRUB
    # entries use only their own read-only directories; boot never swaps files.
    shutil.copy2(Path(roles['current']['source']) / 'hobbyos.img', image)
    subprocess.run(['mcopy', '-s', '-i', str(image), str(stage / 'HobbyOS'), '::/'], check=True)
    subprocess.run(['mcopy', '-o', '-i', str(image), str(efi), '::/EFI/BOOT/BOOTX64.EFI'], check=True)
    virtual = out / 'qemu.img'
    shutil.copy2(image, virtual)
    subprocess.run(['mcopy', '-o', '-i', str(virtual), str(out/'serial-qemu.cfg'), '::/HobbyOS/serial.cfg'], check=True)
    # The legacy image's start-zero MBR partition extends beyond its 64 MiB
    # FAT container. Model a larger device, as on the SanDisk, so firmware must
    # hand off its partition filesystem instead of masking a whole-disk bug.
    assert virtual.stat().st_size < 128 * 1024**2
    with virtual.open('r+b') as stream:
        stream.truncate(128 * 1024**2)
    files = {str(p.relative_to(stage)): dict(bytes=p.stat().st_size, sha256=sha(p))
             for p in sorted(stage.rglob('*')) if p.is_file()}
    result = dict(status='BUILT_NOT_YET_GUEST_VALIDATED', identity=identity, identity_inputs=identity_inputs, roles=bindings,
        files=files, grub_argv=argv, grub_version=subprocess.check_output(['grub-mkstandalone', '--version'], text=True).strip(),
        images={p.name:dict(bytes=p.stat().st_size,sha256=sha(p)) for p in [image,virtual]},
        virtual_difference=dict(path='HobbyOS/serial.cfg', physical_uart=physical_uart,
            virtual_uart=virtual_uart, disk_bytes=virtual.stat().st_size,
            partition_table_unchanged=True, reason='Model device larger than FAT and MBR partition'),
        physical_writes=0, production_runtime_rx=False)
    (out / 'receipt.json').write_text(json.dumps(result, indent=2)+'\n')
    print(json.dumps(dict(status=result['status'], identity=identity, roles=list(bindings), physical_writes=0)))


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--roles', type=Path, required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--physical-uart', type=Path, required=True)
    build(p.parse_args())
