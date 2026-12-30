#!/usr/bin/env python3
"""Causal negatives for the existing-checkpoint and host-trace conjunction."""
import copy
import hashlib
import json
import zlib
import irq_observer_return as R


def fixture():
    raw={'OVERHEAD':[],'ENTRY_CHECKPOINT':[]}
    for role in (0,1):
        for index in range(64):
            for probe in range(4):
                n=100+role*100000+index*1000+probe*100
                p=dict(role=str(role),index=str(index),probe=str(probe),cpu='0',end_cpu='0',
                    outer_begin=str(n),inner_begin=str(n+10),inner_end=str(n+40),outer_end=str(n+70),
                    switch_before='1',switch_after='1',sequence_before=str(index*4+probe),
                    sequence_after=str(index*4+probe+1),irq_before=str(index*4+probe),
                    irq_after=str(index*4+probe+1),valid='1')
                q=dict(role=str(role),index=str(index),probe=str(probe),cpu='0',epoch='1',
                    method='entry-return-checkpoints',version='2',sequence=p['sequence_after'],
                    tsc=str(n+5),exit_tsc=str(n+50))
                raw['OVERHEAD'].append(p);raw['ENTRY_CHECKPOINT'].append(q)
    return raw


def host(row):
    offset=2**64-1000
    pair=lambda a,b:dict(cpu=3,exit=dict(kind='kvm_exit',tsc=a+1000,cpu=3,pid=7,vcpu=0),
                            entry=dict(kind='kvm_entry',tsc=b+1000,cpu=3,pid=7,vcpu=0))
    return dict(original=copy.deepcopy(row['probe']),status='CAUSAL_INTERSECTION',
        host_cpu=3,tid=7,apic=0,vm_id='vm',boot_id='boot',candidate_id='candidate',
        bridge=dict(clock='x86-tsc',scale_numerator=1,scale_denominator=1,
                    arithmetic_alignment_error_cycles=0,same_physical_cpu=3,offset=offset),
        host_endpoints=[1100,1110,1140,1170],covered_cycles_lower_bound=16,
        segments=[dict(name='leading',host_cycle_bounds=[1100,1110],covered_union=[[1102,1104]],
                       outside_guest_pairs=[pair(102,104)]),
                  dict(name='trailing',host_cycle_bounds=[1140,1170],covered_union=[[1144,1148],[1154,1164]],
                       outside_guest_pairs=[pair(144,148),pair(154,164)])])


def encode(raw):
    bodies=['[IRQ_LATENCY]['+kind+'] '+' '.join(k+'='+str(v) for k,v in p.items())
            for kind in ('OVERHEAD','ENTRY_CHECKPOINT') for p in raw[kind]]
    return ''.join(body+' crc='+format(zlib.crc32(body.encode()),'08x')+'\n' for body in bodies).encode()


