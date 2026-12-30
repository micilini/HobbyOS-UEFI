"""Independent integer reconstruction of native TSC boot and reference records."""
import re
import collections
import json
from pathlib import Path
import memory_evidence as E

MIN_HZ=1000000
MAX_HZ=100000000000
RATE_PPM=1000
RELATIVE_PPM=2003


def records(lines,marker):
    result=[]
    for line in lines:
        if not line.startswith(marker+' '):continue
        row={}
        for token in line[len(marker)+1:].split():
            key,sep,value=token.partition('=')
            E.require(sep and key not in row and re.fullmatch(r'0|-?[1-9][0-9]*',value),
                      'TSC_RECORD_FIELD')
            number=int(value)
            E.require(-(1<<63)<=number<(1<<64),'TSC_RECORD_RANGE')
            row[key]=number
        E.require(row.get('version')==1,'TSC_RECORD_SCHEMA')
        result.append(row)
    return result


def point(p,validate_hpet=True):
    E.require(p['valid']==1 and 0<p['before']<p['after']<(1<<64) and
              0<p['period']<=100000000 and p['mode']==1 and 0<=p['retries']<=4 and
              p['ticks']>0 and 0<p['ns']<(1<<64)-1,'TSC_REFERENCE_GEOMETRY')
    if validate_hpet:
        E.require(p['ns']==p['ticks']*10**9//(10**15//p['period']),'TSC_REFERENCE_HPET_CONVERSION')
    return (p['period']+999999)//1000000


def rate(a,b,validate_hpet=True):
    resolution=point(a,validate_hpet)+point(b,validate_hpet)
    elapsed=b['ns']-a['ns']
    E.require(a['period']==b['period'] and b['ticks']>a['ticks'] and
              b['before']>a['after'] and elapsed>resolution,'TSC_REFERENCE_CHRONOLOGY')
    low=(b['before']-a['after'])*10**9//(elapsed+resolution)
    numerator=(b['after']-a['before'])*10**9
    high=(numerator+elapsed-resolution-1)//(elapsed-resolution)
    E.require(MIN_HZ<=low<=high<=MAX_HZ,'TSC_REFERENCE_RATE_RANGE')
    return low,high


def contains(lower,upper,frequency):
    allowance=frequency*RATE_PPM//10**6
    return frequency-allowance<=lower<=upper<=frequency+allowance


def candidate_range(rates,revision):
    """Reconstruct eligible integer centers without discarding a measured interval."""
    lower=max(a for a,b in rates);upper=min(b for a,b in rates)
    if revision==2:
        lower=max(lower,*((b*10**6+10**6+RATE_PPM-1)//(10**6+RATE_PPM) for a,b in rates))
        upper=min(upper,*(a*10**6//(10**6-RATE_PPM) for a,b in rates))
    return lower,upper


def calibration_revision(lines,expected=None):
    headers=records(lines,'[TSC_SOURCE]')
    E.require(len(headers)==1,'TSC_DECISION_CARDINALITY')
    revision=headers[0].get('calibration',1)
    E.require(revision in (1,2),'TSC_CALIBRATION_SCHEMA')
    if expected is not None:E.require(revision==expected,'TSC_CALIBRATION_SOURCE_BINDING')
    return revision


def unique(rows,keys):
    result={tuple(r[k] for k in keys):r for r in rows}
    E.require(len(result)==len(rows),'TSC_DUPLICATE_RECORD')
    return result


def native_decision(lines,cpus,selected,bsp):
    headers=records(lines,'[TSC_SOURCE]')
    E.require(len(headers)==1,'TSC_DECISION_CARDINALITY')
    header=headers[0]
    revision=calibration_revision(lines)
    E.require(header['rate_ppm']==RATE_PPM and header['relative_ppm']==RELATIVE_PPM and
              header['offset_ns']==50000 and header['pair_ns']==100000 and header['rounds']==8 and
              header['shift']==32 and header['adjustment']==0,'TSC_FROZEN_LIMITS')
    cpu=unique(records(lines,'[TSC_CPU]'),('cpu',))
    points=unique(records(lines,'[TSC_POINT]'),('cpu','index'))
    exchanges=unique(records(lines,'[TSC_EXCHANGE]'),('cpu','index'))
    E.require(set(cpu)=={(i,) for i in range(cpus)} and bsp in range(cpus),'TSC_CPU_COVERAGE')
    E.require(len({r['apic'] for r in cpu.values()})==cpus,'TSC_APIC_UNIQUENESS')
    E.require(set(points)=={(i,j) for (i,),r in cpu.items() for j in range(r['points'])} and
              all(0<=r['points']<=4 for r in cpu.values()),'TSC_POINT_COVERAGE')
    E.require(all(i in range(cpus) and j in range(8) for i,j in exchanges),'TSC_EXCHANGE_COVERAGE')
    E.require(header['qualified'] in (0,1) and (selected==4)==bool(header['qualified']),
              'TSC_PROVIDER_PRIORITY')
    intervals={};announced={};rejections=[]
    for (slot,),r in cpu.items():
        E.require(r['status'] in range(5) and r['reason'] in range(15),'TSC_CPU_DISPOSITION')
        capable=(r['max']>=1 and (r['vendor_b'],r['vendor_c'],r['vendor_d'])==
                 (0x756e6547,0x6c65746e,0x49656e69) and r['extmax']>=0x80000007 and
                 r['basic_d']&((1<<4)|(1<<5)|(1<<26))==((1<<4)|(1<<5)|(1<<26)) and
                 r['invariant_d']&(1<<8)!=0)
        if r['status']==1:
            E.require(not capable and r['reason']==1,'TSC_CAPABILITY_REJECTION')
            rejections.append({'cpu':slot,'reason':1,'replay':'FULL_REPLAY'})
        if r['status']==4:
            proof={'cpu':slot,'reason':r['reason'],'replay':'PARTIAL_REPLAY'}
            if r['reason']==5:
                samples=[points[(slot,j)] for j in range(r['points'])]
                injected=header.get('fixture',0)==1 and slot==bsp
                if injected:
                    E.require(len(samples)==4 and samples[-1]['ns']==samples[-1]['ticks']*10**9//
                        (10**15//samples[-1]['period'])+20000000,'TSC_RATE_FIXTURE_OPERAND')
                    for p in samples[:-1]:point(p)
                failed=False;rates=[]
                for a,b in zip(samples,samples[1:]):
                    try:
                        E.require(10000000<=b['ns']-a['ns']<=100000000,'TSC_CALIBRATION_DURATION')
                        rates.append(rate(a,b,not injected))
                    except ValueError:failed=True
                if rates:
                    low,high=candidate_range(rates,revision)
                    chosen=low+(high-low)//2
                    if all(r[k] for k in ('denominator','numerator','crystal')):
                        n=r['numerator']*r['crystal'];d=r['denominator'];chosen=n//d
                        failed|=not MIN_HZ<=chosen<=(n+d-1)//d<=MAX_HZ
                        failed|=chosen>high or (n+d-1)//d<low
                    if revision==2:failed|=not low<=chosen<=high
                    failed|=low>high or not all(contains(a,b,chosen) for a,b in rates)
                E.require(failed,'TSC_UNPROVEN_RATE_REJECTION')
                proof.update(replay='FULL_REPLAY',intervals=rates,fixture=injected)
            rejections.append(proof)
        if r['status'] not in (2,3):continue
        E.require(capable and r['reason']==0 and r['points']==4,'TSC_PREPARED_CAPABILITY')
        E.require(r['adjust_available']==bool(r['structured_b']&2) and
                  (not r['adjust_available'] or r['adjust_read']==1 and
                   r['adjust_before']==r['adjust_after']),'TSC_ADJUST_READBACK')
        rates=[]
        for j in range(1,4):
            a,b=points[(slot,j-1)],points[(slot,j)]
            E.require(10000000<=b['ns']-a['ns']<=100000000,'TSC_CALIBRATION_DURATION')
            rates.append(rate(a,b))
        low=max(a for a,b in rates);high=min(b for a,b in rates)
        E.require(low<=high and (r['lower_hz'],r['upper_hz'])==(low,high),'TSC_RATE_INTERSECTION')
        if all(r[k] for k in ('denominator','numerator','crystal')):
            n=r['numerator']*r['crystal'];d=r['denominator']
            lo=n//d;hi=(n+d-1)//d
            E.require(MIN_HZ<=lo<=hi<=MAX_HZ and (r['announced_lower'],r['announced_upper'])==(lo,hi)
                      and lo<=high and hi>=low,'TSC_CPUID_RATE_AGREEMENT')
            announced[slot]=lo+(hi-lo)//2
        else:E.require(r['announced_lower']==r['announced_upper']==0,'TSC_UNAVAILABLE_RATIO')
        if revision==2:
            lo,hi=candidate_range(rates,revision)
            chosen=announced.get(slot,lo+(hi-lo)//2)
            E.require(lo<=chosen<=hi and all(contains(a,b,chosen) for a,b in rates),
                      'TSC_LOCAL_CANDIDATE_RANGE')
        intervals[slot]=rates
    if selected!=4:
        E.require(header['qualified']==0 and header['reason']!=0,'TSC_REJECTION_MISSING')
        if header['reason']==1:
            E.require(rejections,'TSC_UNPROVEN_PREPARATION_REJECTION')
            E.require(not exchanges and all(r['status']!=3 for r in cpu.values()) and
                      all(header[k]==0 for k in ('frequency','multiplier','origin_counter',
                                                'origin_ns','sync_reference')),
                      'TSC_PREPARATION_REJECTION_STAGE')
        elif header['reason']==5:
            E.require(set(intervals)==set(range(cpus)) and
                      all(r['status']==2 for r in cpu.values()) and not exchanges and
                      all(header[k]==0 for k in ('frequency','multiplier','origin_counter',
                                                'origin_ns','sync_reference')),
                      'TSC_GLOBAL_RATE_REJECTION_STAGE')
            rates=[row for rows in intervals.values() for row in rows]
            low,high=candidate_range(rates,revision)
            frequency=next(iter(announced.values())) if announced else low+(high-low)//2
            violations=[]
            if len(set(announced.values()))>1:violations.append('announced-frequency-disagreement')
            if low>high:violations.append('empty-common-frequency-range')
            if not low<=frequency<=high:violations.append('candidate-outside-common-range')
            if not all(contains(a,b,frequency) for a,b in rates):
                violations.append('complete-rate-uncertainty')
            E.require(violations,'TSC_UNPROVEN_GLOBAL_RATE_REJECTION')
            rejections.append(dict(reason=5,replay='FULL_REPLAY',fixture=bool(header.get('fixture',0)),
                scope='GLOBAL_RATE_SELECTION',candidate_lower=low,candidate_upper=high,
                intervals=rates,announced=list(announced.values()),violations=violations))
        elif header['reason']==6:
            E.require(set(intervals)==set(range(cpus)),'TSC_OFFSET_REJECTION_PREPARATION')
            low,high=candidate_range([p for rows in intervals.values() for p in rows],revision)
            frequency=next(iter(announced.values())) if announced else low+(high-low)//2
            E.require(low<=high and all(contains(a,b,frequency) for rows in intervals.values() for a,b in rows),
                      'TSC_OFFSET_REJECTION_FREQUENCY')
            E.require(set(exchanges)=={(i,j) for i in range(cpus) if i!=bsp for j in range(8)},
                      'TSC_OFFSET_REJECTION_COVERAGE')
            failed=[]
            for slot in range(cpus):
                if slot==bsp:continue
                bounds=[]
                for j in range(8):
                    x=exchanges[(slot,j)]
                    E.require(x['generation']==x['ack']==j+1 and x['slot']==slot and x['apic']==cpu[(slot,)]['apic']
                              and 0<x['bsp_send']<x['bsp_receive']<=header['sync_reference']
                              and 0<x['ap_receive']<=x['ap_send'],'TSC_OFFSET_REJECTION_IDENTITY')
                    reserve=((header['sync_reference']-x['bsp_send'])*RELATIVE_PPM+999999)//1000000
                    bounds.append((x['ap_send']-x['bsp_receive']-reserve,x['ap_receive']-x['bsp_send']+reserve))
                lo=max(a for a,b in bounds);hi=min(b for a,b in bounds);limit=frequency*50000//10**9
                if not -limit<=lo<=hi<=limit:failed.append({'cpu':slot,'lower':lo,'upper':hi,'limit':limit})
            E.require(failed,'TSC_UNPROVEN_OFFSET_REJECTION')
            rejections.append({'reason':6,'replay':'FULL_REPLAY','violations':failed})
        else:
            rejections.append({'reason':header['reason'],'replay':'PARTIAL_REPLAY',
                'limit':'Raw rejection retained; complete runtime timeout/controller history is not exported.'})
        return {'status':'REJECTED_NATIVE_SOURCE','selected':selected,'reason':header['reason'],
                'cpus':list(cpu.values()),'points':len(points),'exchanges':len(exchanges),
                'rejections':rejections,'calibration_revision':revision,
                'authority':'Rejected preparation/selection; no native runtime credit.'}
    E.require(header['reason']==0 and set(intervals)==set(range(cpus)) and
              all(r['status']==3 for r in cpu.values()) and header.get('fixture',0)==0,'TSC_SELECTION_PARTIAL')
    low,high=candidate_range([p for rows in intervals.values() for p in rows],revision)
    E.require(low<=high and len(set(announced.values()))<=1,'TSC_CROSS_CPU_RATE')
    frequency=next(iter(announced.values())) if announced else low+(high-low)//2
    E.require(low<=frequency<=high and header['frequency']==frequency and all(contains(a,b,frequency)
              for rows in intervals.values() for a,b in rows),'TSC_COMPLETE_RATE_UNCERTAINTY')
    for p in points.values():
        E.require((p['after']-p['before'])*10**9<=100000*frequency,'TSC_BRACKET_LIMIT')
    origin=points[(bsp,3)]
    E.require(header['origin_counter']==origin['before']+(origin['after']-origin['before'])//2 and
              header['origin_ns']==origin['ns'],'TSC_COMMON_ORIGIN')
    multiplier=((10**9<<32)+frequency//2)//frequency
    E.require(header['multiplier']==multiplier and
              abs(multiplier*frequency-(10**9<<32))*10**6<=(10**9<<32),'TSC_CONVERSION_ERROR')
    E.require(set(exchanges)=={(i,j) for i in range(cpus) if i!=bsp for j in range(8)},
              'TSC_ALL_CPU_EXCHANGES')
    offsets=[]
    for (slot,),r in cpu.items():
        if slot==bsp:
            E.require(r['rounds']==0 and r['offset_lower']==r['offset_upper']==0,'TSC_BSP_ORIGIN')
            offsets.append((0,0));continue
        bounds=[]
        E.require(r['rounds']==8,'TSC_ACK_COUNT')
        for j in range(8):
            x=exchanges[(slot,j)]
            E.require(x['generation']==x['ack']==j+1 and x['slot']==slot and x['apic']==r['apic'],
                      'TSC_EXCHANGE_IDENTITY')
            E.require(0<x['bsp_send']<x['bsp_receive']<=header['sync_reference'] and
                      0<x['ap_receive']<=x['ap_send'],'TSC_EXCHANGE_CHRONOLOGY')
            reserve=((header['sync_reference']-x['bsp_send'])*RELATIVE_PPM+999999)//1000000
            bounds.append((x['ap_send']-x['bsp_receive']-reserve,x['ap_receive']-x['bsp_send']+reserve))
        lower=max(a for a,b in bounds);upper=min(b for a,b in bounds)
        limit=frequency*50000//10**9
        E.require(-limit<=lower<=upper<=limit and (lower,upper)==(r['offset_lower'],r['offset_upper']),
                  'TSC_OFFSET_COMPOSITION')
        offsets.append((lower,upper))
    E.require((max(b for a,b in offsets)-min(a for a,b in offsets))*10**9<=frequency*100000,
              'TSC_WORST_PAIR')
    return {'status':'QUALIFIED_NATIVE_SOURCE','source':4,'epoch':4,'bsp':bsp,'cpus':list(cpu.values()),
            'frequency':frequency,'configuration':header,'calibration_revision':revision,
            'points':len(points),'exchanges':len(exchanges),
            'authority':'Boot frequency/SMP/conversion qualification; no comparative speed claim.'}


def boot(lines,cpus,expected=None):
    selected=[]
    for line in lines:
        if line.startswith('[CLOCKSOURCE] '):
            pairs=[v.split('=',1) for v in line.split()[1:]]
            E.require(all(len(v)==2 for v in pairs) and len(dict(pairs))==len(pairs),'TSC_SELECTION_FIELDS')
            selected.append({k:int(v) for k,v in pairs})
    E.require(len(selected)==1,'TSC_SELECTION_CARDINALITY')
    row=selected[0]
    E.require(row['version']==4 and row['source']==row['epoch']==4 and row['cpus']==cpus and
              row['reference_ns']==10**9 and row['rate_ppm']==RATE_PPM and row['offset']==0,
              'TSC_SELECTION_SCHEMA')
    if expected is not None:E.require(expected==4,'TSC_REQUIRED_PROVIDER')
    result=native_decision(lines,cpus,4,row['bsp'])
    E.require(row['origin_ns']==result['configuration']['origin_ns'],'TSC_SELECTION_ORIGIN')
    return result


def reference_outcome(previous,current,frequency):
    try:low,high=rate(previous,current)
    except ValueError:return 4
    tolerance=frequency*RATE_PPM//10**6
    if high<frequency-tolerance or low>frequency+tolerance:return 3
    if ((current['after']-current['before'])*10**9>100000*frequency or
            not contains(low,high,frequency)):return 2
    return 1


def runtime_atomic_lines(lines):
    """Extract whole atomic runtime records after known reaper fragments.

    cmd_clockdiag emits each record, including its newline, in one
    serial_write_all call. The reaper emits separate fragments. A fragment
    can therefore precede a complete record on the same physical line.
    Never join lines, discard a suffix, or relax the enclosing transaction.
    """
    fields={
        '[TSC_RUNTIME]':set('version cpu source epoch valid native'.split()),
        '[TSC_RUNTIME_STATE]':set('version cpu apic counter ns reads windows reference_ns points'.split()),
        '[TSC_RUNTIME_POINT]':set('version index result before after ticks ns period mode retries valid'.split())}
    fragment=r'(?:\[REAPER\] FREE id=|[0-9]+| generation=| reason=| stack_bytes=|NORMAL|KILLED|INIT_FAILURE|INTERNAL_ERROR|NONE)+'
    result=[]
    for line in lines:
        if '[TSC_RUNTIME' not in line:
            result.append(line);continue
        E.require(line.count('[TSC_RUNTIME')==1,'TSC_RUNTIME_ATOMIC_CARDINALITY')
        prefix,record=line.split('[TSC_RUNTIME',1)
        E.require(not prefix or re.fullmatch(fragment,prefix) is not None,
                  'TSC_RUNTIME_ATOMIC_PREFIX')
        record='[TSC_RUNTIME'+record
        marker=record.partition(' ')[0]
        E.require(marker in fields,'TSC_RUNTIME_ATOMIC_KIND')
        parsed=records([record],marker)
        E.require(len(parsed)==1 and set(parsed[0])==fields[marker],
                  'TSC_RUNTIME_FIELDS')
        result.append(record)
    return result


def runtime(lines,selection):
    lines=runtime_atomic_lines(lines)
    rows=records(lines,'[TSC_RUNTIME]');states=records(lines,'[TSC_RUNTIME_STATE]')
    points=records(lines,'[TSC_RUNTIME_POINT]')
    E.require(len(rows)==1 and rows[0]['valid']==1 and
              (rows[0]['source'],rows[0]['epoch'])==(selection['source'],selection['epoch']),
              'TSC_RUNTIME_PROVIDER')
    if selection['source']!=4:
        E.require(rows[0]['native']==0 and not states and not points,'TSC_FALLBACK_NATIVE_CLAIM')
        return {'status':'PASS_FALLBACK_RUNTIME','provider':selection['source']}
    E.require(rows[0]['native']==1 and len(states)==1,'TSC_RUNTIME_CARDINALITY')
    state=states[0];config=selection['native']['configuration'];cpu=state['cpu']
    E.require(cpu==rows[0]['cpu'] and cpu in range(len(selection['cpus'])) and
              state['apic']==selection['cpus'][cpu]['preparation']['apic'] and state['reads']>0 and
              state['counter']>config['origin_counter'],'TSC_RUNTIME_IDENTITY')
    ns=config['origin_ns']+((state['counter']-config['origin_counter'])*config['multiplier']>>32)
    E.require(state['ns']==ns and 0<=state['ns']-state['reference_ns']<10**9,'TSC_RUNTIME_CONVERSION')
    E.require(0<=state['points']<=4 and len(points)==(state['points']+1 if state['points'] else 0)
              and [p['index'] for p in points]==list(range(len(points))),'TSC_RUNTIME_REFERENCE_COVERAGE')
    if points:
        E.require(0<state['windows']<=state['reads'],'TSC_RUNTIME_REFERENCE_POPULATION')
        for index,current in enumerate(points[1:],1):
            expected=reference_outcome(points[0],current,config['frequency'])
            E.require(current['result']==expected==(1 if index==state['points'] else 2),
                      'TSC_RUNTIME_REFERENCE_DECISION')
    return {'status':'PASS_NATIVE_RUNTIME','state':state,'references':points,'timing_acceptance':False}


def reference_population(headers,points,session,cpus):
    local_accounting=(session['schema']==5 and __import__('registry_accounting_current').enabled())
    E.require((session['schema']==4 or local_accounting) and session['source']==session['epoch']==4 and
              session['reference_capacity']==512 and 0<=session['references']<=512,
              'TSC_OBSERVER_DOMAIN')
    E.require([r['sequence'] for r in headers]==list(range(session['references'])) and
              [(p['sequence'],p['side']) for p in points]==[(i,s) for i in range(session['references']) for s in (0,1)],
              'TSC_OBSERVER_REFERENCE_COVERAGE')
    pending={};accepted={};groups=collections.Counter();uncertain=collections.Counter();result=[]
    facts=lambda p:{k:v for k,v in p.items() if k not in ('sequence','side')}
    for row in headers:
        cpu=row['cpu'];attempt=row['attempt'];previous,current=points[2*row['sequence']:2*row['sequence']+2]
        E.require(cpu in range(cpus) and 1<=attempt<=4 and
                  previous['period']==current['period']==session['hpet_period_fs'],'TSC_OBSERVER_REFERENCE_IDENTITY')
        if cpu in pending:
            old=pending[cpu]
            E.require(attempt==old['attempt']+1 and facts(previous)==facts(old['previous']) and
                      current['before']>old['current']['after'],'TSC_OBSERVER_RETRY')
        else:
            E.require(attempt==1,'TSC_OBSERVER_MISSING_BEGIN')
            if cpu in accepted:E.require(facts(previous)==facts(accepted[cpu]),'TSC_OBSERVER_HIDDEN_TRANSITION')
        E.require(row['outcome']==reference_outcome(previous,current,row['frequency']) and row['outcome'] in (1,2),
                  'TSC_OBSERVER_REFERENCE_DECISION')
        if row['outcome']==2:
            E.require(attempt<4,'TSC_OBSERVER_EXHAUSTED');uncertain[cpu]+=1
            pending[cpu]=dict(attempt=attempt,previous=previous,current=current)
        else:
            pending.pop(cpu,None);accepted[cpu]=current;groups[cpu]+=1
        result.append(dict(row,previous=previous,current=current))
    E.require(not pending,'TSC_OBSERVER_INCOMPLETE_DRAIN')
    if session['end_ns']-session['begin_ns']>=2*10**9:
        E.require(set(groups)==set(range(cpus)),'TSC_OBSERVER_CPU_COVERAGE')
    return {'status':'VERIFIED_NATIVE_REFERENCES','rows':result,'samples':len(headers),
            'completed_groups':sum(groups.values()),'uncertain_rejected_acquisitions':sum(uncertain.values()),
            'per_cpu':[{'cpu':i,'completed_groups':groups[i],'uncertain_rejected':uncertain[i]} for i in range(cpus)],
            'maximum_attempts':4,'tolerance_ppm':RATE_PPM,'dropped_samples':0,'invalid_samples':0,
            'population':'All native reference attempts admitted during the open measurement session.',
            'timing_correction_applied':False}


def recursive_preparation_refusal(lines,topology,commands):
    """Classify one failed precondition without granting fault-test credit."""
    E.require(len(topology)==4 and len(commands)==1 and commands[0]['payload']=='clockdiag recursive',
              'TSC_RECURSIVE_REFUSAL_COMMAND')
    selection=__import__('clocksource_evidence').boot('\n'.join(lines),4,2)
    native=selection['native']
    E.require(native['status']=='REJECTED_NATIVE_SOURCE' and native['reason']==5 and
              native['rejections'] and all(r['reason']==5 and r['replay']=='FULL_REPLAY' and
              not r.get('fixture',False) for r in native['rejections']),
              'TSC_RECURSIVE_REFUSAL_RATE')
    arm=records(lines,'[TSC_FAULT_ARM]');fault=records(lines,'[TSC_FAULT]')
    E.require(len(arm)==len(fault)==1 and set(arm[0])=={'version','kind','cpu','source','epoch'} and
              arm[0]['version']==1 and arm[0]['kind']==3 and arm[0]['cpu'] in topology and
              arm[0]['source']==arm[0]['epoch']==2,'TSC_RECURSIVE_REFUSAL_ARM')
    E.require(fault[0]==dict(version=1,kind=3,cpu=arm[0]['cpu'],before_source=2,source=2,
                           epoch=2,reason=0,unchanged=0,permanent=0),
              'TSC_RECURSIVE_REFUSAL_NONDETECTION')
    E.require(lines.count('[PANIC][REASON] text=TSC: fixture did not prove rejection')==1 and
              lines.count('[PANIC][DUMP_END] status=complete channel=serial')==1 and
              not any('TSC: controlled provider failure' in line for line in lines),
              'TSC_RECURSIVE_REFUSAL_TERMINAL')
    return dict(status='NATIVE_QUALIFICATION_REFUSED',native_fault_credit=0,selection=selection,
                arm=arm[0],non_detection=fault[0],
                authority='Authenticated failed precondition and complete fixture non-detection panic; no native fault or ordinary boot credit.')


def destructive(directory,lines,topology,commands,experiment):
    name=experiment.removeprefix('native-clock-')
    kinds={'counter-regression':(1,10),'configuration':(2,9),'recursive':(3,11),'reference-drift':(4,13)}
    E.require(name in kinds and len(commands)==1 and commands[0]['payload']=='clockdiag '+name,
              'TSC_FAULT_COMMAND')
    proof=__import__('clocksource_evidence').boot('\n'.join(lines),len(topology),4)
    rows=records(lines,'[TSC_FAULT_ARM]')
    E.require(len(rows)==1,'TSC_FAULT_CARDINALITY')
    row=rows[0];kind,reason=kinds[name]
    E.require(row['kind']==kind and row['cpu'] in topology,'TSC_FAULT_REJECTION')
    E.require(any('TSC: controlled provider failure' in line or 'CLOCK: no valid monotonic sample' in line
                  for line in lines) and
              not any('TSC: fixture did not prove rejection' in line for line in lines),
              'TSC_FAULT_TERMINAL')
    memory=__import__('tsc_readback').failure(directory,proof,row,kind,reason)
    return {'status':'PASS_CONTROLLED_PERMANENT_FAILURE','arm':row,'selection':proof,'readback':memory,
            'timing_acceptance':False,'ordinary_boot_credit':0}


def pause_control(directory,proof):
    directory=Path(directory);receipt=json.loads((directory/'native-clock-pause.json').read_text())
    E.require(all(receipt[k]==proof[k] for k in ('vm_id','boot_id','candidate_id')) and
              receipt['requested_seconds']==2 and 2<=receipt['stopped_end']-receipt['stopped_begin']<10,
              'TSC_PAUSE_IDENTITY_DURATION')
    path=directory/'native-clock-pause.jsonl';E.require(E.sha(path)==receipt['raw_sha256'],'TSC_PAUSE_QMP_BYTES')
    rows=[json.loads(line) for line in path.read_text().splitlines()]
    requests=[r for r in rows if r['direction']=='send']
    E.require([r['message']['execute'] for r in requests]==
              ['qmp_capabilities','query-uuid','stop','query-status','cont','query-status'],'TSC_PAUSE_QMP_SEQUENCE')
    answers={r['message'].get('id'):r for r in rows if r['direction']=='receive' and 'return' in r['message']}
    result=lambda i:answers[requests[i]['message']['id']]['message']['return']
    E.require(result(1)['UUID']==proof['vm_id'] and result(3)['running'] is False and
              result(3)['status']=='paused' and result(5)['running'] is True,'TSC_PAUSE_QMP_STATES')
    E.require(answers[requests[3]['message']['id']]['host_monotonic']<=receipt['stopped_begin']<
              receipt['stopped_end']<=requests[4]['host_monotonic'],'TSC_PAUSE_QMP_CHRONOLOGY')
    return receipt


def pause(directory,proof):
    receipt=pause_control(directory,proof)
    first,last=(r['state'] for r in proof['runtime'])
    E.require(last['ns']>=first['ns'],'TSC_PAUSE_TIME_REGRESSION')
    return {'status':'PASS_PAUSE_PROGRESS','guest_elapsed_ns':last['ns']-first['ns'],
            'host_stopped_seconds':receipt['stopped_end']-receipt['stopped_begin'],
            'ordinary_boot_credit':0,'timing_acceptance':False,
            'authority':'Ordered pre/post native readings and clock-SMP after QMP resume; no live migration claim.'}


def pause_failed(directory,lines,ends,topology,commands,result,foundation):
    selection=__import__('clocksource_evidence').boot('\n'.join(lines),len(topology),4)
    control=pause_control(directory,result)
    E.require(len(commands) in (1,2) and all(r['payload']=='clockdiag check' for r in commands),
              'TSC_PAUSE_COMMAND_PREFIX')
    profile=dict(name=result['profile'],smp=str(len(topology)),vm_id=result['vm_id'],input_profile='framed',
                 command_input_observation='qmp-stable-physical-atomic-stroke-confirmed-bounded-stopped-detach-observer-gdb')
    errors=foundation.validate_transaction(commands[0],lines,ends,profile,result['candidate_elf'],directory)
    E.require(not errors and commands[0]['handler_status']==0,'TSC_PAUSE_PREVIOUS_TRANSACTION: '+'; '.join(errors))
    previous=runtime(foundation.transaction_segment(lines,commands[0]),selection)
    if len(commands)==2:
        E.require(commands[1]['classification']!='PASS' and commands[1]['handler_status'] is None,
                  'TSC_PAUSE_FAILED_COMMAND_PROMOTED')
    E.require(lines.count('[PANIC][DUMP_END] status=complete channel=serial')==1 and
              lines.count('[PANIC][REASON] text=CLOCK: no valid monotonic sample')==1 and
              next(i for i,l in enumerate(lines) if l=='[PANIC][DUMP_BEGIN] channel=serial kind=panic')>
              commands[0]['end_line'],'TSC_PAUSE_TERMINAL_REASON')
    memory=__import__('tsc_readback').pause_failure(directory,selection)
    return {'status':'PASS_PAUSE_FAIL_CLOSED','selection':selection,'previous':previous,'control':control,
            'readback':memory,'completed_commands':1,'failed_command_credit':0,'ordinary_boot_credit':0,
            'timing_acceptance':False,'authority':'Qualified native execution before the deliberate pause; retained reference disagreement and terminal provider failure after resume. No runtime reset or provider substitution.'}


def terminal(raw,selection):
    import irq_latency_evidence as latency
    E.require(not raw.get('CLOCKSOURCE_TERMINAL') and not raw.get('CLOCKSOURCE_REFERENCE'),
              'TSC_TERMINAL_MIXED_PROVIDER')
    rows=unique([{k:latency.number(r,k) for k in r} for r in raw['TSC_TERMINAL']],('cpu',))
    refs=unique([{k:latency.number(r,k) for k in r} for r in raw['TSC_REFERENCE']],('cpu','point'))
    E.require(set(rows)=={(i,) for i in range(len(selection['cpus']))},'TSC_TERMINAL_CPU_COVERAGE')
    config=selection['native']['configuration'];expected=set()
    for (cpu,),row in rows.items():
        E.require(row['version']==1 and row['source']==row['epoch']==4 and row['reason']==row['busy']==0
                  and 0<=row['references']<=row['reads']<(1<<64)-1 and row['reads']>0,
                  'TSC_TERMINAL_HEALTH')
        for key in ('frequency','multiplier','origin_counter','origin_ns'):
            E.require(row[key]==config[key],'TSC_TERMINAL_CONFIGURATION')
        E.require(row['last_tsc']>config['origin_counter'] and row['last_ns']==config['origin_ns']+
                  ((row['last_tsc']-config['origin_counter'])*config['multiplier']>>32),'TSC_TERMINAL_CONVERSION')
        if row['references']:
            expected|={(cpu,0),(cpu,1)};previous,current=(refs[(cpu,i)] for i in (0,1))
            E.require(previous['version']==current['version']==1 and previous['epoch']==current['epoch']==4,
                      'TSC_TERMINAL_REFERENCE_EPOCH')
            E.require(row['result']==reference_outcome(previous,current,config['frequency']) and
                      row['result'] in (1,2),'TSC_TERMINAL_REFERENCE_DECISION')
            span=((current['after']-current['before'])*10**9+config['frequency']-1)//config['frequency']
            E.require(row['maximum_reference_ns']==span,'TSC_TERMINAL_REFERENCE_MAXIMUM')
            original=selection['cpus'][cpu]['points'][-1]
            E.require(previous['before']>=original['before'] and current['before']>original['after'],
                      'TSC_TERMINAL_REFERENCE_ORIGIN')
        else:E.require(row['maximum_reference_ns']==0,'TSC_TERMINAL_MISSING_REFERENCE')
    E.require(set(refs)==expected,'TSC_TERMINAL_REFERENCE_COVERAGE')
    return {'status':'PASS','rows':list(rows.values()),'references':list(refs.values()),
            'authority':'Maximum reference and its predecessor only; not the full reference population.',
            'timing_acceptance':False}
