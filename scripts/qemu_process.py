#!/usr/bin/env python3
"""Join a live guest to the exact launcher, firmware and binary."""
import json
import os
from pathlib import Path
import select
import shutil
import signal
import sys
import time

import memory_evidence as E


def identify(path):
    path = Path(path)
    before = path.stat()
    digest = E.sha(path)
    after = path.stat()
    E.require((before.st_dev, before.st_ino, before.st_size, before.st_mtime_ns) ==
              (after.st_dev, after.st_ino, after.st_size, after.st_mtime_ns), 'QEMU_PROCESS_INPUT_CHANGED')
    return dict(path=str(path.resolve()), sha256=digest, bytes=after.st_size,
                device=after.st_dev, inode=after.st_ino)


def before_launch(image):
    """Record the raw disk while its single writer has not started yet."""
    entry = identify(image)
    return dict(method='prelaunch', image=entry, hz=os.sysconf('SC_CLK_TCK'),
                boottime_ns=time.clock_gettime_ns(time.CLOCK_BOOTTIME))


def native_drive(image, kernel, argv, start, process):
    """Bind the writable drive to its initial bytes and the live open file."""
    path = Path(image).resolve(strict=True)
    info = path.stat()
    E.require(argv.count('-drive') == 1, 'QEMU_NATIVE_DRIVE_COUNT')
    argument = argv[argv.index('-drive')+1]
    raw, _, flags = argument.partition(',')
    E.require(raw.startswith('file=') and flags == 'format=raw,cache=writeback' and
              Path(raw[5:]).resolve() == path, 'QEMU_NATIVE_IMAGE_PATH')
    if '-pidfile' in argv:
        proof = json.loads(os.environ['TIMER_NATIVE_DISK'])
        initial = proof['image']
        E.require(proof['method'] == 'prelaunch' and
                  proof['hz'] == os.sysconf('SC_CLK_TCK') and proof['boottime_ns'] > 0 and
                  proof['boottime_ns'] * proof['hz'] // 10**9 <= start,
                  'QEMU_NATIVE_DISK_TIME')
    else:
        # The foreground runners already sparse-copy, byte-check and record
        # the disk and ELF in launch.json before calling Popen.
        launch_file = path.with_name('launch.json')
        launch = json.loads(launch_file.read_bytes())
        source = identify(launch.get('image_source') or launch['image'])
        E.require(path.name == 'working.img' and launch['command'] == argv and
                  launch['image_sha256'] == source['sha256'] and source['bytes'] == info.st_size and
                  not path.samefile(source['path']) and Path(kernel).samefile(launch['elf']) and
                  launch['elf_sha256'] == E.sha(kernel), 'QEMU_NATIVE_COPY_INPUT')
        initial = dict(path=str(path), device=info.st_dev, inode=info.st_ino,
                       bytes=info.st_size, sha256=source['sha256'])
        proof = dict(method='foreground-copy', source=source, launch_sha256=E.sha(launch_file),
                     image=initial)
    E.require((initial['path'], initial['device'], initial['inode'], initial['bytes']) ==
              (str(path), info.st_dev, info.st_ino, info.st_size), 'QEMU_NATIVE_DISK_IDENTITY')
    for fd in (process/'fd').iterdir():
        try:
            current = fd.stat()
        except FileNotFoundError:
            continue
        if os.path.samestat(current, info) and current.st_size == info.st_size:
            return dict(proof, fd=int(fd.name), device=current.st_dev, inode=current.st_ino,
                        bound_ns=time.monotonic_ns())
    raise ValueError('QEMU_NATIVE_OPEN_DRIVE')


def recheck_drive(drive, process, image):
    """Check the original descriptor and path again, allowing guest writes."""
    fd = process/'fd'/str(drive['fd'])
    current = fd.stat()
    E.require(os.path.samestat(current, Path(image).stat()) and
              current.st_dev == drive['device'] == drive['image']['device'] and
              current.st_ino == drive['inode'] == drive['image']['inode'] and
              current.st_size == drive['image']['bytes'], 'QEMU_OPEN_DRIVE_LIFETIME')
    return time.monotonic_ns()


