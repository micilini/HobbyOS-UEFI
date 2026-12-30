#!/usr/bin/env python3
"""Exercise the serial HPET sibling diagnostic with actual C and hosted clocks."""
from pathlib import Path
import os
import resource
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CORE = ROOT / 'kernel/src/core'
FLAGS = ['-std=gnu11','-Wall','-Wextra','-Werror','-O2','-g','-pthread',
         '-fno-pie','-no-pie','-fno-omit-frame-pointer','-ffunction-sections',
         '-fdata-sections','-Wl,--gc-sections','-I'+str(CORE)]
DEFINES = ['HOBBYOS_IRQ_LATENCY','HOBBYOS_SELFTEST','HOBBYOS_IRQ_SMT_DIAGNOSTIC',
           'HOBBYOS_IRQ_ENTRY_DIAGNOSTIC','HOBBYOS_SERIAL_PROOF_DIAGNOSTIC',
           'HOBBYOS_IRQ_LOCAL_TSC_ORDER','IRQ_LATENCY_HOSTED_CONTROLLER',
           'IRQ_LATENCY_HOSTED_CLOCK']
SOURCES = ['scripts/irq-sibling-writer-host.c','kernel/src/smp/cpu_topology.c',
           'kernel/src/smp/cpu_topology_decode.c', *['kernel/src/core/'+f for f in
           ('irq_latency_interior.c','irq_latency_record.c','switch.S','irq_latency_scope.c',
            'irq_latency_component.c','irq_latency_time.c')]]
FIXTURE = 'scripts/irq-sibling-host.c'
EXPECTED = 'PASS hosted sibling telemetry, 24 slots, 16 cores, 2 endpoints, 4 interior polls, 7 probes\n'


def main():
    resource.setrlimit(resource.RLIMIT_CORE,(0,0))
    for guarded in (False, True):
      with tempfile.TemporaryDirectory(prefix='irq-sibling-') as work:
        out = Path(work)
        exe = out/'test'
        flags = ['gcc',*FLAGS,*['-D'+s+'=1' for s in DEFINES],'-DHOBBYOS_IRQ_LATENCY_DETAILS=0']
        if guarded: flags.append('-DHOBBYOS_IRQ_SMT_GUARD=1')
        print('guarded',guarded,flush=True)
        def run(extra, sources, refusal=None):
            subprocess.run([*flags,*extra,FIXTURE,*sources,'-o',str(exe)],cwd=ROOT,check=True)
            p = subprocess.run([str(exe)],cwd=out,timeout=15,text=True,capture_output=True,
                env={**os.environ, 'ASAN_OPTIONS':'detect_leaks=1:abort_on_error=1',
                     'UBSAN_OPTIONS':'halt_on_error=1'})
            if refusal:
                if p.returncode != -6 or 'Assertion' not in p.stderr or refusal not in p.stderr:
                    raise AssertionError((refusal,p.returncode,p.stdout,p.stderr))
            elif p.returncode or p.stdout != EXPECTED or p.stderr:
                raise AssertionError((p.returncode,p.stdout,p.stderr))

        for mode in ('normal','undefined','address'):
            extra = [] if mode=='normal' else ['-fsanitize='+mode,'-fno-sanitize-recover=all']
            run(extra, SOURCES)
            print(mode, EXPECTED.strip())

        # A compile error is never a successful negative control.
        objects=[]
        for i,src in enumerate(SOURCES):
            obj = str(out/f'{i}.o')
            subprocess.run([*flags,'-c',src,'-o',obj],cwd=ROOT,check=True)
            objects.append(obj)
        original = (CORE/'irq_latency_sibling.c').read_text()
        mutant = out/'sibling.c'
        for name,old,new,expect in [
            ('wrong peer', 'uint32_t peer = g_slots[cpu].sibling;\n    return peer',
             'uint32_t peer = cpu ^ 1;\n    return peer', 'prepare_machine'),
            ('generation', 'cpu.generation != summary->generation ||', '', 'reject_bad_states'),
            ('absent peer', 'if (a->sibling == UINT32_MAX) continue;',
             'if (a->sibling == UINT32_MAX) return;', 'prepare_machine'),
            ('overflow', 'prev <= UINT64_MAX - 4', 'prev != UINT64_MAX', 'reject_bad_states'),
            ('migration', 'cpu == ticket.cpu && switches == ticket.switches',
             'switches == ticket.switches', 'reject_bad_states'),
            ('switch', 'cpu == ticket.cpu && switches == ticket.switches',
             'cpu == ticket.cpu', 'reject_bad_states'),
            ('boundary', 'ticket.tag = prev + kind;', 'ticket.tag = prev + 1;', 'concurrent_probes'),
        ]:
            if guarded and name in ('overflow','boundary'): continue
            if original.count(old)!=1: raise ValueError(name)
            mutant.write_text(original.replace(old,new))
            run([f'-DSIBLING_SOURCE="{mutant}"'], objects, expect)
            print('refused',name)
        if guarded:
            for name,old,new in [
                ('IF clear', '!irq_is_enabled() || __atomic_load_n', 'false || __atomic_load_n'),
                ('wait bound', 'attempt < SIBLING_WAIT_LIMIT', 'attempt < 0u'),
                ('reservation series', 'reservation.series == g_series &&', ''),
                ('reservation overflow', 'prev > UINT64_MAX - 4 ||', ''),
                ('asymmetric peer', 'g_slots[peer].sibling != cpu', 'g_slots[peer].sibling == UINT32_MAX'),
                ('release identity', 'switches == reservation.switches &&', ''),
                ('invalid series', 'return ok && !__atomic_load_n(&g_invalid, __ATOMIC_ACQUIRE);', 'return ok;'),
                ('damaged reservation', '__ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {\n            ++s->reservations;',
                 '__ATOMIC_SEQ_CST, __ATOMIC_RELAXED) || true) {\n            ++s->reservations;'),
            ]:
                if old not in original: raise ValueError(name)
                mutant.write_text(original.replace(old,new))
                # A zero-bound mutation uses one iteration, so -Werror still
                # checks a compiled executable and the forced schedule rejects it.
                if name=='wait bound': mutant.write_text(original.replace(old,'attempt < 1u'))
                run([f'-DSIBLING_SOURCE="{mutant}"'],objects,
                    'guarded_probes' if name=='wait bound' else 'guarded_refusals')
                print('refused',name)


if __name__=='__main__':
    main()
