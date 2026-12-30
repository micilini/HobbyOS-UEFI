#!/usr/bin/env python3
"""Exercise the capacity reader on one intact schema-5 capture and in-memory mutations."""
import argparse
import copy
import json
import os
from pathlib import Path

os.environ['HOBBYOS_VALIDATION_CONTRACT']='guarded-kernel-stacks'
import irq_latency_evidence as V
import irq_latency_pairs as pairs
import irq_latency_heap as H
import irq_latency_workload as W
import physical_serial_evidence as P


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('log',type=Path)
    parser.add_argument('candidate',type=Path)
    args=parser.parse_args()
    ident=(args.candidate/'build-id.txt').read_text().strip()
    elf=args.candidate/'candidate/kernel.elf'
    manifest=(elf.parent/'SHA256SUMS').read_text().splitlines()
    digest,=[r.split()[0] for r in manifest if r.split()[1]=='kernel.elf']
    data=args.log.read_bytes()
    checked=P.analyze(data,ident,5,kernel_elf=elf,kernel_sha256=digest)
    proof=checked['proof']
    V.require(proof['workload_complete'] and proof['max_cpus']==2048 and
              not checked['implementation_acceptance'],'capacity workload')
    cpus=proof['cpus']
    _,_,lines=P.transport(data,ident,5)
    raw=V.records('\n'.join(lines))
    refused={}
    def reject(label,call):
        try:
            call()
        except (ValueError,KeyError) as error:
            refused[label]=str(error)
            return
        raise AssertionError(label)

    def modify(label,old,new):
        V.require(data.count(old)==1,'mutation anchor '+label)
        reject(label,lambda:P.transport(data.replace(old,new),ident,5))

    if 'calibration_polling' in proof:
        assert pairs.polling_summary(raw,cpus,expected=True)==proof['calibration_polling']
        reject('wrong polling ELF',lambda:pairs.polling_summary(raw,cpus,expected=False))
        bad=dict(raw,PAIRING=copy.deepcopy(raw['PAIRING']))
        del bad['PAIRING'][-1]['waiter']
        reject('mixed polling method',lambda:pairs.polling_summary(bad,cpus,expected=True))
        for key,value in [('polls',None), ('polls','0'), ('polls','2000001'),
                          ('pause_batches','123'), ('pause_batches',None)]:
            row=next(r for r in raw['WINDOW'] if r['acquisition']=='1')
            changed=row.copy()
            if value is None:
                del changed[key]
            else:
                changed[key]=value
            bad=dict(raw,WINDOW=[changed if r is row else r for r in raw['WINDOW']])
            reject('wrong '+key+' '+str(value),lambda:pairs.polling_summary(bad,cpus,expected=True))
    if 'sibling_observations' in proof:
        import irq_latency_sibling as sibling
        tag = '[CPU_TOPOLOGY][READY]'
        ready = [P.fields(l,tag) for l in lines if l.startswith(tag+' ')]
        online = '[SMP][CPU] ONLINE'
        topology = {int(r['slot']):(int(r['apic']), r['role'])
                    for r in (P.fields(l,online) for l in lines if l.startswith(online+' '))}
        method=proof['sibling_observations']['method']
        def replay(records, boot=ready, expected=method):
            return sibling.verify(records, topology, boot, expected=expected)
        assert replay(raw)==proof['sibling_observations']
        reject('sibling wrong ELF',lambda:replay(raw,expected=False))
        reject('sibling missing boot',lambda:replay(raw,[]))
        reject('sibling duplicate boot',lambda:replay(raw,ready+ready))
        reject('sibling wrong boot',lambda:replay(raw,[dict(ready[0],generation='0')]))
        rows=raw['SIBLING']
        reject('sibling missing CPU',lambda:replay(dict(raw,SIBLING=rows[:-1])))
        reject('sibling duplicate CPU',lambda:replay(dict(raw,SIBLING=rows+rows[:1])))
        for key in ('apic','thread','core','package','source','generation','smt_shift',
                    'package_shift','peer','endpoints','polls','invalid','tag'):
            changed=[dict(r,**{key:str(int(r[key])+1)}) if r['cpu']=='0' else r for r in rows]
            reject('sibling '+key,lambda:replay(dict(raw,SIBLING=changed)))
        for key in ('tag_before','tag_after'):
            points=raw['ENTRY_CHECKPOINT']
            first=points[0].copy()
            del first[key]
            reject('sibling missing '+key,lambda:replay(dict(raw,ENTRY_CHECKPOINT=[first,*points[1:]])))
            first[key]=str(int(points[0][key]) ^ 4) if method==sibling.GUARDED else '3'
            reject('sibling corrupt '+key,lambda:replay(dict(raw,ENTRY_CHECKPOINT=[first,*points[1:]])))
        headers=[dict(raw['PAIRING'][0],sibling='different'),raw['PAIRING'][1]]
        reject('sibling mixed roles',lambda:replay(dict(raw,PAIRING=headers)))
        if method==sibling.GUARDED:
            guards=raw['SIBLING_GUARD']
            reject('guard missing CPU',lambda:replay(dict(raw,SIBLING_GUARD=guards[:-1])))
            reject('guard duplicate CPU',lambda:replay(dict(raw,SIBLING_GUARD=guards+guards[:1])))
            reject('guard wrong ELF',lambda:replay(raw,expected=sibling.METHOD))
            for key,value in [('reservations','0'),('series','0'),('limit','1000001')]:
                bad=dict(raw,SIBLING_GUARD=[dict(guards[0],**{key:value}),*guards[1:]])
                reject('guard '+key,lambda:replay(bad))
            points=raw['ENTRY_CHECKPOINT']
            for value in ('0','1','2'):
                bad=dict(raw,ENTRY_CHECKPOINT=[dict(points[0],tag_before=value,tag_after=value),*points[1:]])
                reject('guard nonreserved '+value,lambda:replay(bad))
    marker=next(l.encode() for l in lines if l.startswith('[SMP][CAPACITY]'))
    modify('wrong limit',marker,marker.replace(b'limit=2048',b'limit=32'))
    modify('duplicate capacity',marker,marker+b'\n'+marker)
    modify('missing capacity',marker,b'')
    modify('mixed profiles',marker,b'[MEASURE][PLAN] schema=2\n'+marker)
    modify('missing readiness',b'[BOOT][TEST_READY] PASS autorun=0 selftests=0',b'')
    reject('ELF hash',lambda:P.idle_returns(elf,'0'*64,ident))
    reject('proof identity',lambda:P.idle_returns(elf,digest,f'{int(ident,16)^1:016x}'))
    mask_sites=P.mask_returns(elf)
    clock={(0,0):{'overhead_max':20}}
    witness=[100,200,2,2,1,min(mask_sites),34,1,0,0,1,0,0,0,40,100,0,200,0,0,1,
             0,0,8192,10,40,0,0,0,3,4,34]
    def check(w,sites=mask_sites):
        V.witness_envelope(w,0,clock,max_cpus=2048,mask_sites=sites)
    check(witness)
    reject('legacy software IRET',lambda:check(witness[:29]))
    reject('missing mask sites',lambda:check(witness,()))
    for label,cell,value in [('wrong call',5,min(mask_sites)-1),('wrong vector',31,35),
                             ('wrong endpoint',6,35),('bad stack',23,9729),('no generation',24,0),
                             ('no transfer',29,4),('backward transfer',30,2),('exhausted',30,V.U64),
                             ('retirement on transfer',28,1),('wrong allowance',25,39),
                             ('wrong raw end',17,199),('wrong context',7,3),
                             ('transfer on direct close',20,0)]:
        changed=witness.copy()
        changed[cell]=value
        reject(label,lambda:check(changed))
    if raw['BEGIN'][0]['schema']=='3':
        reject('missing transfer ELF',lambda:P.analyze(data,ident,5))
    if 'integrity_stride' in raw['STRESS'][0]:
        assert W.integrity_schedule(raw,2*cpus,expected=True)['checks']==16*cpus
        reject('unmatched schedule ELF',lambda:W.integrity_schedule(raw,2*cpus,expected=False))
        for field,value in [('integrity_count','7'), ('integrity_at','8,136,264,392,520,648,776,905')]:
            bad=dict(raw,WORKER=copy.deepcopy(raw['WORKER']))
            bad['WORKER'][0][field]=value
            reject('wrong '+field,lambda:W.integrity_schedule(bad,2*cpus,expected=True))
        bad=dict(raw,STRESS=copy.deepcopy(raw['STRESS']))
        bad['STRESS'][0].pop('integrity_phases')
        reject('missing phase count',lambda:W.integrity_schedule(bad,2*cpus))
    if 'dma_stride' in raw['STRESS'][0]:
        census=W.dma_schedule(raw,2*cpus,expected=True)
        assert census['cycles']==32*cpus
        reject('DMA schedule ELF',lambda:W.dma_schedule(raw,2*cpus,expected=False))
        for key,value in [('dma_count','15'),('dma_at',','.join(map(str,range(16,1024,64)))),
                          ('dma_first_begin','0'),('dma_first_end',str(V.U64))]:
            bad=dict(raw,WORKER_MAPPING=copy.deepcopy(raw['WORKER_MAPPING']))
            bad['WORKER_MAPPING'][0][key]=value
            reject('wrong '+key,lambda:W.dma_schedule(bad,2*cpus,expected=True))
        bad=dict(raw,STRESS=copy.deepcopy(raw['STRESS']))
        bad['STRESS'][0].pop('dma_phases')
        reject('missing DMA phase count',lambda:W.dma_schedule(bad,2*cpus))
        bad['STRESS'][0].pop('dma_stride')
        reject('extra DMA fields in legacy record',lambda:W.dma_schedule(bad,2*cpus))
        bad['WORKER_MAPPING']=[{k:v for k,v in row.items() if not k.startswith('dma_')}
                               for row in raw['WORKER_MAPPING']]
        reject('DMA stripped despite ELF',lambda:W.dma_schedule(bad,2*cpus,expected=True))
        reject('legacy nonaligned maximum',lambda:W.verify(
            bad,cpus,stack_contract=W.STACK_COVERAGE,max_cpus=2048))
        bad=dict(raw,API_ELAPSED=copy.deepcopy(raw['API_ELAPSED']))
        sample=next(r for r in bad['API_ELAPSED'] if r['kind']=='2' and r['worker']=='1')
        sample['operation']='0'
        reject('unphased DMA maximum',lambda:W.dma_schedule(bad,2*cpus))
    reject('truncated',lambda:P.transport(data[:data.index(b'[PHYSICAL_LATENCY][END]')],ident,5))
    bsp=int(next(P.fields(l,'[CLOCKSOURCE]')['bsp'] for l in lines if l.startswith('[CLOCKSOURCE] ')))
    topology={r['cpu']:(r['apic'],'BSP' if r['cpu']==bsp else 'AP')
              for r in checked['clocksource']['native']['cpus']}
    reject('wrong APIC',lambda:P.capacity_clock(lines,{**topology,0:(topology[0][0]+1,topology[0][1])}))
    reject('missing clock CPU',lambda:P.capacity_clock(
        [l for l in lines if not l.startswith('[TSC_CPU] version=1 cpu=0 ')],topology))
    for label,slot in (('reserved CPU stack',8191),('BSP stack',9728)):
        bad=dict(raw,STACK_COVERAGE=copy.deepcopy(raw['STACK_COVERAGE']))
        bad['STACK_COVERAGE'][0]['worker_slot']=str(slot)
        reject(label,lambda:W.stack_coverage(bad,cpus,W.STACK_COVERAGE,max_cpus=2048))
    reject('legacy stack layout',lambda:W.stack_coverage(raw,cpus,W.STACK_COVERAGE))
    bad=dict(raw,HEAP_STAGE=copy.deepcopy(raw['HEAP_STAGE']))
    bad['HEAP_STAGE'][0]['version']='1'
    reject('mixed heap schema',lambda:H.verify(bad,cpus))
    print(json.dumps(dict(status='PASS',cpus=cpus,refused=refused,
                          measurement=proof['summary']['measurement'],timing_acceptance=False),indent=2))


if __name__=='__main__':
    main()
