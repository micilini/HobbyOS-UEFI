"""Exact reuse of accepted hosted lock progress, with current guest tests separate.

No worker runs here. Both active preprocessing and executable sections must
match the accepted component; the original current-host timeout is preserved.
"""
import argparse
import copy
import hashlib
import json
from pathlib import Path
import shlex
import shutil
import stat
import subprocess
import tempfile

import memory_evidence as E
import ticket_release_dependency as X

BASE = '0797bbbf1232528d6265d37a1150e81ede463afe'
BASE_BUILD = '92b4900f619f7ed2b01d56d0a16c4c6e4eb89a783e1ca07c741f36873cc4751e'
REFERENCE = 'efffd9cbf76116b5650e4acc24b69e2f5390de24f4ccb87a8aad9f37cfd59cab'
FAILED_ATTEMPT = 'regression-attempts/20261018T225914.323736Z-lock-progress'
UNITS = ('scripts/lock-progress-host.c', 'kernel/src/core/spinlock.c',
         'scripts/per-cpu-host-boundary.c', 'kernel/src/core/preempt.c')
FLAGS = ('-std=gnu11', '-O2', '-g', '-Wall', '-Wextra', '-Werror',
         '-DHOBBYOS_SELFTEST=1', '-DHOBBYOS_PREEMPT_HOST_TEST=1', '-pthread')
PROFILES = {'normal': (), 'ubsan': ('-fsanitize=undefined', '-fno-sanitize-recover=all')}


def read(path):
    E.require(Path(path).is_file(), 'LOCK_HOST_INPUT_MISSING: ' + Path(path).name)
    return json.loads(Path(path).read_text())


def reference(directory):
    value = read(directory / 'reference.json')
    E.require(E.identity(value) == REFERENCE and value['base'] == BASE and
              value['baseline_build'] == BASE_BUILD, 'LOCK_HOST_REFERENCE_IDENTITY')
    for name, row in value['inputs'].items():
        path = directory / str(E.safe(name))
        E.require(path.is_file() and not path.is_symlink() and
                  path.stat().st_size == row['bytes'] and E.sha(path) == row['sha256'] and
                  stat.S_IMODE(path.stat().st_mode) == row['mode'],
                  'LOCK_HOST_REFERENCE_INPUT: ' + name)
    source = directory / 'source'
    E.require(sorted(p.relative_to(source).as_posix() for p in source.rglob('*') if p.is_file()) ==
              sorted(value['source']), 'LOCK_HOST_SOURCE_CLOSURE')
    for name, digest in value['source'].items():
        path = source / str(E.safe(name))
        raw = subprocess.check_output(['git', '-C', str(E.ROOT), 'show', BASE + ':' + name])
        E.require(E.sha(path) == digest == hashlib.sha256(raw).hexdigest(),
                  'LOCK_HOST_SOURCE_PROVENANCE: ' + name)
    accepted = directory / 'accepted'
    result = read(accepted / 'result.json')
    command = read(accepted / 'command-0.json')
    E.require(result['status'] == 'PASS' and result['key'] == 'lock-progress' and
              result['build_input_sha256'] == command['build_input_sha256'] == BASE_BUILD and
              command['argv'] == ['scripts/test-lock-progress.sh', 'all'] and
              command['exit_status'] == 0, 'LOCK_HOST_ACCEPTED_SCOPE')
    import per_cpu_evidence as V
    native = V.module('verify-lock-progress')
    for profile in PROFILES:
        area = accepted / 'evidence/host' / profile
        E.require((area / 'exit-code.txt').read_text() == '0\n' and
                  (area / 'compile.exit-code.txt').read_text() == '0\n' and
                  native.HOST_RE.fullmatch((area / 'run.log').read_text().strip()),
                  'LOCK_HOST_NATIVE_PREDICATE: ' + profile)
    return value


