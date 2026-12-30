#!/usr/bin/env python3
"""Causal source-inventory controls; these are not C or guest executions."""
import json
from pathlib import Path
import tempfile
import memory_evidence as E
import per_cpu_evidence as V


def controls():
    host=V.module('request-telemetry-host')
    names=('kernel/src/smp/cpu_request.c','kernel/src/memory/kernel_tlb.c',
           'kernel/src/smp/cpu_request_state.c','kernel/src/core/clock.c')
    baseline=host.static(E.ROOT)
    E.require(baseline['safety_clock_sites']==4 and
              baseline['laboratory_safety_clock_sites']==1 and
              baseline['clock_inventory_schema']==2,'request current inventory control')
    source=(E.ROOT/names[0]).read_text()
    prefix='\n#ifdef HOBBYOS_SELFTEST\n/* Only the paired diagnostic requests wait here.'
    start=source.index(prefix);end=source.index('\n#endif',start)+len('\n#endif')
    block=source[start:end]
    mutations=[
        ('missing-laboratory-guard',prefix,prefix.replace('#ifdef HOBBYOS_SELFTEST','#if 1'),
         'request laboratory clock guard'),
        ('unchecked-laboratory-clock','bool valid = clock_monotonic_read_ns(&now);',
         'bool valid = (now=1,true);','request laboratory clock protocol'),
        ('removed-laboratory-deadline','now < *previous || now >= deadline ||',
         'now < *previous ||','request laboratory clock protocol'),
        ('removed-laboratory-regression','!valid || !now || now < *previous ||',
         '!valid || !now ||','request laboratory clock protocol'),
        ('removed-laboratory-stall','*stalled >= REQUEST_STALLED_SAMPLE_LIMIT',
         'false','request laboratory clock protocol'),
        ('restarted-laboratory-deadline','bool valid = clock_monotonic_read_ns(&now);',
         'bool valid = clock_monotonic_read_ns(&now); deadline = now + CPU_REQUEST_DEADLINE_NS;',
         'request laboratory clock protocol'),
        ('missing-common-clock','clock_monotonic_read_ns(&started)',
         '(started=1,true)','request safety clock inventory'),
        ('extended-common-deadline','started + CPU_REQUEST_DEADLINE_NS;',
         'started + CPU_REQUEST_DEADLINE_NS * 2;',
         'request safety decision changed: uint64_t deadline = started + CPU_REQUEST_DEADLINE_NS;'),
        ('duplicated-laboratory-block',block,block+block,'request laboratory clock guard')]
    rejected=[]
    with tempfile.TemporaryDirectory(prefix='request-clock-inventory-') as temporary:
        root=Path(temporary)
        for name in names:
            path=root/name;path.parent.mkdir(parents=True,exist_ok=True)
            path.write_bytes((E.ROOT/name).read_bytes())
        target=root/names[0]
        E.require(host.static(root)==baseline,'request inventory exact positive')
        trials=[]
        for name,before,after,reason in mutations:
            E.require(source.count(before)==1,'request inventory mutation anchor: '+name)
            trials.append((name,source.replace(before,after,1),reason))
        trials.extend([
            ('extra-common-clock',source+'\nstatic bool extra_clock_read(void) { '
             'uint64_t value=0; return clock_monotonic_read_ns(&value); }\n',
             'request safety clock inventory'),
            ('extra-pair-call',source+'\n#ifdef HOBBYOS_SELFTEST\n'
             'static void extra_pair_call(cpu_request_pair_t *pair) { '
             'uint64_t previous=1; uint32_t stalled=0; '
             '(void)pair_wait_ready(pair,1,0,2,&previous,&stalled); }\n#endif\n',
             'request laboratory clock protocol')])
        for name,changed,reason in trials:
            target.write_text(changed)
            try:host.static(root)
            except ValueError as error:
                E.require(str(error)==reason,'request inventory wrong refusal: '+name)
                rejected.append(dict(name=name,reason=str(error)))
            else:raise ValueError('request inventory accepted mutation: '+name)
            target.write_text(source)
            E.require(host.static(root)==baseline,'request inventory control leaked mutation')
    return dict(schema=1,status='PASS',positive=baseline,negative_controls=rejected,
        source_sha256=E.sha(E.ROOT/names[0]),
        verifier_sha256=E.sha(E.ROOT/'scripts/request-telemetry-host.py'),
        controls_sha256=E.sha(Path(__file__)),guest_boots=0,c_executions=0)


if __name__=='__main__':print(json.dumps(controls(),sort_keys=True))