def observe(folder, pidfile, image, kernel, argv, *, native=None):
    folder = Path(folder)
    E.require(folder.is_absolute() and folder.resolve() == folder and
              folder.is_relative_to(E.ROOT/'backups') and folder.is_dir(), 'QEMU_PROCESS_FOLDER')
    if native:
        launch = json.loads(native.read_text())
        pid = launch['pid']
        argv = launch['qemu_argv']
    else:
        pid = int(Path(pidfile).read_text())
    process = Path('/proc')/str(pid)
    stamp = time.monotonic_ns()
    stat = (process/'stat').read_text()
    start = int(stat.rsplit(')', 1)[1].split()[19])
    binary = identify(process/'exe')
    installed = shutil.which(argv[0])
    actual = list(map(os.fsdecode, (process/'cmdline').read_bytes().split(b'\0')[:-1]))
    E.require(actual == argv and installed and Path(installed).samefile(process/'exe'),
              'QEMU_PROCESS_INVOCATION')
    firmware = []
    for key, value in zip(actual, actual[1:]):
        if key == '-bios':
            firmware.append(identify(value))
        if key == '-drive' and 'if=pflash,' in value:
            firmware.append(identify(value.split('file=', 1)[1].split(',')[0]))
    E.require(firmware and (native or argv[argv.index('-pidfile')+1] == pidfile),
              'QEMU_PROCESS_BOOT_INPUT')
    drive = launch['drive'] if native else native_drive(image, kernel, argv, start, process)
    entry = dict(schema=1, pid=pid, start_ticks=start, stat=stat, observed_ns=stamp,
                 host_boot=Path('/proc/sys/kernel/random/boot_id').read_text().strip(),
                 binary=binary, argv=actual, firmware=firmware, kernel=identify(kernel),
                 image=drive['image'], drive=drive, cwd=os.getcwd())
    entry['tracer_pid'] = int((process/'status').read_text().split('TracerPid:')[1].split()[0])
    names = (b'LD_PRELOAD=', b'LD_AUDIT=', b'LD_LIBRARY_PATH=', b'QEMU_MODULE_DIR=', b'QEMU_AUDIO_DRV=')
    entry['overrides'] = sorted(item.split(b'=', 1)[0].decode() for item in
        (process/'environ').read_bytes().split(b'\0') if item.startswith(names))
    path = os.environ.get('QEMU_LAUNCH_RECEIPT')
    if native:
        E.require(drive['bound_ns'] < launch['started_ns'], 'QEMU_NATIVE_DRIVE_LIFETIME')
        E.require(not path and Path('/usr/bin/qemu-system-x86_64').samefile(process/'exe') and
                  start == int(launch['process_start_ticks']) and
                  entry['kernel']['sha256'] == launch['kernel_sha256'] and
                  entry['image']['sha256'] == launch['image_sha256'] and
                  launch['started_ns'] < stamp, 'QEMU_NATIVE_PROCESS_RECEIPT')
        entry.update(native_path=str(native), native_sha256=E.sha(native))
    elif path:
        launch = json.loads(Path(path).read_text())
        E.require(launch['image'] == dict(path=drive['image']['path'], size=drive['image']['bytes'],
                                          sha256=drive['image']['sha256']), 'QEMU_PRELAUNCH_IMAGE')
        E.require(launch['argv'] == actual and
                  [r['sha256'] for r in launch['firmware']] == [r['sha256'] for r in firmware] and
                  launch['elf']['sha256'] == entry['kernel']['sha256'], 'QEMU_PROCESS_RECEIPT')
        entry.update(launch_sha256=E.sha(path), launch_path=path,
                     **{k: launch[k] for k in ('launch_id', 'vm_id', 'boot_id', 'candidate_id') if k in launch})
    entry['drive_rechecked_ns'] = recheck_drive(drive, process, image)
    E.require(start == int((process/'stat').read_text().rsplit(')', 1)[1].split()[19]) and
              (process/'exe').samefile(binary['path']), 'QEMU_PROCESS_LIFETIME')
    with (folder/f'{stamp}-{pid}-{start}.json').open('x') as output:
        json.dump(entry, output, sort_keys=True)
        output.write('\n')


def stop(pid, pidfile, monitor):
    """Revalidate the owned daemon and keep its identity through exit."""
    import qemu_hmp
    fd = os.pidfd_open(pid)
    try:
        events = select.poll()
        events.register(fd, select.POLLIN)
        process = Path('/proc') / str(pid)
        args = (process / 'cmdline').read_bytes().split(b'\0')[:-1]
        for key, expected in ((b'-pidfile', pidfile),
                              (b'-monitor', f'unix:{monitor},server=on,wait=off')):
            E.require(args.count(key) == 1 and args[args.index(key)+1] == os.fsencode(expected),
                      'QEMU_STOP_INVOCATION')
        ticks = int((process / 'stat').read_text().rsplit(')', 1)[1].split()[19])
        E.require(int(Path(pidfile).read_text()) == pid and not events.poll(0), 'QEMU_STOP_LIFETIME')
        method = 'HMP'
        try:
            qemu_hmp.command(monitor, 'quit', expect=False)
        except (OSError, RuntimeError) as error:
            print(f'HMP quit failed with {error}', file=sys.stderr)
        if not events.poll(3000):
            for action in (signal.SIGTERM, signal.SIGKILL):
                method = action.name
                try:
                    signal.pidfd_send_signal(fd, action)
                except ProcessLookupError:
                    pass
                if events.poll(2000):
                    break
        E.require(any(bits & select.POLLIN for _, bits in events.poll(0)), 'QEMU_STOP_TIMEOUT')
        print(f'QEMU_EXIT pid={pid} start_ticks={ticks} via={method} observed_ns={time.monotonic_ns()}')
    finally:
        os.close(fd)


if __name__ == '__main__':
    if len(sys.argv) == 3 and sys.argv[1] == '--native-drive':
        print(json.dumps(before_launch(sys.argv[2])))
    elif len(sys.argv) == 5 and sys.argv[1] == '--stop':
        stop(int(sys.argv[2]), sys.argv[3], sys.argv[4])
    else:
        observe(*sys.argv[1:5], sys.argv[5:])
