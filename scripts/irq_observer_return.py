"""Partition existing entry/return checkpoints without changing any probe gate."""
import hashlib
import importlib.util
from pathlib import Path

import irq_latency_entry as ENTRY
import irq_latency_evidence as V


def _observer():
    spec=importlib.util.spec_from_file_location('return_observer',Path(__file__).with_name('irq-latency-observer-trace.py'))
    module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
    return module


def union(intervals):
    result=[]
    for begin,end in sorted(intervals):
        V.require(begin<end,'return coverage interval order')
        if result and begin<=result[-1][1]:result[-1][1]=max(end,result[-1][1])
        else:result.append([begin,end])
    return result


def intersect(intervals,begin,end):
    return union([[max(a,begin),min(b,end)] for a,b in intervals if max(a,begin)<min(b,end)])


def partition(raw,cpus):
    """The native checkpoint verifier binds all IDs, sequences and endpoints."""
    ENTRY.verify(raw,cpus)
    observer=_observer()
    points=V.index(raw['ENTRY_CHECKPOINT'],('role','index','probe'))
    rows=[]
    for original in raw['OVERHEAD']:
        probe=observer.decompose(original,cpus)
        point=points[(probe['role'],probe['index'],probe['probe'])]
        row=dict(probe=probe,entry_checkpoint=V.number(point,'tsc'),
                 return_checkpoint=V.number(point,'exit_tsc'),segments=None)
        if probe['valid']:
            a,b,c,d=(probe[k] for k in ('outer_begin','inner_begin','inner_end','outer_end'))
            t,u=row['entry_checkpoint'],row['return_checkpoint']
            row['segments']=[dict(name=name,guest_bounds=[begin,end],cycles=end-begin)
                for name,begin,end in [('entry_residual',a,t),('register_save',t,b),
                                      ('tail_publication',c,u),('return_residual',u,d)]]
            V.require(sum(s['cycles'] for s in row['segments'])==probe['segments_cycles']['envelope'],
                      'return partition changes original envelope')
        rows.append(row)
    return sorted(rows,key=lambda r:tuple(r['probe'][k] for k in ('role','index','probe')))


