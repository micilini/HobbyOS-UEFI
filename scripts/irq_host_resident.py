"""Probe-local KVM attribution with an explicit uninterrupted host residency.

The guest scalar offset is supplied only after separate configuration proof.
Every CPU's complete raw KVM stream is scanned. Numerical matches on different
CPUs remain ambiguous; cross-CPU clock synchronization is never assumed.
"""
from collections import defaultdict
from irq_host_local_correlation import MASK, union
from irq_host_trace_events import require


class Windows:
    def __init__(self, probes, tids, offset):
        self.probes = probes
        self.tids = tids
        self.offset = offset
        self.previous = {}
        self.windows = defaultdict(list)
        self.gaps = defaultdict(list)
        self.activity = defaultdict(set)

    def observe(self, event):
        tid, cpu = event['pid'], event['cpu']
        require(tid in self.tids, 'UNKNOWN_KVM_THREAD')
        require(event['vcpu'] == self.tids[tid], 'KVM_APIC_BINDING')
        require(event['kind'] in ('kvm_entry','kvm_exit'), 'UNEXPECTED_KVM_WINDOW_EVENT')
        self.activity[tid].add(cpu)
        previous = self.previous.get((tid,cpu))
        self.previous[tid,cpu] = event
        if previous is None or previous['kind'] == event['kind']:
            return  # A migrated or gated edge is never itself an interval.
        lo = (previous['tsc'] + self.offset) & MASK
        hi = (event['tsc'] + self.offset) & MASK
        require(lo < hi, 'LOCAL_KVM_COUNTER_WRAP_OR_ORDER')
        relevant = [p for p in self.probes if p['tid'] == tid]
        if event['kind'] == 'kvm_exit':
            if 'FAILED_VMENTRY' in event['reason']:
                return
            if any(lo <= p[key] <= hi for p in relevant for key in
                   ('outer_begin','inner_begin','inner_end','outer_end')):
                self.windows[tid].append({'cpu':cpu,'guest_begin':lo,'guest_end':hi,
                                         'entry':previous,'exit':event})
        elif any(max(lo,p[a]) < min(hi,p[b]) for p in relevant for a,b in
                 (('outer_begin','inner_begin'),('inner_end','outer_end'))):
            self.gaps[tid].append({'cpu':cpu,'exit':previous,'entry':event})

    def correlate(self, probe, allowance, scheduler):
        tid = probe['tid']
        result = {'original':probe, 'allowance_guest_cycles':allowance, 'timing_acceptance':False,
                  'status':'INSUFFICIENT_LOCAL_ALIGNMENT', 'covered_cycles_lower_bound':0,
                  'unattributed_cycles_upper_bound':probe['segments_cycles']['envelope'],
                  'host_cpus_in_window':sorted(self.activity[tid])}
        require(probe['valid'], 'ORIGINAL_PROBE_INELIGIBLE')
        selected = []
        for key in ('outer_begin','inner_begin','inner_end','outer_end'):
            matches=[w for w in self.windows[tid] if w['guest_begin'] <= probe[key] <= w['guest_end']]
            if len(matches)!=1:
                result['reason']='ENDPOINT_NOT_UNIQUELY_IN_A_GUEST_WINDOW'
                return result
            selected.append(matches[0])
        if len({w['cpu'] for w in selected})!=1:
            result['reason']='PROBE_CROSSES_HOST_CPU'
            return result
        cpu=selected[0]['cpu']
        residency=[selected[0]['entry']['tsc'],selected[-1]['exit']['tsc']]
        switches=[e for e in scheduler if e['kind']=='sched_switch' and e['cpu']==cpu and
                  tid in (e['prev'],e['next']) and residency[0]<=e['tsc']<=residency[1]]
        if switches:
            result.update(reason='SCHEDULER_INTERRUPTS_LOCAL_RESIDENCY',scheduler_events=switches)
            return result
        endpoints=[(probe[k]-self.offset)&MASK for k in ('outer_begin','inner_begin','inner_end','outer_end')]
        a,b,c,d=endpoints
        require(residency[0] <= a <= b < c <= d <= residency[1], 'RESIDENCY_ENDPOINT_ORDER')
        segments=[];associated=[]
        for name,lo,hi in (('leading',a,b),('trailing',c,d)):
            pairs=[g for g in self.gaps[tid] if g['cpu']==cpu and
                   max(lo,g['exit']['tsc']) < min(hi,g['entry']['tsc'])]
            covered=union((max(lo,g['exit']['tsc']),min(hi,g['entry']['tsc'])) for g in pairs)
            segments.append({'name':name,'host_cycle_bounds':[lo,hi],'covered_union':covered,
                             'outside_guest_pairs':pairs})
            associated.extend(covered)
        covered=union(associated);count=sum(y-x for x,y in covered)
        result.update(status='CAUSAL_INTERSECTION' if count else 'UNATTRIBUTED_WITH_LOCAL_TRACE',
            covered_cycles_lower_bound=count,unattributed_cycles_upper_bound=probe['segments_cycles']['envelope']-count,
            host_cpu=cpu,host_endpoints=endpoints,residency_witness=selected,segments=segments,
            bridge={'scale_numerator':1,'scale_denominator':1,'offset':self.offset,
                    'clock':'x86-tsc','same_physical_cpu':cpu,'arithmetic_alignment_error_cycles':0,
                    'cross_cpu_error_assumed_zero':False},
            limits=['The complete scheduler stream proves no switch of this TID over the enclosing local interval.',
                    'VM-exit to VM-entry tracepoints delimit a conservative outside-guest subset, not pure instruction cost.',
                    'No scheduler duration, hardware discontinuity or original timing acceptance is inferred.'])
        return result
