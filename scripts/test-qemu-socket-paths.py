#!/usr/bin/env python3
"""Exercise the real launch boundary without starting QEMU or changing host state."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import socket
import subprocess
import tempfile


GUARD = '''  socket_paths=(hmp "$sock" qmp "$qmpsock" gdb "$gdbsock")
  [[ -z ${QEMU_SERIAL_SOCKET:-} ]] || socket_paths+=(serial "$QEMU_SERIAL_SOCKET")
  python3 -B scripts/qemu-socket-paths.py "${socket_paths[@]}"
'''


def sha(data):
    return hashlib.sha256(data).hexdigest()


def launch_case(root, launcher, helper, name, overrides, rejected=None, action='start'):
    case = root/name
    (case/'scripts').mkdir(parents=True)
    (case/'scripts/qemu-agent.sh').write_text(launcher)
    (case/'scripts/qemu-socket-paths.py').write_text(helper)
    stub = case/'scripts/check-deps.sh'
    stub.write_text('#!/usr/bin/env bash\nprintf reached > dependency-reached\nexit 97\n')
    stub.chmod(0o755)
    environment = {key: value for key, value in os.environ.items()
                   if not key.startswith('QEMU_')}
    environment['QEMU_RUNTIME'] = 'short-runtime'
    environment.update(overrides)
    result = subprocess.run(['bash', 'scripts/qemu-agent.sh', action], cwd=case,
                            env=environment, capture_output=True, text=True, timeout=10)
    reached = (case/'dependency-reached').exists()
    if action != 'start':
        assert result.returncode == 2 and 'unknown action: fixture-action' in result.stderr
        assert not reached and '[QEMU][SOCKET_PATH]' not in result.stderr
    elif rejected:
        assert result.returncode == 2 and not reached, (name, result.returncode, result.stderr)
        prefix = '[QEMU][SOCKET_PATH] '
        assert result.stderr.startswith(prefix), (name, result.stderr)
        fields = json.loads(result.stderr[len(prefix):])
        assert fields == dict(reason='AF_UNIX_PATH_CAPACITY', role=rejected,
                              bytes=108, maximum=107), (name, fields)
        assert not (case/'backups').exists(), name
    else:
        assert result.returncode == 97 and reached and not result.stderr, (name, result.stderr)
    return dict(name=name, exit_status=result.returncode, dependency_reached=reached,
                stdout_sha256=sha(result.stdout.encode()), stderr=result.stderr)


def suite(root, launcher, helper):
    cases = [
        ('relative-107', {'QEMU_RUNTIME': 'r'*98}, None),
        ('relative-108', {'QEMU_RUNTIME': 'r'*99}, 'hmp'),
        ('gdb-107', {'QEMU_GDB_SOCKET': 'g'*107}, None),
        ('gdb-108', {'QEMU_GDB_SOCKET': 'g'*108}, 'gdb'),
        ('serial-107', {'QEMU_SERIAL_SOCKET': 's'*107}, None),
        ('serial-108', {'QEMU_SERIAL_SOCKET': 's'*108}, 'serial'),
        ('utf8-107', {'QEMU_GDB_SOCKET': '\u00e1'*53+'x'}, None),
        ('utf8-108', {'QEMU_GDB_SOCKET': '\u00e1'*54}, 'gdb'),
    ]
    rows = [launch_case(root, launcher, helper, name, overrides, rejected)
            for name, overrides, rejected in cases]
    rows.append(launch_case(root, launcher, helper, 'other-action',
                            {'QEMU_RUNTIME': 'r'*99}, action='fixture-action'))
    # HMP and QMP share the same filename length in the launcher. Exercise
    # the second endpoint directly to prove the helper does not inspect only HMP.
    case = root/'qmp-direct'
    case.mkdir()
    script = case/'helper.py'
    script.write_text(helper)
    result = subprocess.run(['python3', '-B', str(script), 'hmp', 'short', 'qmp', 'q'*108],
                            capture_output=True, text=True, timeout=10)
    assert result.returncode == 2
    fields = json.loads(result.stderr.removeprefix('[QEMU][SOCKET_PATH] '))
    assert fields == dict(reason='AF_UNIX_PATH_CAPACITY', role='qmp', bytes=108, maximum=107)
    rows.append(dict(name='qmp-direct', exit_status=2, stderr=result.stderr))
    return rows


def syscall_boundary(root):
    prefix = str(root) + '/'
    assert len(os.fsencode(prefix)) < 107
    accepted = prefix + 's'*(107-len(os.fsencode(prefix)))
    rejected = accepted+'s'
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as stream:
        stream.bind(accepted)
    Path(accepted).unlink()
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as stream:
        try:
            stream.bind(rejected)
        except OSError as error:
            assert 'AF_UNIX path too long' in str(error), str(error)
            rejection = str(error)
        else:
            raise AssertionError('108-byte pathname unexpectedly accepted')
    return dict(accepted_bytes=107, rejected_bytes=108, rejection=rejection)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source-root', type=Path, default=Path(__file__).resolve().parents[1])
    parser.add_argument('--evidence', type=Path, required=True)
    args = parser.parse_args()
    args.evidence.mkdir(parents=True, exist_ok=False)
    launcher = (args.source_root/'scripts/qemu-agent.sh').read_text()
    helper = (args.source_root/'scripts/qemu-socket-paths.py').read_text()
    assert launcher.count(GUARD) == 1
    compile(helper, 'qemu-socket-paths.py', 'exec')
    subprocess.run(['bash', '-n', str(args.source_root/'scripts/qemu-agent.sh')], check=True)
    with tempfile.TemporaryDirectory(prefix='qemu-socket-host-') as temporary:
        root = Path(temporary)
        positive = suite(root/'positive', launcher, helper)
        syscall = syscall_boundary(root)
        variants = {
            'omit-preflight': (launcher.replace(GUARD, ''), helper),
            'accept-108': (launcher, helper.replace('length > MAX_PATH_BYTES:',
                                                  'length > MAX_PATH_BYTES + 1:')),
            'reject-107': (launcher, helper.replace('length > MAX_PATH_BYTES:',
                                                   'length >= MAX_PATH_BYTES:')),
            'count-characters': (launcher, helper.replace('len(os.fsencode(path))', 'len(path)')),
            'resolve-relative': (launcher, helper.replace('os.fsencode(path)',
                                                          'os.fsencode(os.path.abspath(path))')),
            'ignore-qmp': (launcher, helper.replace('for role, path in paths:',
                                                    "for role, path in paths:\n        if role == 'qmp': continue")),
        }
        negatives = []
        for name, (changed_launcher, changed_helper) in variants.items():
            assert (changed_launcher, changed_helper) != (launcher, helper)
            compile(changed_helper, name, 'exec')
            try:
                suite(root/name, changed_launcher, changed_helper)
            except AssertionError as error:
                negatives.append(dict(name=name, reason=str(error)))
            else:
                raise AssertionError('Causal mutant survived: '+name)
    value = dict(schema=1, status='PASS', source={
        'scripts/qemu-agent.sh': sha(launcher.encode()),
        'scripts/qemu-socket-paths.py': sha(helper.encode()),
        'scripts/test-qemu-socket-paths.py': sha(Path(__file__).read_bytes())},
        launch_controls=positive, syscall_boundary=syscall, causal_mutants=negatives,
        guest_boots=0, authority='Actual launcher through its first dependency; no QEMU execution.')
    (args.evidence/'result.json').write_text(json.dumps(value, sort_keys=True, indent=2)+'\n')
    print(json.dumps(dict(status='PASS', launch_controls=len(positive),
                         causal_mutants=len(negatives), guest_boots=0)))


if __name__ == '__main__':
    main()
