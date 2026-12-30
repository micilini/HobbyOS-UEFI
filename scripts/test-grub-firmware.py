#!/usr/bin/env python3
"""Execute the generated PCI UART initializer in real GRUB under QEMU.

EFI-only controls, not HobbyOS workload or physical acceptance. The synthetic
PCI function is a QEMU pci-serial with prog_if=0, outside GRUB autodetection.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import socket
import subprocess
import time
import uuid

from grub_menu_config import serial_config
from qemu_hmp import command

MODULES = 'part_msdos part_gpt fat normal configfile serial terminal echo test regexp setpci sleep'
SELECTOR = '-s 00:06.0 -d 1b36:0002'


def save(path, value):
    with path.open('x') as stream:
        json.dump(value, stream, indent=2)
        stream.write('\n')


def sha(path):
    digest = hashlib.sha256()
    with path.open('rb') as stream:
        while data := stream.read(1024 * 1024):
            digest.update(data)
    return digest.hexdigest()


def boot(base, image, name, config, success=False):
    out = base / name
    out.mkdir()
    (out / 'grub.cfg').write_text(config)
    efi = out / 'BOOTX64.EFI'
    build = ['grub-mkstandalone', '-O', 'x86_64-efi', '-o', str(efi),
             '--modules=' + MODULES, '--install-modules=' + MODULES,
             '--locales=', '--fonts=', 'boot/grub/grub.cfg=' + str(out / 'grub.cfg')]
    with (out / 'build.out').open('xb') as a, (out / 'build.err').open('xb') as b:
        subprocess.run(build, stdout=a, stderr=b, check=True)
    disk = out / 'disk.img'
    shutil.copyfile(image, disk)
    subprocess.run(['mcopy', '-o', '-i', str(disk), str(efi), '::/EFI/BOOT/BOOTX64.EFI'], check=True)
    with disk.open('r+b') as stream:
        stream.truncate(128 * 1024**2)
    var = out / 'OVMF_VARS.fd'
    shutil.copyfile('/usr/share/OVMF/OVMF_VARS_4M.fd', var)
    short = Path('/tmp') / ('hobbyos-grub-pci-' + uuid.uuid4().hex[:10])
    short.symlink_to(out)
    argv = ['qemu-system-x86_64', '-machine', 'q35', '-accel', 'tcg', '-smp', '1', '-m', '256M',
            '-drive', 'if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd',
            '-drive', 'if=pflash,format=raw,file=' + str(var),
            '-drive', 'format=raw,file=' + str(disk), '-net', 'none', '-display', 'none',
            '-serial', 'file:' + str(out / 'legacy.log'),
            '-chardev', 'socket,id=pcitest,path=' + str(short / 'pci.sock') + ',server=on,wait=off',
            '-device', 'pci-serial,addr=06.0,prog_if=0,chardev=pcitest',
            '-monitor', 'unix:' + str(short / 'hmp.sock') + ',server=on,wait=off',
            '-debugcon', 'file:' + str(out / 'debugcon.log'), '-global', 'isa-debugcon.iobase=0x402',
            '-D', str(out / 'trace.log'), '-S']
    save(out / 'plan.json', dict(argv=argv, build=build, efi_sha256=sha(efi), image_sha256=sha(disk),
        config_sha256=sha(out / 'grub.cfg'), tester_sha256=sha(Path(__file__)),
        generator_sha256=sha(Path(__file__).with_name('grub_menu_config.py')),
        role='EFI_ONLY_PCI_UART_CONTROL', kernel_requests=0, physical_credit=False))
    child = client = None
    rx = bytearray()
    tx = b'echo HOBBYOS_PCI_REPLY $hobbyos_uart_id\r'
    sent = False
    failure = None
    try:
        with (out / 'qemu.out').open('xb') as a, (out / 'qemu.err').open('xb') as b:
            child = subprocess.Popen(argv, stdout=a, stderr=b)
        deadline = time.monotonic() + 60
        while not (short / 'hmp.sock').is_socket() or not (short / 'pci.sock').is_socket():
            assert child.poll() is None and time.monotonic() < deadline, 'QEMU startup'
            time.sleep(.02)
        client = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        client.connect(str(short / 'pci.sock'))
        client.settimeout(.03)
        command(str(short / 'hmp.sock'), 'cont')
        while True:
            assert child.poll() is None and time.monotonic() < deadline, 'GRUB control deadline'
            try:
                part = client.recv(4096)
                assert part, 'PCI socket closed'
                rx.extend(part)
            except socket.timeout:
                pass
            legacy = (out / 'legacy.log').read_bytes()
            if not success and re.search(rb'HOBBYOS_TEST_END[^\r\n]*[\r\n]', legacy):
                break
            if success and not sent and b'grub>' in rx:
                client.sendall(tx)
                sent = True
            if success and b'HOBBYOS_PCI_REPLY pci-control-033\n' in bytes(rx).replace(b'\r', b''):
                break
        return legacy, bytes(rx)
    except BaseException as error:
        failure = repr(error)
        raise
    finally:
        if child is not None and child.poll() is None:
            try:
                command(str(short / 'hmp.sock'), 'quit', expect=False)
                child.wait(timeout=10)
            except (OSError, RuntimeError, subprocess.TimeoutExpired):
                child.terminate()
                child.wait(timeout=10)
        if client is not None:
            client.close()
        if short.is_symlink():
            short.unlink()
        (out / 'pci-rx.bin').write_bytes(rx)
        (out / 'pci-tx.bin').write_bytes(tx if sent else b'')
        save(out / 'exit.json', dict(failure=failure, qemu_exit=child.returncode if child else None,
                                    pci_bytes=len(rx), input_sent=sent))


def run(args):
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    for p in Path('/proc').glob('[0-9]*'):
        try:
            exe = (p / 'cmdline').read_bytes().split(b'\0')[0]
        except (FileNotFoundError, PermissionError, ProcessLookupError):
            continue
        assert not Path(os.fsdecode(exe)).name.startswith('qemu-system-'), 'Another guest active'
    prefix = ('serial --port=0x3f8 --speed=115200 --rtscts=off\n'
              'terminal_input serial\nterminal_output serial\nset pager=0\n')
    query = (f'setpci {SELECTOR} -v probe_bar BASE_ADDRESS_0\n'
             f'setpci {SELECTOR} -v probe_command COMMAND\n'
             'echo HOBBYOS_TEST_END $probe_bar $probe_command\n')
    legacy, _ = boot(out, args.base_image, 'discovery', prefix + query)
    match = re.search(rb'HOBBYOS_TEST_END ([0-9a-f]+) ([0-9a-f]+)\n', legacy.replace(b'\r', b''))
    assert match, 'PCI function not discovered'
    bar = int(match[1], 16)
    profile = dict(kind='pci-io', port=bar & ~3, bdf='00:06.0', vendor=0x1b36, device=2,
                   bar=0, bar_value=bar, bar_bytes=8, class_device=0x0700, prog_if=0)
    save(out / 'discovered-profile.json', profile)
    results = []
    for name in ['disabled-io', 'disabled-io-preserve-command', 'wrong-device', 'wrong-bar', 'wrong-progif', 'missing-enable-mutant']:
        case = dict(profile)
        if name == 'wrong-device':
            case['device'] = 3
        if name == 'wrong-bar':
            case['bar_value'] += 8
            case['port'] += 8
        if name == 'wrong-progif':
            case['prog_if'] = 2
        function = serial_config(case)
        if name == 'missing-enable-mutant':
            statement = f'setpci {SELECTOR} COMMAND=1:1'
            assert function.count(statement) == 1
            function = function.replace(statement, 'test 1 = 1')
        success = name.startswith('disabled-io')
        initial = '400:403' if name == 'disabled-io-preserve-command' else '0:1'
        setup = (f'setpci {SELECTOR} COMMAND={initial}\n'
                 f'setpci {SELECTOR} -v test_before COMMAND\n')
        finish = f'''if hobbyos_serial_start; then
  set test_result=accepted
else
  set test_result=refused
fi
setpci {SELECTOR} -v test_after COMMAND
echo HOBBYOS_TEST_END $test_result $test_before $test_after
if test "$test_result" = accepted; then
  terminal_input serial
  terminal_output serial
  set hobbyos_uart_id=pci-control-033
  echo HOBBYOS_PCI_READY
fi
'''
        legacy, rx = boot(out, args.base_image, name, prefix + setup + function + finish, success)
        # GRUB switches the active serial terminal when selecting the PCI port;
        # its result therefore moves from the legacy UART to the PCI UART.
        match = re.search(rb'HOBBYOS_TEST_END (accepted|refused) ([0-9a-f]+) ([0-9a-f]+)\n',
                          (legacy + rx).replace(b'\r', b''))
        assert match, name
        before, after = int(match[2], 16), int(match[3], 16)
        assert before & 1 == 0
        if success:
            assert match[1] == b'accepted' and after == before | 1
            assert b'HOBBYOS_PCI_READY' in rx and b'HOBBYOS_PCI_REPLY pci-control-033\n' in rx.replace(b'\r', b'')
        else:
            assert match[1] == b'refused' and before == after and not rx
        results.append(dict(case=name, command_before=before, command_after=after,
                            accepted=success, pci_input_output=success))
        print('GRUB_PCI_CONTROL_PASS', name, flush=True)
    save(out / 'receipt.json', dict(status='PASS_ACTUAL_GRUB_PCI_UART_CONTROLS', cases=results,
        profile=profile, physical_credit=False, kernel_requests=0, retained_mutant=True))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--base-image', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    run(parser.parse_args())
