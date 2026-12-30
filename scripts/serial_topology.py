"""Check the complete schema-1 topology, independently of the serial framing."""
import re
from collections import Counter

PREFIX = b'[CPU_TOPOLOGY]['


def verify_topology(output, expected_cpus=None, reference=None, mask_words=None):
    def check(ok, what):
        if not ok:
            raise ValueError('TOPOLOGY_'+what)

    def rows(data):
        return [bytes(line) for line in data.splitlines() if line.startswith(PREFIX)]

    lines=rows(output)
    if reference is not None:
        check(lines==rows(reference),'REFERENCE')
    pos=0
    counts=Counter()

    def take(kind,**ids):
        nonlocal pos
        check(pos<len(lines),'MISSING_'+kind)
        header=PREFIX+kind.encode()+b'] '
        line=lines[pos]
        check(line.startswith(header),'ORDER_'+kind)
        fields={}
        for pair in line[len(header):].decode('ascii').split():
            key,sep,value=pair.partition('=')
            check(sep and key not in fields and re.fullmatch('0x[0-9a-f]+|[0-9]+',value),'FIELD')
            fields[key]=int(value,0)
        check(fields.get('schema')==1 and all(fields.get(k)==v for k,v in ids.items()),'IDENTITY_'+kind)
        pos+=1
        counts[kind]+=1
        return fields

    summary=take('SUMMARY')
    cpus=summary.get('cpus',0)
    if mask_words is None: mask_words=(cpus+63)//64
    check(cpus>0 and (expected_cpus is None or cpus==expected_cpus),'COUNT')
    check(summary.get('generation',0)>0,'GENERATION')
    for slot in range(cpus):
        cpu=take('CPU',slot=slot,generation=summary['generation'])
        check(0<=cpu.get('levels',-1)<=8 and 0<=cpu.get('caches',-1)<=16,'DENSITY')
        for domain in range(4):
            for word in range(mask_words):
                take('DOMAIN',slot=slot,domain=domain,word=word)
        for index in range(37):
            raw=take('RAW',slot=slot,index=index)
            check(set(raw)=={'schema','slot','index','leaf','subleaf','queried','eax','ebx','ecx','edx'},
                  'RAW_FIELDS')
        for index in range(cpu['levels']):
            take('LEVEL',slot=slot,index=index)
        for index in range(cpu['caches']):
            take('CACHE',slot=slot,index=index)
            for word in range(mask_words):
                take('CACHE_MEMBERS',slot=slot,index=index,word=word)
    check(pos==len(lines) and counts['RAW']==37*cpus,'COVERAGE')
    return dict(counts)
