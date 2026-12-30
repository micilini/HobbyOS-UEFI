#!/usr/bin/env python3
"""Check complete CPUID sets above 32/64 slots and preserve the old reader."""
import argparse
import importlib.util
import json
from pathlib import Path
import re
import cpu_topology_evidence as topology
from numa_profiles import PROFILES
from numa_verify import require


def capture(directory):
    meta=json.loads((directory/'launch.json').read_text())
    raw=(directory/'qemu-serial.log').read_bytes()
    rows=[json.loads(x) for x in (directory/'commands.jsonl').read_text().splitlines()]
    row=next(r for r in rows if r['payload']=='cpu topology')
    require(row['handler_status']==0 and row['classification']=='PASS','TOPOLOGY_CONTROL_HANDLER')
    body=raw[row['start_byte_count']:row['end_byte_count']]
    return '\n'.join(x.decode() for x in body.splitlines() if x.startswith(b'[CPU_TOPOLOGY]')),meta


def run(directory):
    text,meta=capture(directory);n=meta['cpus'];p=PROFILES[meta['profile']]
    require(meta['profile'] in ('c16-wide-33','c16-wide-65','c16-wide-129') and meta['limit']==2048,
            'TOPOLOGY_CONTROL_PROFILE')
    geometry=(p['sockets'],p['cores'],1)
    result=topology.verify(text,n,geometry=geometry,capacity=2048)
    lines=text.splitlines();refused=[]
    def reject(name,modified,**kwargs):
        try:topology.verify(modified,n,**kwargs)
        except ValueError as exc:
            require(str(exc).startswith('TOPOLOGY_'),'TOPOLOGY_CONTROL_CAUSE')
            refused.append(dict(control=name,cause=str(exc)))
        else:raise ValueError('TOPOLOGY_CONTROL_ACCEPTED '+name)
    def changed(kind,field,value,*,slot=n-1,word=None):
        data=list(lines)
        matches=[i for i,line in enumerate(data) if line.startswith('[CPU_TOPOLOGY]['+kind+'] ')
                 and re.search(r'\bslot='+str(slot)+r'\b',line)
                 and (word is None or re.search(r'\bword='+str(word)+r'\b',line))]
        require(matches,'TOPOLOGY_CONTROL_ANCHOR');i=matches[0]
        data[i],count=re.subn(r'\b'+field+r'=[^ ]+',field+'='+str(value),data[i])
        require(count==1,'TOPOLOGY_CONTROL_FIELD');return '\n'.join(data)
    reject('legacy-limit',text)
    reject('unapproved-capacity',text,capacity=64)
    reject('wrong-geometry',text,capacity=2048,geometry=(1,n,1))
    for kind in ('CPU','RAW','DOMAIN','CACHE_MEMBERS'):
        last=next(i for i in range(len(lines)-1,-1,-1) if lines[i].startswith('[CPU_TOPOLOGY]['+kind+'] '))
        reject('missing-'+kind,'\n'.join(lines[:last]+lines[last+1:]),capacity=2048)
        reject('duplicate-'+kind,'\n'.join(lines+[lines[last]]),capacity=2048)
    reject('slot-outside-population',changed('CPU','slot',n),capacity=2048)
    reject('changed-physical-apic',changed('CPU','apic',2**32-1),capacity=2048)
    reject('lost-domain-high-bit',changed('DOMAIN','bits','0x0',word=(n-1)//64),capacity=2048)
    reject('lost-cache-high-bit',changed('CACHE_MEMBERS','bits','0x0',word=(n-1)//64),capacity=2048)
    reject('unlisted-domain-word',changed('DOMAIN','word',(n+63)//64),capacity=2048)
    reject('unlisted-cache-word',changed('CACHE_MEMBERS','word',(n+63)//64),capacity=2048)
    old_file=directory.parent/'topology-reader01/cpu_topology_evidence.py'
    spec=importlib.util.spec_from_file_location('topology_previous_reader',old_file)
    old=importlib.util.module_from_spec(spec);spec.loader.exec_module(old)
    legacy,legacy_meta=capture(directory.parent/'qemu07')
    require(legacy_meta['profile']=='c16-single-4' and legacy_meta['cpus']==4,'TOPOLOGY_LEGACY_INPUT')
    old_result=old.verify(legacy,4)
    require(topology.verify(legacy,4)==old_result and topology.verify(legacy,4,capacity=2048)==old_result,
            'TOPOLOGY_LEGACY_CHANGED')
    return dict(status='PASS_TOPOLOGY_CAPACITY_CONTROLS',cpus=n,words=(n+63)//64,
                proof=result,refusals=refused,legacy_default_unchanged=True,new_guest_boots=0)


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--capture',type=Path,required=True);parser.add_argument('--output',type=Path,required=True)
    args=parser.parse_args();args.output.mkdir(parents=True,exist_ok=False)
    result=run(args.capture.resolve())
    (args.output/'result.json').write_text(json.dumps(result,indent=2)+'\n')
    print(json.dumps(dict(status=result['status'],cpus=result['cpus'],refusals=len(result['refusals']))))
