"""Independent causal reconciliation of mapping decisions and service generations."""
import memory_evidence as E
import device_mapping_evidence as D

DECISION_FIELDS=set('index slot generation physical requested first va pages origin selection sealed revision '
                    'method dirty_bytes lines line instruction retired installed cache_first cache_last requests status'.split())
CAP_FIELDS=set('cpu apic leaf1 ebx1 edx1 leaf7 ebx7 line method common_line common_method limit'.split())

def capabilities(rows,topology):
    E.require(len(rows)==len(topology),'cache per-executor capability coverage')
    selected=[];common=None
    for cpu,row in enumerate(rows):
        E.require(set(row)==CAP_FIELDS,'cache capability fields')
        r={k:D.number(row,k) for k in row}
        E.require(r['cpu']==cpu and r['apic']==topology[cpu][0] and r['limit']==256 and
                  r['leaf1'] in (0,1) and r['leaf7'] in (0,1),'cache capability CPU/APIC/limit')
        line=((r['ebx1']>>8)&255)*8 if r['leaf1'] and r['edx1']&(1<<19) else 0
        valid=8<=line<=1024 and line&(line-1)==0
        method=(2 if r['leaf7'] and r['ebx7']&(1<<23) else 1) if valid else 0
        E.require((r['line'],r['method'])==(line,method),'cache instruction/geometry differs from CPUID')
        current=(r['common_line'],r['common_method'])
        if common is None:common=current
        E.require(common==current,'cache executors disagree on selection')
        selected.append((line,method))
    method=min(m for _,m in selected) if len({n for n,_ in selected})==1 else 0
    E.require(common==(selected[0][0],method),'cache common capability calculation')
    return {'line':common[0],'method':method,'executors':len(rows)}

def inventory(data,views,topology,required_devices=True):
    cap=capabilities(data.get('CACHE_CPU',[]),topology)
    rows=data.get('CACHE',[]);E.require(rows,'cache causal decisions missing')
    decisions={};last=0
    for index,row in enumerate(rows):
        E.require(set(row)==DECISION_FIELDS,'cache decision field inventory')
        r={k:D.number(row,k) for k in row}
        E.require(r['index']==index and r['generation']>last and r['slot']<512 and not r['status'],
                  'cache decision order/publication/result')
        last=r['generation'];decisions[last]=r
        E.require(r['requested']>0 and r['physical']+r['requested']<=1<<48 and
                  r['first']==r['physical']&~4095 and
                  r['pages']==((r['physical']&4095)+r['requested']+4095)//4096 and
                  D.WINDOW<=r['va']<r['va']+r['pages']*4096<=D.WINDOW_END and not r['va']%4096,
                  'cache physical/page/valid managed VA coverage')
        E.require(r['origin'] in range(1,8) and r['selection'] in range(4) and
                  (r['selection']!=0 or r['origin']==1),'cache mapping provenance/selection')
        if not r['sealed']:
            E.require(r['method']==2 and r['dirty_bytes']==r['pages']*4096 and
                      not any(r[k] for k in ('retired','installed','cache_first','cache_last','requests','lines')),
                      'bootstrap cache milestone decision')
        else:
            E.require(r['sealed']==1 and r['retired']==r['installed']==0 and
                      (r['line'],r['instruction'])==(cap['line'],cap['method']),
                      'cache sealed fresh translation/capability')
            expected=0 if not r['dirty_bytes'] else 3 if not r['instruction'] else (
                4 if r['dirty_bytes']//r['line']>256 else 1)
            E.require(r['method']==expected and r['dirty_bytes']%4096==0 and
                      r['dirty_bytes']<=r['pages']*4096,'cache physical history decision')
            E.require(r['lines']==(r['dirty_bytes']//r['line'] if r['instruction'] else 0),
                      'cache unique line denominator')
            if not expected:
                E.require(not any(r[k] for k in ('cache_first','cache_last','requests')),
                          'clean mapping emitted cache maintenance')
            else:
                E.require(r['cache_first']>0 and r['cache_last']>=r['cache_first'] and
                          r['requests']==r['cache_last']-r['cache_first']+1 and
                          (expected==1 or r['requests']==1),'cache completion sequence')
    for view in views:
        if not D.number(view,'origin'):continue
        generation=D.number(view,'generation');E.require(generation in decisions,'live mapping lacks causal decision')
        r=decisions[generation]
        E.require(all(r[a]==D.number(view,b) for a,b in [('slot','slot'),('physical','physical'),
                  ('requested','bytes'),('origin','origin'),('pages','pages')]) and
                  r['va']==D.number(view,'va')&~4095,'cache decision/actual mapping identity')
    ordinary=[r for r in decisions.values() if r['origin'] in (6,7)]
    E.require((ordinary or not required_devices) and all(r['sealed'] and r['method']==0 and
              r['selection']==(2 if r['origin']==6 else 3) for r in ordinary),
              'normal PCI/ECAM/BAR mapping did not use proven-clean path')
    return {'capability':cap,'decisions':list(decisions.values()),'normal_acquisitions':len(ordinary),
            'normal_global_writebacks':0,'effective_type':'NOT_COMPUTED'}

def normal_prelude(proof,views):
    decisions={r['generation']:r for r in proof['decisions']};expected=[]
    for view in sorted((r for r in views if D.number(r,'origin') in (6,7)),key=lambda r:D.number(r,'generation')):
        r=decisions[D.number(view,'generation')]
        E.require(r['method']==0,'ordinary cache history unexpectedly needs maintenance')
        E.require(r['sealed'] and r['retired']==r['installed']==0,
                  'normal fresh mapping fabricated a translation generation')
    E.require([r[0] for r in expected]==list(range(1,len(expected)+1)),
              'normal cache decisions have missing/duplicate/unexplained service generation')
    return [(op,first,pages) for _,op,first,pages in expected]