def attach_host(row,correlation):
    """Recompute conservative event intersections for the additive segments."""
    p=row['probe'];original=correlation['original']
    V.require(p['valid'] and all(original[k]==p[k] for k in _observer().FIELDS),
              'return original probe differs')
    if correlation['status']=='INSUFFICIENT_LOCAL_ALIGNMENT':
        return dict(status='INSUFFICIENT_LOCAL_ALIGNMENT',segments=None,timing_acceptance=False)
    V.require(correlation['status'] in ('CAUSAL_INTERSECTION','UNATTRIBUTED_WITH_LOCAL_TRACE'),
              'return unknown correlation status')
    bridge=correlation['bridge']
    V.require(bridge['clock']=='x86-tsc' and bridge['scale_numerator']==bridge['scale_denominator']==1 and
              bridge['arithmetic_alignment_error_cycles']==0 and bridge['same_physical_cpu']==correlation['host_cpu'],
              'return unsupported clock bridge')
    offset=bridge['offset']
    V.require(type(offset) is int and 0<=offset<2**64,'return offset range')
    convert=lambda value:(value-offset)%(2**64)
    endpoints=[convert(p[k]) for k in ('outer_begin','inner_begin','inner_end','outer_end')]
    V.require(endpoints==correlation['host_endpoints'],'return endpoint bridge differs')
    V.require(endpoints[0]<=endpoints[1]<endpoints[2]<=endpoints[3],'return host epoch wraps')
    old=correlation['segments']
    V.require(len(old)==2 and [s['name'] for s in old]==['leading','trailing'],'return parent segment coverage')
    intervals=[]
    for segment,bounds in zip(old,[endpoints[:2],endpoints[2:]]):
        V.require(segment['host_cycle_bounds']==bounds,'return parent endpoint differs')
        pairs=[];seen=set()
        for pair in segment['outside_guest_pairs']:
            a,b=pair['exit'],pair['entry']
            V.require(a['kind']=='kvm_exit' and b['kind']=='kvm_entry' and
                      a['pid']==b['pid']==correlation['tid'] and
                      a['vcpu']==b['vcpu']==correlation['apic'] and
                      a['cpu']==b['cpu']==pair['cpu']==correlation['host_cpu'],
                      'return event identity differs')
            key=(a['tsc'],b['tsc'])
            V.require(key not in seen,'return duplicate event pair');seen.add(key)
            V.require(a['tsc']<b['tsc'],'return event order')
            pairs.append(key)
        covered=intersect(pairs,*bounds)
        V.require(covered==segment['covered_union'],'return event union differs')
        intervals.extend(covered)
    original_union=union(intervals)
    V.require(not any(a<convert(t)<b for a,b in original_union
                      for t in (row['entry_checkpoint'],row['return_checkpoint'])),
              'return checkpoint inside outside-guest interval')
    covered=sum(b-a for a,b in original_union)
    V.require(covered==correlation['covered_cycles_lower_bound'],'return parent covered cycles differ')
    parts=[]
    for segment in row['segments']:
        bounds=[convert(t) for t in segment['guest_bounds']]
        V.require(bounds[0]<=bounds[1] and bounds[1]-bounds[0]==segment['cycles'],'return checkpoint bridge differs')
        overlaps=intersect(original_union,*bounds)
        lower=sum(b-a for a,b in overlaps)
        parts.append(dict(segment,host_bounds=bounds,covered_union=overlaps,
                          proven_outside_guest_cycles=lower,unassigned_cycles=segment['cycles']-lower))
    V.require(sum(s['proven_outside_guest_cycles'] for s in parts)==covered,'return coverage double counted')
    return dict(status=correlation['status'],segments=parts,covered_cycles_lower_bound=covered,
                unassigned_cycles=p['segments_cycles']['envelope']-covered,timing_acceptance=False)


def analyze(serial,cpus,*,binary=None,identity=None):
    raw_bytes=serial if isinstance(serial,bytes) else serial.encode()
    raw=V.records(raw_bytes.decode());rows=partition(raw,cpus)
    digest=hashlib.sha256(raw_bytes).hexdigest()
    correlations={}
    if binary is not None:
        V.require(identity is not None and all(binary[k]==identity[k] for k in ('vm_id','boot_id','candidate_id')),
                  'return VM boot candidate identity')
        V.require(binary['timing_acceptance'] is False and binary['losses']==0,'return diagnostic authority or trace loss')
        V.require(binary['guest']['serial_sha256']==digest,'return serial identity')
        for c in binary.get('calibration_maxima',{}).get('correlations',[]):
            V.require(all(c[k]==identity[k] for k in ('vm_id','boot_id','candidate_id')),'return correlation boot differs')
            p=c['original'];key=tuple(p[k] for k in ('role','index','probe'))
            V.require(key not in correlations,'return duplicate correlation');correlations[key]=c
    for row in rows:
        key=tuple(row['probe'][k] for k in ('role','index','probe'))
        row['host']=attach_host(row,correlations.pop(key)) if key in correlations else None
    V.require(not correlations,'return unmatched host probe')
    return dict(schema=1,status='ADDITIVE_RETURN_DIAGNOSIS',serial_sha256=digest,rows=rows,
                attempts=len(rows),eligible=sum(r['probe']['valid'] for r in rows),
                timing_acceptance=False,original_envelope_changed=False,
                limits=['Checkpoints add work and belong to a separately identified diagnostic candidate.',
                        'A segment duration does not identify a unique instruction or root cause.',
                        'Unknown host coverage is null; zero proven coverage does not exclude hardware stalls.',
                        'No cost subtraction, new allowance or timing acceptance follows.'])
