#!/usr/bin/env python3
"""Counter access and temporal brackets remain diagnostic under all outcomes."""
import copy
import json
import irq_host_smi as S
from irq_host_trace_events import require


def run():
    before=dict(schema=1,register=0x34,access='O_RDONLY',vendor='GenuineIntel',host_boot_id='boot',online='0-1',
                rows=[dict(cpu=c,count=7,before_monotonic_ns=1,after_monotonic_ns=2) for c in range(2)])
    after=copy.deepcopy(before)
    for r in after['rows']:r.update(before_monotonic_ns=10,after_monotonic_ns=11)
    def check(a=before,b=after):return S.compare(a,b,[0,1],3,9,'boot')
    require(check()['status']=='NO_COUNTED_SMI_IN_BRACKET','ZERO_DELTA')
    increased=copy.deepcopy(after);increased['rows'][0]['count']=8
    positive=check(b=increased)
    require(positive['status']=='SMI_INCREMENT_WITHOUT_PROBE_ATTRIBUTION' and not positive['timing_acceptance'],'INCREMENT_PROMOTED')
    negatives=[]
    def reject(name,change,reason):
        b=copy.deepcopy(after);change(b)
        try:check(b=b)
        except ValueError as error:require(str(error)==reason,'WRONG_SMI_NEGATIVE_REASON')
        else:raise ValueError('SMI_NEGATIVE_ACCEPTED:'+name)
        negatives.append(name)
    reject('different-host-boot',lambda b:b.update(host_boot_id='other'),'SMI_HOST_EPOCH')
    reject('missing-host-cpu',lambda b:b['rows'].pop(),'SMI_CPU_COVERAGE')
    reject('duplicate-host-cpu',lambda b:b['rows'][1].update(cpu=0),'SMI_CPU_COVERAGE')
    reject('unbracketed-capture',lambda b:b['rows'][0].update(before_monotonic_ns=8),'SMI_CAPTURE_NOT_BRACKETED')
    reject('counter-reset-or-wrap',lambda b:b['rows'][0].update(count=6),'SMI_RESET_OR_WRAP')
    reject('counter-reserved-bits',lambda b:b['rows'][0].update(count=2**32),'SMI_ROW_CONTRACT')
    reject('fractional-counter',lambda b:b['rows'][0].update(count=7.5),'SMI_ROW_CONTRACT')
    reject('online-cpu-change',lambda b:b.update(online='0-3'),'SMI_ONLINE_EPOCH')
    reject('wrong-register',lambda b:b.update(register=0x35),'SMI_READER_CONTRACT')
    reject('write-access',lambda b:b.update(access='O_RDWR'),'SMI_READER_CONTRACT')
    return dict(status='PASS_SMI_BRACKET_FIXTURES',positives=['unchanged-counter-bracket','increment-retains-unattributed-status'],negatives=negatives,new_qemu_boots=0,timing_acceptance=False)


if __name__=='__main__':print(json.dumps(run(),sort_keys=True))