def original_timeout(campaign):
    path = campaign / FAILED_ATTEMPT
    result = read(path / 'result.json');command = read(path / 'command-0.json')
    worker = path / 'evidence/host/normal'
    E.require(result['status'] == 'FAIL' and result['key'] == 'lock-progress' and
              command['exit_status'] == 124 and command['argv'] == ['scripts/test-lock-progress.sh', 'all'] and
              result['build_input_sha256'] == command['build_input_sha256'] == E.identity(E.manifest()) and
              (worker / 'exit-code.txt').read_text() == '124\n' and
              (worker / 'compile.exit-code.txt').read_text() == '0\n' and
              (worker / 'run.log').read_bytes() == b'' and
              not (path / 'evidence/runtime').exists(), 'LOCK_HOST_ORIGINAL_TIMEOUT')
    producer = path / 'evidence/source/scripts/test-lock-progress.sh'
    E.require(producer.read_text().count('timeout 30 "$binary"') == 2,
              'LOCK_HOST_ORIGINAL_DEADLINE')
    names = ('result.json', 'started.json', 'command-0.json', 'command-0.stdout.log',
             'evidence/host/normal/lock-progress-host', 'evidence/host/normal/run.log',
             'evidence/host/normal/exit-code.txt', 'evidence/source/scripts/test-lock-progress.sh')
    return {'path': FAILED_ATTEMPT, 'inputs': {n: E.sha(path / n) for n in names},
            'exit': 124, 'deadline_seconds': 30, 'new_guest_boots_in_failed_attempt': 0,
            'cause': 'Not attributed; byte-identical accepted executable. No new-host progress PASS is claimed.'}


def compute(directory, current=E.ROOT):
    value = reference(directory);source = directory / 'source'
    proof = [];dependencies = set()
    with tempfile.TemporaryDirectory(prefix='lock-progress-compatibility-') as temporary:
        for profile, extra in PROFILES.items():
            flags = [*FLAGS, *extra];units = []
            for name in UNITS:
                before = subprocess.check_output(['gcc', *flags, '-E', '-P', name], cwd=source)
                after = subprocess.check_output(['gcc', *flags, '-E', '-P', name], cwd=current)
                E.require(before == after, 'LOCK_HOST_ACTIVE_INPUT_CHANGED: ' + name)
                text = subprocess.check_output(['gcc', *flags, '-MM', '-MT', 'unit', name],
                                               cwd=current, text=True)
                names = sorted({(current / n).resolve().relative_to(current).as_posix()
                    for n in shlex.split(text.split(':', 1)[1].replace('\\\n', ' '))})
                dependencies.update(names)
                units.append({'path': name, 'sha256': hashlib.sha256(after).hexdigest(),
                              'bytes': len(after), 'dependencies': names})
            binary = Path(temporary) / profile
            compiled = subprocess.run(['gcc', *flags, *UNITS, '-o', str(binary)],
                cwd=current, capture_output=True, timeout=180)
            E.require(compiled.returncode == 0, 'LOCK_HOST_COMPATIBILITY_COMPILE')
            retained = directory / 'accepted/evidence/host' / profile / 'lock-progress-host'
            sections = X.allocated(binary)
            E.require(sections == X.allocated(retained),
                      'LOCK_HOST_EXECUTABLE_CHANGED: ' + profile)
            proof.append({'profile': profile, 'flags': flags, 'units': units,
                          'retained_sha256': E.sha(retained), 'allocated_sections': sections})
    E.require(dependencies == set(value['source']), 'LOCK_HOST_DEPENDENCY_SET_CHANGED')
    return {'roles': proof, 'dependencies': sorted(dependencies),
            'new_worker_executions': 0, 'new_vm_boots': 0, 'affinity_writes': 0}


