#!/usr/bin/env python3
"""Hosted driver lifecycle matrix with real atomics, pthreads and a forced stale compare."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import resource
import signal
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
SOURCE = 'kernel/src/drivers/driver_lifecycle.c'
HEADER = 'kernel/src/drivers/driver_lifecycle.h'
HOST = 'scripts/driver-lifecycle-host.c'
STACK = 'scripts/check-stack-usage.py'
MODES = {'normal': [], 'ubsan': ['-fsanitize=undefined', '-fno-sanitize-recover=all'],
         'asan': ['-fsanitize=address', '-fno-omit-frame-pointer']}
EXPECTED = {
    'guards': 'guards states=8 independent_instances=2 preempted_control=1 repeat_remove=1',
    'deadlines': 'deadlines exclusive=1 waiting=1 starting=1 stopping=1 clock_wrap_refused=1',
    'proofs': 'proof combinations=512 accepted=1 refused=511 restart_after_confirmation=512',
    'injections': 'injections stages=32 starting=16 ready=16 cleanup=32',
    'capacity': 'capacity irq=32767 work=32767 wrap_refused=1',
    'race': 'race threads=8 rounds=256 before=85 concurrent=86 after=85',
    'controls': 'control threads=8 unique_transitions=4 idempotent=1',
    'snapshots': 'snapshot generations=4096 coherent=1',
    'aba': 'stale_compare old=1 new=2 rejected=1',
}


def sha(data):
    return hashlib.sha256(data).hexdigest()


def save(path, record):
    path.write_text(json.dumps(record, sort_keys=True, indent=2) + '\n')


def check(ok, detail):
    if not ok:
        raise ValueError(detail)


def mutants():
    # Each changed implementation must compile and reach its specific C oracle.
    for field in ('irq_masked', 'irq_drained', 'workers_drained', 'controller_halted',
                  'bus_master_off', 'dma_released', 'dma_quarantined'):
        test = ('!' if field == 'dma_quarantined' else '')+'proof->'+field
        yield 'omit-'+field, test, 'true', 'proofs'
    yield 'omit-irq-count', 's->proof.irq_drained = false;', 's->proof.irq_drained = true;', 'proofs'
    yield 'omit-work-count', 's->proof.workers_drained = false;', 's->proof.workers_drained = true;', 'proofs'
    yield 'admit-expired', 'if (!deadline || now < deadline)', 'if (!deadline || now <= deadline)', 'deadlines'
    yield 'wrap', 's->generation < DRIVER_GENERATION_LIMIT', 's->generation <= DRIVER_GENERATION_LIMIT', 'capacity'
    yield 'irq-at-start', '!(mode == GATE_MODE(GATE_START) && kind == DRIVER_ACTIVITY_WORK)', \
        'mode != GATE_MODE(GATE_START)', 'guards'
    yield 'ignore-pins', 'return read_gate(life) ==', 'return (read_gate(life) & ~GATE_PINS) ==', 'guards'
    yield 'repeat-remove', 's->state == DRIVER_STOPPED || s->state == DRIVER_REMOVED', \
        's->state == DRIVER_STOPPED', 'guards'
    yield 'stale-retry', 'if ((gate >> 32) != generation ||', \
        'if ((!i && (gate >> 32) != generation) ||', 'aba'


def run(out):
    env = dict(PATH='/usr/bin:/bin', HOME=str(out), TMPDIR=str(out), LC_ALL='C',
               ASAN_OPTIONS='detect_leaks=1:abort_on_error=1', UBSAN_OPTIONS='halt_on_error=1')
    inputs = {p:sha((ROOT/p).read_bytes()) for p in
              (SOURCE, HEADER, HOST, STACK, 'scripts/test-driver-lifecycle.py')}
    commands = []

    def call(tag, command, reject=False):
        proc = subprocess.run(command, cwd=out, env=env, timeout=40, capture_output=True)
        (out/(tag+'.stdout')).write_bytes(proc.stdout)
        (out/(tag+'.stderr')).write_bytes(proc.stderr)
        commands.append(dict(tag=tag, argv=[str(a).replace(str(ROOT), '$TREE') for a in command],
                             exit=proc.returncode, reject=reject,
                             stdout=sha(proc.stdout), stderr=sha(proc.stderr)))
        if reject:
            check(proc.returncode == -signal.SIGABRT and b'driver-lifecycle-host.c:' in proc.stderr
                  and b'Assertion' in proc.stderr and not proc.stdout,
                  f'{tag} did not trigger the C oracle, exit={proc.returncode}')
        else:
            check(not proc.returncode and not proc.stderr,
                  f'{tag} exit={proc.returncode} '+proc.stderr[:300].decode(errors='replace'))
        return proc.stdout.decode('utf-8')

    try:
        compiler = call('gcc', ['gcc', '--version']).splitlines()[0]
        flags = ['gcc','-std=gnu11','-Wall','-Wextra','-Werror','-O2','-fno-pie',
                 '-fno-omit-frame-pointer','-ffile-prefix-map='+str(ROOT)+'=TREE']
        (out/'stack').mkdir()
        obj = 'stack/lifecycle.o'
        call('kernel', [*flags,'-ffreestanding','-mno-red-zone','-mgeneral-regs-only','-mcmodel=kernel',
                        '-fno-pic','-fno-strict-aliasing','-fno-stack-protector','-fno-delete-null-pointer-checks',
                        '-Wundef','-Wmissing-prototypes','-Wvla','-Wframe-larger-than=2048','-fstack-usage',
                        '-c',ROOT/SOURCE,'-o',obj])
        call('stack-check', ['python3','-IB',ROOT/STACK,'--root','stack','--limit','2048','--report','stack.txt'])
        usage = (out/'stack/lifecycle.su').read_text().splitlines()
        check(usage and all(line.endswith('\tstatic') for line in usage), 'nonstatic frame')
        largest = max(int(line.split('\t')[1]) for line in usage)
        check(not call('undefined',['nm','-u',obj]), 'unexpected external runtime dependency')
        asm = call('assembly',['objdump','-d','--no-show-raw-insn',obj])
        for name in ('driver_activity_enter', 'driver_activity_leave'):
            section = asm.split('<'+name+'>:\n',1)[1].split('\n\n',1)[0]
            check('lock ' in section and not re.search(r'\b(callq?|pause|hlt|cli|sti|in|out)\b',section),
                  name+' IRQ path must be self-contained')
        interpose = ['-DLIFECYCLE_INTERPOSE','-include',ROOT/HOST]
        executed = []
        for mode, extra in MODES.items():
            common = [*flags,*extra,'-g','-pthread']
            call(mode+'-host', [*common,'-c',ROOT/HOST,'-o',mode+'-host.o'])
            for hooks in (False, True):
                target = mode+('-forced' if hooks else '')
                call(target+'-build', [*common,*(interpose if hooks else []),'-c',ROOT/SOURCE,'-o',target+'.o'])
                call(target+'-link', [*common,'-no-pie',mode+'-host.o',target+'.o','-o',target])
                for case, expected in EXPECTED.items():
                    if hooks != (case == 'aba'):
                        continue
                    tag = mode+'-'+case
                    text = call(tag,['./'+target,case])
                    check(text=='PASS '+expected+'\n',tag+' output mismatch')
                    executed.append(tag)
        original = (ROOT/SOURCE).read_text()
        rejected = {}
        for key, before, after, case in mutants():
            check(original.count(before)==1, key+' mutation anchor')
            target='mutant-'+key
            path=out/(target+'.c')
            path.write_text(original.replace(before,after))
            call(target+'-build', [*flags,'-I',(ROOT/SOURCE).parent,
                                   *(interpose if case=='aba' else []),'-c',path.name,'-o',target+'.o'])
            call(target+'-link', [*flags,'-pthread','-no-pie','normal-host.o',target+'.o','-o',target])
            call(target,['./'+target,case],reject=True)
            rejected[key] = dict(case=case, source_sha256=sha(path.read_bytes()))
        check(all(sha((ROOT/path).read_bytes())==digest for path,digest in inputs.items()),'source drift')
    finally:
        save(out/'commands.json',commands)
    result=dict(status='PASS_DRIVER_LIFECYCLE',compiler=compiler,inputs=inputs,modes=MODES,
                executions=len(executed),executed=executed,oracles=EXPECTED,mutants=rejected,
                stack_max_bytes=largest,hardware=False,commands_sha256=sha((out/'commands.json').read_bytes()))
    save(out/'result.json',result)
    print(result['status'],'executions',len(executed),'mutants_refused',len(rejected),'stack_max_bytes',largest)


def main():
    parser=argparse.ArgumentParser(description=__doc__,allow_abbrev=False)
    parser.add_argument('--output',required=True,type=Path,help='new output directory')
    out=parser.parse_args().output.resolve()
    os.umask(0o077)
    resource.setrlimit(resource.RLIMIT_CORE,(0,0))
    out.mkdir(parents=True,exist_ok=False)
    try:
        run(out)
    except Exception as exc:
        save(out/'refusal.json',dict(status='REFUSED',error=str(exc)))
        print('REFUSED',exc,file=sys.stderr)
        return 1
    return 0


if __name__=='__main__':
    sys.exit(main())