def run():
    raw=fixture();rows=R.partition(raw,1);assert len(rows)==512
    row=rows[0];h=host(row);actual=R.attach_host(row,h)
    assert [s['cycles'] for s in actual['segments']]==[5,5,10,20]
    assert [s['proven_outside_guest_cycles'] for s in actual['segments']]==[2,0,4,10]
    assert actual['covered_cycles_lower_bound']==16 and actual['unassigned_cycles']==24
    identity={k:h[k] for k in ('vm_id','boot_id','candidate_id')}
    serial=encode(raw);binary=dict(identity,guest=dict(serial_sha256=hashlib.sha256(serial).hexdigest()),
        losses=0,timing_acceptance=False,calibration_maxima=dict(correlations=[h]))
    result=R.analyze(serial,1,binary=binary,identity=identity)
    assert result['attempts']==result['eligible']==512 and not result['timing_acceptance']
    assert sum(r['host'] is not None for r in result['rows'])==1
    insufficient=R.attach_host(row,dict(h,status='INSUFFICIENT_LOCAL_ALIGNMENT'))
    assert insufficient['segments'] is None
    invalid=copy.deepcopy(raw);invalid['OVERHEAD'][0].update(valid='0',switch_after='2')
    assert R.partition(invalid,1)[0]['segments'] is None
    positive=['complete-ledger','event-derived-partitions','unknown-alignment-remains-unknown',
              'invalid-probe-retained','serial-boot-bound-conjunction']
    negatives=[]
    def reject(name,call,reason):
        try:call()
        except ValueError as error:
            assert str(error)=='irq latency '+reason,(name,str(error),reason)
            negatives.append(dict(name=name,reason=str(error)))
        else:raise AssertionError('accepted '+name)
    for name,alter,reason in [
        ('missing-checkpoint',lambda d:d['ENTRY_CHECKPOINT'].pop(),'complete additive entry ledger'),
        ('wrong-sequence',lambda d:d['ENTRY_CHECKPOINT'][0].update(sequence='999'),'entry checkpoint identity'),
        ('checkpoint-outside',lambda d:d['ENTRY_CHECKPOINT'][0].update(exit_tsc='171'),'entry checkpoint timestamp outside original enclosure')]:
        changed=copy.deepcopy(raw);alter(changed);reject(name,lambda:R.partition(changed,1),reason)
    for name,alter,reason in [
        ('changed-original-endpoint',lambda d:d['original'].update(outer_end=171),'return original probe differs'),
        ('changed-offset',lambda d:d['bridge'].update(offset=d['bridge']['offset']+1),'return endpoint bridge differs'),
        ('uncertain-clock',lambda d:d['bridge'].update(arithmetic_alignment_error_cycles=1),'return unsupported clock bridge'),
        ('wrong-tid',lambda d:d['segments'][0]['outside_guest_pairs'][0]['entry'].update(pid=8),'return event identity differs'),
        ('wrong-vcpu',lambda d:d['segments'][0]['outside_guest_pairs'][0]['exit'].update(vcpu=1),'return event identity differs'),
        ('wrong-host-cpu',lambda d:d['segments'][0]['outside_guest_pairs'][0]['entry'].update(cpu=2),'return event identity differs'),
        ('duplicate-event',lambda d:d['segments'][0]['outside_guest_pairs'].append(copy.deepcopy(d['segments'][0]['outside_guest_pairs'][0])),'return duplicate event pair'),
        ('omitted-event',lambda d:d['segments'][0]['outside_guest_pairs'].clear(),'return event union differs'),
        ('forged-coverage',lambda d:d.update(covered_cycles_lower_bound=17),'return parent covered cycles differ')]:
        changed=copy.deepcopy(h);alter(changed);reject(name,lambda:R.attach_host(row,changed),reason)
    changed=copy.deepcopy(row);changed['entry_checkpoint']=103
    reject('checkpoint-during-host-gap',lambda:R.attach_host(changed,h),'return checkpoint inside outside-guest interval')
    for name,alter,reason in [
        ('other-boot',lambda d:d.update(boot_id='other'),'return VM boot candidate identity'),
        ('other-probe-boot',lambda d:d['calibration_maxima']['correlations'][0].update(boot_id='other'),'return correlation boot differs'),
        ('changed-serial',lambda d:d['guest'].update(serial_sha256='0'*64),'return serial identity'),
        ('lost-trace',lambda d:d.update(losses=1),'return diagnostic authority or trace loss'),
        ('promote-timing',lambda d:d.update(timing_acceptance=True),'return diagnostic authority or trace loss'),
        ('duplicate-correlation',lambda d:d['calibration_maxima']['correlations'].append(copy.deepcopy(h)),'return duplicate correlation')]:
        changed=copy.deepcopy(binary);alter(changed);reject(name,lambda:R.analyze(serial,1,binary=changed,identity=identity),reason)
    return dict(status='PASS',positive=positive,negative=negatives,timing_acceptance=False,
                authority='SYNTHETIC_DECODER_TESTS_ONLY',new_guest_boots=0)


if __name__=='__main__':print(json.dumps(run(),sort_keys=True))