def adopt(origin, evidence):
    E.require(__import__('tsc_current').enabled(), 'LOCK_HOST_CURRENT_CONTRACT')
    E.require(not (evidence / 'host').exists() and not (evidence / 'host-reference').exists(),
              'LOCK_HOST_OUTPUT_EXISTS')
    proof = compute(origin);failure = original_timeout(evidence.parents[2])
    E.require(failure['inputs']['evidence/host/normal/lock-progress-host'] ==
              proof['roles'][0]['retained_sha256'], 'LOCK_HOST_TIMEOUT_BINARY_CHANGED')
    shutil.copytree(origin, evidence / 'host-reference', copy_function=shutil.copy2)
    shutil.copytree(origin / 'accepted/evidence/host', evidence / 'host', copy_function=shutil.copy2)
    value = {'schema': 1, 'status': 'PASS_EXACT_HOST_COMPONENT_REUSE', 'reference_sha256': REFERENCE,
        'current_build': E.identity(E.manifest()), 'proof': proof, 'original_timeout': failure,
        'authority': 'Two retained accepted hosted executions; current preprocessing and executable equivalence. Current guest/build/production roles are collected separately. No timeout or host cause is rewritten.'}
    value['controls'] = controls(origin, evidence.parents[2], value)
    E.write(evidence / 'host-reuse.json', value)
    return verify(evidence)


def _verify_receipt(evidence):
    E.require(__import__('tsc_current').enabled(), 'LOCK_HOST_CURRENT_CONTRACT')
    value = read(evidence / 'host-reuse.json');origin = evidence / 'host-reference'
    E.require(value['schema'] == 1 and value['status'] == 'PASS_EXACT_HOST_COMPONENT_REUSE' and
              value['reference_sha256'] == REFERENCE and
              value['current_build'] == E.identity(E.manifest()), 'LOCK_HOST_REUSE_IDENTITY')
    E.require(value['proof'] == compute(origin) and
              value['original_timeout'] == original_timeout(evidence.parents[2]), 'LOCK_HOST_REUSE_REPLAY')
    retained = origin / 'accepted/evidence/host'
    expected = {p.relative_to(retained).as_posix(): E.sha(p) for p in retained.rglob('*') if p.is_file()}
    actual = {p.relative_to(evidence / 'host').as_posix(): E.sha(p)
              for p in (evidence / 'host').rglob('*') if p.is_file()}
    E.require(actual == expected, 'LOCK_HOST_COPIED_RECORD_CHANGED')
    return value


