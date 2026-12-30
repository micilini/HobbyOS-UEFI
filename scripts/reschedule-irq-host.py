#!/usr/bin/env python3
"""Real external dispatcher and journal, including a nested hardware callback."""
import argparse
import json
from pathlib import Path
import signal

import per_cpu_evidence as V

DISPATCH = 'kernel/src/core/interrupts.c'
JOURNAL = 'kernel/src/core/interrupt_context.c'
SOURCES = ('scripts/reschedule-irq-host.c', DISPATCH, JOURNAL, 'kernel/src/core/reschedule_ipi.c')


def producer():
    native=V.module('task-state-locks-host')
    native.MARKERS['dispatcher']='RESCHEDULE_IRQ_HOST PASS'
    event='timer_clockevent_on_lapic_tick(slot, now_ns);'
    cases=[
        ('bsp-only-event',DISPATCH,event,'if (slot == smp_bsp_cpu_slot()) '+event,
         'ap_event_and_eoi_before_preemption'),
        ('foreign-event-owner',DISPATCH,event,'timer_clockevent_on_lapic_tick(smp_bsp_cpu_slot(), now_ns);',
         'local_event_requires_interrupted_ap'),
        ('changed-event-sample',DISPATCH,event,'timer_clockevent_on_lapic_tick(slot, now_ns + 1);',
         'local_event_requires_original_sample'),
        ('duplicate-local-event',DISPATCH,event,event+'\n    '+event,
         'local_event_must_not_repeat'),
        ('duplicate-dedicated-eoi',DISPATCH,'scheduler_reschedule_irq_receive();\n        lapic_eoi();',
         'scheduler_reschedule_irq_receive();\n        lapic_eoi();\n        lapic_eoi();',
         'nested_ipi_exits_through_real_outer_device'),
        ('omit-handler-reception',DISPATCH,'        scheduler_reschedule_irq_receive();',
         '        (void)vector;', 'inner_ipi_preserves_request_through_maintenance'),
        ('forge-saved-if',DISPATCH,'scheduler_preempt_reschedule_irq(vector, interrupted_flags);',
         'scheduler_preempt_reschedule_irq(vector, interrupted_flags | 512u);','original_interrupted_flags_at_safe_boundary'),
        ('omit-outer-device',DISPATCH,'if (scheduler_reschedule_irq_pending()) {',
         'if (vector == INT_VECTOR_RESCHEDULE && scheduler_reschedule_irq_pending()) {',
         'nested_ipi_exits_through_real_outer_device'),
        ('reusable-epilogue',JOURNAL,'__atomic_exchange_n(&journal->preempt_epilogue, 0,\n                               __ATOMIC_ACQ_REL)',
         '__atomic_load_n(&journal->preempt_epilogue, __ATOMIC_ACQUIRE)', 'outermost_single_use_epilogue'),
        ('acknowledge-spurious',DISPATCH,'irq_stats_record(INT_VECTOR_SPURIOUS);',
         'irq_stats_record(INT_VECTOR_SPURIOUS); lapic_eoi();', 'unrecognized_and_spurious_vectors_remain_distinct')]
    native.MUTANTS=[(name, path, old, new, 'dispatcher', (), -signal.SIGABRT, predicate)
                    for name,path,old,new,predicate in cases]

    def inputs():
        paths=set(SOURCES) | {'scripts/reschedule-irq-host.py','scripts/task-state-locks-host.py','scripts/per_cpu_evidence.py'}
        for base in ('kernel','shared'):
            paths.update(p.relative_to(native.ROOT).as_posix() for p in (native.ROOT/base).rglob('*.h'))
        return {path:native.sha(native.ROOT/path) for path in sorted(paths)}

    def compile_arguments(target, mode, binary, mutation=None, source_root=native.ROOT):
        assert target=='dispatcher'
        units=[str(mutation[1]) if mutation and mutation[0]==name else name for name in SOURCES]
        return ['gcc','-std=gnu11','-O2','-g','-Wall','-Wextra','-Werror',
                '-ffunction-sections','-fdata-sections','-mgeneral-regs-only','-mno-red-zone','-no-pie',
                '-DHOBBYOS_LOCK_VALIDATOR=1','-DHOBBYOS_SELFTEST=1','-DHOBBYOS_DEBUG_ASSERT=1',
                '-iquote',str(Path(source_root)/'kernel/src/core'),*native.MODES[mode],
                *units,'-Wl,--gc-sections','-o',str(binary)]

    def population():
        rows=[]
        for mode in native.MODES:
            rows.append(('dispatcher-'+mode,'dispatcher',mode,(),0,None,None))
            rows.extend((name+'-'+mode,target,mode,args,status,predicate,(path,name+'.c'))
                        for name,path,_,_,target,args,status,predicate in native.MUTANTS)
        return rows

    native.inputs=inputs
    native.compile_arguments=compile_arguments
    native.population=population
    return native


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode',choices=('run','verify'))
    parser.add_argument('--evidence',type=Path,required=True)
    args=parser.parse_args()
    test=producer()
    if args.mode=='run':
        test.run(args.evidence)
    print(json.dumps(test.verify(args.evidence),sort_keys=True))