def controls(origin, campaign, valid):
    """Change actual consumed inputs; never execute another hosted worker."""
    rows = []

    def reject(name, reason, action):
        try:
            action()
        except (ValueError, RuntimeError) as error:
            E.require(str(error).startswith(reason), 'LOCK_HOST_NEGATIVE_REASON: ' + name + ': ' + str(error))
            rows.append({'name': name, 'expected': reason, 'observed': reason})
        else:
            raise ValueError('LOCK_HOST_NEGATIVE_ACCEPTED: ' + name)

    with tempfile.TemporaryDirectory(prefix='lock-progress-negative-') as temporary:
        root = Path(temporary)
        copied = root / 'reference'
        shutil.copytree(origin, copied, copy_function=shutil.copy2)

        def altered(path, change, action):
            raw = path.read_bytes()
            try:
                path.write_bytes(change(raw))
                action()
            finally:
                path.write_bytes(raw)

        reject('changed-host-record', 'LOCK_HOST_REFERENCE_INPUT:', lambda: altered(
            copied / 'accepted/evidence/host/normal/run.log', lambda raw: raw.replace(b'160000', b'160001'),
            lambda: reference(copied)))
        reject('changed-host-executable', 'LOCK_HOST_REFERENCE_INPUT:', lambda: altered(
            copied / 'accepted/evidence/host/normal/lock-progress-host', lambda raw: raw[:-1] + bytes([raw[-1] ^ 1]),
            lambda: reference(copied)))
        reject('changed-base-source', 'LOCK_HOST_SOURCE_PROVENANCE:', lambda: altered(
            copied / 'source/kernel/src/core/preempt.h', lambda raw: raw + b'\n/* altered */\n',
            lambda: reference(copied)))
        missing = copied / 'source/kernel/src/core/preempt.h'
        raw = missing.read_bytes();mode = stat.S_IMODE(missing.stat().st_mode)
        missing.unlink()
        try:
            reject('missing-source-dependency', 'LOCK_HOST_SOURCE_CLOSURE', lambda: reference(copied))
        finally:
            missing.write_bytes(raw);missing.chmod(mode)
        current = root / 'current'
        for name in read(origin / 'reference.json')['source']:
            target = current / name;target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(E.ROOT / name, target)
        path = current / 'kernel/src/core/spinlock.c'
        raw = path.read_bytes()
        E.require(b'__atomic_store_n(&lock->locked, 1, __ATOMIC_RELAXED);' in raw,
                  'LOCK_HOST_MUTATION_ANCHOR')
        path.write_bytes(raw.replace(b'__atomic_store_n(&lock->locked, 1, __ATOMIC_RELAXED);',
                                    b'__atomic_store_n(&lock->locked, 0, __ATOMIC_RELAXED);', 1))
        reject('active-current-source-changed', 'LOCK_HOST_ACTIVE_INPUT_CHANGED:', lambda: compute(origin, current))

        fake_campaign = root / 'campaign'
        failed = fake_campaign / FAILED_ATTEMPT
        shutil.copytree(campaign / FAILED_ATTEMPT, failed, copy_function=shutil.copy2)
        evidence = fake_campaign / 'regression-attempts/compatibility/evidence'
        evidence.mkdir(parents=True)
        shutil.copytree(origin, evidence / 'host-reference', copy_function=shutil.copy2)
        shutil.copytree(origin / 'accepted/evidence/host', evidence / 'host', copy_function=shutil.copy2)
        E.write(evidence / 'host-reuse.json', valid)
        _verify_receipt(evidence)
        changed = copy.deepcopy(valid);changed['proof']['new_worker_executions'] = 2
        (evidence / 'host-reuse.json').write_bytes(E.canonical(changed))
        reject('reuse-promoted-to-new-execution', 'LOCK_HOST_REUSE_REPLAY', lambda: _verify_receipt(evidence))
        (evidence / 'host-reuse.json').unlink()
        reject('missing-reuse-receipt', 'LOCK_HOST_INPUT_MISSING:', lambda: _verify_receipt(evidence))
        E.write(evidence / 'host-reuse.json', valid)
        reject('copied-host-record-changed', 'LOCK_HOST_COPIED_RECORD_CHANGED', lambda: altered(
            evidence / 'host/normal/run.log', lambda raw: raw + b'changed\n', lambda: _verify_receipt(evidence)))
        reject('original-timeout-hidden', 'LOCK_HOST_ORIGINAL_TIMEOUT', lambda: altered(
            failed / 'evidence/host/normal/exit-code.txt', lambda raw: b'0\n', lambda: original_timeout(fake_campaign)))
    return {'positive': 'Exact preprocessing, executable sections and original records',
            'negative_count': len(rows), 'negatives': rows, 'new_worker_executions': 0,
            'new_vm_boots': 0, 'affinity_writes': 0}


def verify(evidence):
    value = _verify_receipt(evidence)
    E.require(value['controls'] == controls(evidence / 'host-reference', evidence.parents[2], value),
              'LOCK_HOST_CONTROL_REPLAY')
    return value


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('mode', choices=('adopt', 'verify'));p.add_argument('--evidence', type=Path, required=True)
    p.add_argument('--reference', type=Path)
    args = p.parse_args()
    if args.mode == 'adopt':
        E.require(args.reference is not None, 'LOCK_HOST_REFERENCE_REQUIRED')
        value = adopt(args.reference.resolve(), args.evidence.resolve())
    else:
        value = verify(args.evidence.resolve())
    print(json.dumps({'status': value['status'], 'retained_host_executions': 2,
                      'new_worker_executions': 0, 'new_vm_boots': 0}))


if __name__ == '__main__':
    main()
