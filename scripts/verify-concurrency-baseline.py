#!/usr/bin/env python3
"""Reduce raw concurrency records; incomplete populations never become zero cost.

Select the KVM policy from the producer revision in the capture manifest.
Use --kvm-reference-policy refine for the current producer, or legacy only
for archived pre-refinement builds. The wire schema is shared. Never infer
the policy from the absence of an outcome or retry a refusal in legacy mode.
"""
import argparse
import collections
import importlib.util
import json
import math
from pathlib import Path
import re
import zlib
from fractions import Fraction
import memory_evidence as E

NAMES = ('wake-churn', 'cpu-batch', 'mixed-priority')
RECORD = re.compile(r'^\[CONCURRENCY\]\[([A-Z]+)\] (.*)$')
FIELDS = {
    'RESULT':'schema workload recorder cpus requested_workers created_workers started_workers completed_workers cancelled_workers cleanup_count retired_workers stable_absence free_inflight begin_ns end_ns status reason',
    'WORKER':'index task_id lifecycle initial_wait class operations batches sleeps checksum slots started completed cleanup wait_errors',
    'SESSION':'schema generation begin_ns end_ns source epoch hpet_period_fs cpus workers events dropped invalid begin_valid end_valid event_capacity account_capacity',
    'CPU':'slot blocking_attempts blocking_completions contended try_attempts try_successes try_failures maximum_distance eligible_ticks gate_skips no_request irq_try_misses accounting_calls intervals interactive_choices normal_choices class_violations',
    'ACCOUNT':'cpu index before_ns after_ns empty_after_ns valid',
    'PACKED':'cpu first count base_ns samples',
    'EVENT':'sequence kind task_id lifecycle wait_generation wake_sequence slot ns aux valid',
    'REFERENCE':'sequence cpu attempt outcome',
    'TSCREFERENCE':'sequence cpu attempt outcome frequency',
    'TSCPOINT':'sequence side before after ticks ns period mode retries valid',
    'REFERENCEPOINT':'sequence side tsc0 ns0 ver0 mul0 shift0 flags0 retry0 stopped0 tsc1 ns1 ver1 mul1 shift1 flags1 retry1 stopped1 ticks ns period mode retries valid',
    'CLOCK':'api_regressions local_regressions clamps retry_exhaustions saturations unknown_cpu corruptions max_lag_ns',
}
SESSION_REFERENCE_FIELDS=FIELDS['SESSION'].replace('events dropped','events references dropped')+' reference_capacity'
KVM_REFERENCE_POLICIES=('refine','legacy')
KVM_ENDPOINT_BUDGET_NS=5_000_000  # Half the 10,000 ppm margin over one second.


def arithmetic_checksum(index,batches):
    """Replay the linear xorshift transform by exact binary exponentiation."""
    mask=(1<<64)-1
    def step(value):
        value^=(value<<13)&mask;value^=value>>7;value^=(value<<17)&mask
        return value
    def apply(columns,value):
        result=0
        while value:
            bit=value & -value;result^=columns[bit.bit_length()-1];value-=bit
        return result
    columns=[step(1<<bit) for bit in range(64)]
    count=8192*(batches+1)  # Includes the one warmup batch before the barrier.
    value=(0x6a09e667f3bcc909+index)&mask
    while count:
        if count&1:value=apply(columns,value)
        columns=[apply(columns,column) for column in columns]
        count>>=1
    return value


def launch_profile(value):
    cpus=value['guest_cpus']
    matches=[row for row in value['qemu_processes'] if row['pid']==value['vm_pid']]
    E.require(len(matches)==1,'measurement launch process identity')
    argv=matches[0]['argv']
    expected={'-machine':'q35','-accel':'kvm','-cpu':'host',
              '-smp':f'{cpus},sockets=1,cores={cpus},threads=1','-m':'2G','-net':'none',
              '-uuid':value['qmp_identity']['uuid']}
    for option,wanted in expected.items():
        E.require(argv.count(option)==1 and argv.index(option)+1<len(argv) and
                  argv[argv.index(option)+1]==wanted,'measurement actual launch option: '+option)
    devices=[argv[i+1] for i,arg in enumerate(argv[:-1]) if arg=='-device']
    E.require(devices==['nec-usb-xhci,id=xhci,msi=on,msix=off','usb-kbd,bus=xhci.0'],
              'measurement actual device profile')


def auxiliary_thread_coverage(value):
    required={value['vm_pid']} | {cpu['thread-id'] for cpu in value['qmp_identity']['cpus']}
    present={row['tid'] for row in value['threads']}
    vanished=value.get('vanished_auxiliary_threads',[])
    E.require(required <= present, 'missing required vCPU or VM main thread')
    E.require(len({row['tid'] for row in vanished})==len(vanished), 'duplicate vanished auxiliary thread')
    for row in vanished:
        E.require(row['tid'] not in required|present and row['errno'] in (2,3) and
            row['reason']=='AUXILIARY_THREAD_EXITED_DURING_SNAPSHOT' and
            value['collection_begin_ns']<=row['collection_begin_ns']<=row['collection_end_ns']<=value['collection_end_ns'],
            'invalid auxiliary thread exclusion')


def reference_boot_binding(workload,selection):
    """The runtime conversion scale must be the one qualified on that CPU."""
    if not workload['recorder']:return
    session=workload['session']
    E.require((session['source'],session['epoch'])==(selection['source'],selection['epoch']),
              'workload clock differs from qualified boot domain')
    boot={row['cpu']:row for row in selection['cpus']}
    for row in workload.get('clock_references',{}).get('rows',[]):
        origin=boot[row['cpu']]['points'][-1]
        if selection['source']==4:
            E.require(row['frequency']==selection['native']['frequency'] and
                      all(point['period']==origin['period'] and point['mode']==origin['mode'] and
                          point['before']>=origin['before'] and point['ns']>=origin['ns']
                          for point in (row['previous'],row['current'])),
                      'native reference predates qualified boot or changes conversion')
            continue
        for point in (row['previous'],row['current']):
            E.require(all(point[key]==int(origin[key]) for key in ('mul0','mul1','shift0','shift1','period','mode')) and
                      point['tsc0']>=int(origin['tsc0']) and point['ns0']>=int(origin['ns0']),
                      'periodic reference predates boot or uses an unqualified conversion/domain')


def environment_authority(directory, info, workloads):
    """Recompute capacity and clock qualification from retained raw inputs."""
    import clocksource_evidence as clock
    import irq_latency_host_authority as host
    import irq_latency_scheduling as scheduling
    cpus = int(info['profile'].split('-smp')[1].split('-')[0])
    names = ['host-before.json']
    names += [f'host-command-{n}-{side}.json' for n in (1,2,3) for side in ('before','after')]
    names += ['host-after.json']
    samples = [json.loads((directory/name).read_text()) for name in names]
    capacities = []; reasons = []
    for value in samples:
        auxiliary_thread_coverage(value)
        launch_profile(value)
        E.require(value['guest_cpus'] == cpus and value['kvm_open'] == 'PASS' and
                  value['qmp_identity']['uuid'] == info['vm_id'] and not value['placement_changed'],
                  'measurement host/VM/placement identity')
        usable, capacity = host.effective_capacity(value['affinity'],value['online'],value['cgroup']['ancestors'])
        E.require(usable == value['usable_cpus'] and capacity == Fraction(value['capacity_numerator'],value['capacity_denominator']) and
                  value['capacity_sufficient'] == (capacity >= cpus), 'recorded host capacity disagrees with raw controls')
        for thread in value['threads']:
            _, available = host.effective_capacity(thread['affinity'],value['online'],thread['cgroup']['ancestors'])
            capacities.append(available)
        capacities.append(capacity)
        if len(value['qemu_processes']) != 1 or value['qemu_processes'][0]['pid'] != value['vm_pid']:
            reasons.append('OTHER_QEMU_PROCESS_PRESENT')
    corroboration = scheduling.verify(samples)
    if min(capacities) < cpus: reasons.append('HOST_OVERSUBSCRIBED')
    for interval in corroboration['intervals']:
        for group in interval['cgroups'].values():
            counters = group['cpu.stat']
            if counters['status'] == 'AVAILABLE' and counters['delta'].get('nr_throttled',0):
                reasons.append('HOST_CPU_QUOTA_THROTTLING')
    selection = clock.boot((directory/'qemu-serial.log').read_text(),cpus)
    uncertainty = None
    if selection['source'] == 2:
        lower = max(int(c['preparation']['lower']) for c in selection['cpus'])
        upper = min(int(c['preparation']['upper']) for c in selection['cpus'])
        uncertainty = {'common_offset_lower_ns':lower,'common_offset_upper_ns':upper,
                       'interval_width_ns':upper-lower,
                       'meaning':'Boot qualification bound; not proof of zero cross-CPU skew at every event.'}
    for workload in workloads:
        if not workload['recorder']: continue
        session = workload['session']
        reference_boot_binding(workload,selection)
        if workload['clock_health']['clamps']:
            reasons.append('PUBLIC_CLOCK_CLAMP_OBSERVED')
        if workload.get('clock_references',{}).get('resumed_groups'):
            reasons.append('PERIODIC_REFERENCE_RESUMPTION')
    reasons = sorted(set(reasons))
    return {'status':'QUALIFIED' if not reasons else 'NOT_AUTHORITATIVE','reasons':reasons,
            'minimum_effective_capacity':{'numerator':min(capacities).numerator,'denominator':min(capacities).denominator},
            'guest_cpus':cpus,'provider':{1:'HPET',2:'KVM_PVCLOCK',4:'NATIVE_TSC'}[selection['source']],
            'clock_qualification':selection,'cross_cpu_precision':uncertainty,
            'clock_resolution':'HPET period is retained in every session; KVM conversion and reference brackets are retained at boot.',
            'scheduling_corroboration':corroboration,
            'host_sample_sha256':{name:E.sha(directory/name) for name in names},
            'limitation':'Aggregate host pressure/runqueue delays are disclosed. No individual guest interval is corrected or attributed to a host pause.'}


def distribution(values, *, applicable=True, reason=None):
    ordered = sorted(values)
    return {'unit':'ns','samples':len(values),'minimum':min(values) if values else None,
            'median':ordered[math.ceil(.5*len(values))-1] if values else None,
            'p95':ordered[math.ceil(.95*len(values))-1] if values else None,
            'p99':ordered[math.ceil(.99*len(values))-1] if values else None,
            'maximum':max(values) if values else None,'quantile_method':'nearest-rank',
            'status':'OBSERVED' if values else 'INCONCLUSIVE_COVERAGE' if applicable else 'NOT_APPLICABLE',
            'reason':reason if not values else None}


def measured_interval(values, population, boundary, **options):
    return dict(distribution(values,**options),population=population,
                observation_boundary=boundary,clock_validity='VALID_ENDPOINTS_IN_SESSION_DOMAIN',
                dropped_samples=0,invalid_samples=0)


def records(lines):
    result = collections.defaultdict(list)
    account_formats=set()
    for line in lines:
        if '[CONCURRENCY]' not in line: continue
        m = RECORD.fullmatch(line)
        E.require(m is not None, 'truncated or interleaved concurrency record')
        E.require(m[1] in FIELDS, 'unknown concurrency record kind')
        row = {}
        for item in m[2].split(' '):
            pair = item.split('=')
            E.require(len(pair) == 2 and pair[0] and pair[1] and pair[0] not in row,
                      'concurrency field missing or duplicated')
            key, value = pair
            if m[1]=='REFERENCEPOINT' and key in ('shift0','shift1'):
                E.require(re.fullmatch(r'0|-?[1-9][0-9]*',value) and -64<int(value)<64,
                          'invalid concurrency signed reference shift')
            elif key not in ('workload','status','reason','samples'):
                E.require(re.fullmatch(r'0|[1-9][0-9]*',value) and int(value) < 1<<64,
                          'invalid concurrency unsigned field')
            row[key] = int(value) if value.isdecimal() or key in ('shift0','shift1') else value
        expected=SESSION_REFERENCE_FIELDS if m[1]=='SESSION' and row.get('schema') in (3,4,5) else FIELDS[m[1]]
        if m[1]=='CPU' and len(result['SESSION'])==1 and result['SESSION'][0]['schema']==5:
            expected += ' decision_ticks'
        E.require(list(row) == expected.split(), 'concurrency record field order/set differs')
        if m[1] in ('PACKED','ACCOUNT'):account_formats.add(m[1])
        if m[1] == 'PACKED':
            E.require(1 <= row['count'] <= 16 and row['first'] % 16 == 0,
                      'packed accounting geometry')
            groups=row['samples'].split(';')
            E.require(len(groups)==row['count'],'packed accounting count or truncation')
            previous=row['base_ns']; mask=(1<<64)-1
            for offset,group in enumerate(groups):
                fields=group.split(',')
                E.require(len(fields)==4 and all(re.fullmatch(r'0|[1-9a-f][0-9a-f]{0,15}',v) for v in fields),
                          'packed accounting hexadecimal fields')
                delta,cost,empty,valid=map(lambda v:int(v,16),fields)
                E.require(valid in (0,1) and (offset!=0 or delta==0),'packed accounting origin or validity')
                before=(previous+delta)&mask;after=(before+cost)&mask
                result['ACCOUNT'].append({'cpu':row['cpu'],'index':row['first']+offset,
                    'before_ns':before,'after_ns':after,'empty_after_ns':(after+empty)&mask,'valid':valid})
                previous=before
        result[m[1]].append(row)
    E.require(set(result) <= set(FIELDS),
              'unknown concurrency record kind')
    E.require(len(account_formats)<=1,'mixed accounting encodings')
    return result


def reference_interval(previous,current):
    """Use native point validity and the C controller's exact integer bounds."""
    import clocksource_evidence as clock
    for point in (previous,current):
        clock.point({key:str(value) for key,value in point.items()})
        E.require(point['stopped0'] in (0,1) and point['stopped1'] in (0,1),
                  'reference notification is not boolean')
    E.require(all(previous[k]==current[k] for k in ('period','mode','mul0','shift0')) and
              previous['ticks']<current['ticks'] and previous['ns']<current['ns'] and
              previous['tsc1']<current['tsc0'] and previous['ns1']<current['ns0'],
              'reference changed domain/scale or moved backward')
    delta=current['ns']-previous['ns'];uncertainty=2*((previous['period']+999999)//1000000)
    E.require(delta>uncertainty,'reference elapsed interval is below HPET uncertainty')
    high=delta+uncertainty;low=delta-uncertainty
    lower=high-high//100;upper=low+low//100
    minimum=current['ns0']-previous['ns1'];maximum=current['ns1']-previous['ns0']
    classification=1 if minimum>=lower and maximum<=upper else \
        2 if lower<=upper and maximum>=lower and minimum<=upper else 3
    return {'classification':classification,'hpet_delta_ns':delta,
            'possible_minimum_ns':minimum,'possible_maximum_ns':maximum,
            'required_minimum_ns':lower,'required_maximum_ns':upper}


def reference_resume(previous,current):
    reference_interval(previous,current)
    E.require(current['stopped0']==1 and current['stopped1']==0,
              'resumed reference lacks the completed notification boundary')
    delta=current['tsc1']-previous['tsc0'];shift=previous['shift0']
    shifted=delta<<shift if shift>=0 else delta>>-shift
    E.require(shifted<1<<64,'resumed reference counter conversion overflow')
    duration=(shifted*previous['mul0'])>>32
    maximum=duration+(duration+99)//100+2*((previous['period']+999999)//1000000)
    E.require(maximum<1<<64 and current['ns1']-previous['ns0']<=maximum and
              current['ns']-previous['ns']<=maximum,'resumed reference exceeds qualified local-counter bound')


def reference_observations(rows,session,cpus,*,kvm_reference_policy='refine'):
    """Every admitted acquisition drains as a complete per-CPU attempt group."""
    E.require(kvm_reference_policy in KVM_REFERENCE_POLICIES,'unknown KVM reference policy')
    if session['source']==4:
        import tsc_current as scope
        import tsc_evidence as native
        E.require(scope.enabled() and not rows['REFERENCE'] and not rows['REFERENCEPOINT'],
                  'native reference requires source-bound domain and distinct raw records')
        return native.reference_population(rows['TSCREFERENCE'],rows['TSCPOINT'],session,cpus)
    E.require(not rows['TSCREFERENCE'] and not rows['TSCPOINT'],'native reference in historical provider')
    headers=rows['REFERENCE'];points=rows['REFERENCEPOINT']
    if session['schema']<3:
        E.require(not headers and not points,'historical schema contains unsupported reference records')
        return {'status':'UNAVAILABLE','reason':'Historical recorder did not retain periodic reference attempts.'}
    E.require(session['reference_capacity']==512 and 0<=session['references']<=512 and
              [r['sequence'] for r in headers]==list(range(session['references'])),
              'missing/duplicate/overflow reference acquisition')
    E.require([(p['sequence'],p['side']) for p in points]==
              [(i,side) for i in range(session['references']) for side in (0,1)],
              'missing/duplicated/interleaved reference endpoints')
    if session['source']==1:
        E.require(not headers,'KVM reference recorded in HPET domain')
        return {'status':'NOT_APPLICABLE','samples':0,'reason':'HPET provider has no KVM periodic reference acquisition.'}
    pending={};accepted={};groups=collections.Counter();uncertain=collections.Counter();result=[];resumed=0
    refined=collections.Counter()
    facts=lambda p:{k:v for k,v in p.items() if k not in ('sequence','side')}
    for r in headers:
        cpu=r['cpu'];attempt=r['attempt'];outcome=r['outcome']
        E.require(0<=cpu<cpus and 1<=attempt<=4 and outcome in (1,2,5,6),
                  'failed reference hidden in successful session or invalid CPU/attempt')
        previous,current=points[2*r['sequence']:2*r['sequence']+2]
        interval=reference_interval(previous,current)
        E.require(previous['period']==current['period']==session['hpet_period_fs'],
                  'reference HPET period differs from session')
        if cpu in pending:
            last=pending[cpu]
            E.require(attempt==last['attempt']+1 and facts(previous)==facts(last['previous']) and
                      current['tsc0']>last['current']['tsc1'] and current['ns0']>last['current']['ns1'],
                      'reference retry replaced predecessor, duplicated or reused rejected endpoints')
        else:
            E.require(attempt==1,'reference acquisition lacks its first attempt')
            if cpu in accepted:
                E.require(facts(previous)==facts(accepted[cpu]),'unobserved reference transition within session')
        width=current['ns1']-current['ns0']
        if outcome==5:
            reference_resume(previous,current);resumed+=1
        else:
            # Refinement defers a valid comparison, never a mismatch.
            # On the fourth attempt the original rate verdict is final.
            expected=interval['classification']
            if (kvm_reference_policy=='refine' and expected==1 and
                    attempt<4 and width>KVM_ENDPOINT_BUDGET_NS):
                expected=6
            E.require(current['stopped0']==current['stopped1']==0 and outcome==expected,
                      'reference refinement disagrees with acquisition policy' if 6 in (outcome,expected)
                      else 'reference outcome disagrees with unchanged rate predicate')
        if outcome in (2,6):
            E.require(attempt<4,'exhausted uncertain reference hidden by session success')
            if outcome==2:uncertain[cpu]+=1
            else:refined[cpu]+=1
            pending[cpu]={'attempt':attempt,'previous':previous,'current':current}
        else:
            pending.pop(cpu,None);accepted[cpu]=current;groups[cpu]+=1
        result.append(dict(r,interval=interval,previous=previous,current=current,current_bracket_ns=width))
    E.require(not pending,'reference writer did not finish its admitted acquisition before export')
    if session['end_ns']-session['begin_ns']>=2000000000:
        E.require(set(groups)==set(range(cpus)),'missing periodic reference CPU coverage during sustained observation')
    report={'status':'VERIFIED','samples':len(headers),'completed_groups':sum(groups.values()),
            'uncertain_rejected_acquisitions':sum(uncertain.values()),'resumed_groups':resumed,
            'per_cpu':[{'cpu':cpu,'completed_groups':groups[cpu],'uncertain_rejected':uncertain[cpu]} for cpu in range(cpus)],
            'rows':result,'maximum_attempts':4,'tolerance_ppm':10000,
            'accepted_brackets':distribution([r['current_bracket_ns'] for r in result if r['outcome']==1],
                applicable=False,reason='No periodic running-rate acquisition completed in this observation.'),
            'uncertain_brackets':distribution([r['current_bracket_ns'] for r in result if r['outcome']==2],
                applicable=False,reason='No uncertain periodic acquisition was observed.'),
            'dropped_samples':0,'invalid_samples':0,
            'population':'Periodic KVM reference groups admitted while the recorder is open; admitted writers drain after close.',
            'exclusions':'Bootstrap and notified-resume acquisitions outside the periodic path are separate populations. Internal snapshot retries are retained as endpoint counters, not individual periodic attempts.',
            'timing_correction_applied':False}
    # Keep receipts identical for recordings without a refinement attempt.
    if refined:
        report.update(refined_acquisitions=sum(refined.values()),endpoint_budget_ns=KVM_ENDPOINT_BUDGET_NS,
                      refined_brackets=distribution([r['current_bracket_ns'] for r in result if r['outcome']==6]))
        for row in report['per_cpu']:
            row['refined']=refined[row['cpu']]
    return report


def verify_recording_storage(session, *, measurement_plan=False, workload_event_capacity=32768):
    # Capacity is a source-bound contract, never inferred from the producer's
    # advertised size. Historical contracts retain their exact earlier bound.
    capacity = 65536 if __import__('task_state_current').enabled() else 8192
    E.require(workload_event_capacity in (32768, 65536), 'unsupported workload event storage')
    if measurement_plan:
        E.require(session['schema'] == 5 and session['cpus'] == 24 and capacity == 65536,
                  'unexpected measurement plan storage profile')
    E.require(session['dropped'] == session['invalid'] == 0 and
              session['event_capacity'] == (65536 if measurement_plan else workload_event_capacity) and
              session['account_capacity'] == capacity and
              session['events'] <= session['event_capacity'], 'observer overflow/drop/invalid admission')


def reduce_workload(lines, name, cpus, recorder, wake_batches=1, *, measurement_plan=False,
                    workload_event_capacity=32768,kvm_reference_policy='refine'):
    E.require(wake_batches in (1,32), 'unsupported wake geometry')
    rows = records(lines)
    E.require(name in NAMES and 1 <= cpus <= 32, 'unsupported workload topology')
    E.require(len(rows['RESULT']) == len(rows['CLOCK']) == 1, 'workload result/clock framing')
    r = rows['RESULT'][0]; normal = min(4,cpus)
    requested = 4*cpus if name == 'wake-churn' else normal if name == 'cpu-batch' else normal+cpus
    E.require((r['schema'],r['workload'],r['cpus'],r['recorder'],r['status'],r['reason']) ==
              (1,name,cpus,int(recorder),'PASS','none'), 'workload failed or wrong role')
    for field in ('requested_workers','created_workers','started_workers','completed_workers','cleanup_count','retired_workers'):
        E.require(r[field] == requested, 'incomplete worker lifecycle: '+field)
    E.require(r['cancelled_workers'] == r['free_inflight'] == 0 and r['stable_absence'] >= 3,
              'worker cancellation or retirement incomplete')
    E.require(0 < r['begin_ns'] < r['end_ns'], 'invalid workload interval')
    workers = rows['WORKER']
    E.require([w['index'] for w in workers] == list(range(requested)), 'worker record coverage/order')
    cohort = {}; total_ops = 0; slots = set()
    for w in workers:
        key = (w['task_id'],w['lifecycle'])
        E.require(key not in cohort and min(key) > 0 and w['initial_wait'] > 0, 'duplicate/invalid task lifecycle')
        cohort[key] = w
        klass = int(not (name == 'mixed-priority' and w['index'] >= normal))
        E.require(w['class'] == klass and w['started'] == w['completed'] == w['cleanup'] == 1 and
                  w['wait_errors'] == 0, 'worker class or cleanup/operation failure')
        E.require(w['batches'] > 0 and w['operations'] == w['batches']*8192 and
                  0 < w['slots'] < 1 << cpus, 'worker operation or participating-slot accounting')
        E.require(w['checksum']==arithmetic_checksum(w['index'],w['batches']),
                  'worker checksum disagrees with the deterministic operation count')
        if name == 'wake-churn': E.require(w['batches'] == 64*wake_batches and w['sleeps'] == 64, 'fixed wake work differs')
        else: E.require(w['sleeps'] == (w['batches'] if klass == 0 else 0), 'periodic cohort sleep count')
        slots.update(i for i in range(cpus) if w['slots'] & (1<<i)); total_ops += w['operations']
    clock = rows['CLOCK'][0]
    for key in ('api_regressions','local_regressions','retry_exhaustions','saturations','unknown_cpu','corruptions'):
        E.require(clock[key] == 0, 'workload clock-health fault: '+key)
    result = {'workload':name,'functional_status':'PASS','workers':requested,'operations':total_ops,
              'elapsed_ns':r['end_ns']-r['begin_ns'],'worker_participating_slots':sorted(slots),
              'worker_rows':workers,'clock_health':clock,'recorder':bool(recorder)}
    if not recorder:
        E.require(not any(rows[k] for k in ('SESSION','CPU','ACCOUNT','PACKED','EVENT','REFERENCE','REFERENCEPOINT','TSCREFERENCE','TSCPOINT')), 'recorder linked/enabled in control role')
        result['internal_metrics'] = {'status':'UNAVAILABLE','reason':'Recorder compiled out; ordinary workload counters only.'}
        return result
    E.require(len(rows['SESSION']) == 1, 'missing or duplicated session')
    s = rows['SESSION'][0]
    native=s['source']==4 and s['schema'] in (4,5) and __import__('tsc_current').enabled()
    local_accounting=s['schema']==5 and __import__('registry_accounting_current').enabled()
    E.require((s['schema'] in (1,2,3) or native or local_accounting) and s['generation'] > 0 and s['cpus'] == cpus and s['workers'] == requested,
              'observation session identity')
    E.require(s['schema']!=5 or local_accounting, 'CPU-local accounting contract unavailable')
    account_boundary=('Immediately around the owner CPU accounting call before the queue trylock or gate decision.'
                      if local_accounting else 'Immediately around scheduler_account_cpu_locked after scheduler trylock succeeds.')
    E.require(bool(rows['PACKED']) == (s['schema']>=2), 'session accounting encoding differs')
    E.require(s['begin_valid'] == s['end_valid'] == 1 and 0 < s['begin_ns'] < s['end_ns'] and
              (s['source'] in (1,2) or native) and s['epoch'] == s['source'] and s['hpet_period_fs'] > 0,
              'unqualified session clock/domain')
    verify_recording_storage(s, measurement_plan=measurement_plan,
                             workload_event_capacity=workload_event_capacity)
    clock_references=reference_observations(rows,s,cpus,kvm_reference_policy=kvm_reference_policy)
    E.require([c['slot'] for c in rows['CPU']] == list(range(cpus)), 'missing or duplicated accounting CPU')
    accounts = collections.defaultdict(list)
    for sample in rows['ACCOUNT']:
        E.require(0 <= sample['cpu'] < cpus, 'accounting sample CPU')
        accounts[sample['cpu']].append(sample)
    cost = []; empty = []; cpu_results = []
    for c in rows['CPU']:
        E.require(c['blocking_attempts'] == c['blocking_completions'] and
                  c['try_attempts'] == c['try_successes']+c['try_failures'] and
                  c['contended'] <= c['blocking_completions'] and c['maximum_distance'] < cpus,
                  'scheduler-lock outcome reconciliation')
        E.require(c['eligible_ticks'] == c['gate_skips']+c['no_request']+c['irq_try_misses']+
                  c['decision_ticks' if local_accounting else 'accounting_calls'],
                  'tick outcome missing or double counted')
        if local_accounting:
            E.require(c['accounting_calls']==c['eligible_ticks'], 'CPU-local accounting lost an eligible tick')
        E.require(c['accounting_calls'] == c['intervals'] <= s['account_capacity'] and
                  c['class_violations'] == 0, 'accounting coverage or existing class selection violation')
        raw = accounts[c['slot']]
        E.require([x['index'] for x in raw] == list(range(c['intervals'])), 'accounting interval coverage/order')
        local_cost = []; local_empty = []
        for x in raw:
            E.require(x['valid'] == 1 and 0 < x['before_ns'] <= x['after_ns'] <= x['empty_after_ns'],
                      'invalid/backward accounting clock endpoint')
            local_cost.append(x['after_ns']-x['before_ns']);local_empty.append(x['empty_after_ns']-x['after_ns'])
        cost += local_cost; empty += local_empty
        cpu_results.append(dict(c,accounting=measured_interval(local_cost,
            'IRQ-originated accounting calls on CPU '+str(c['slot']),
            account_boundary),
            empty_bracket=measured_interval(local_empty,'Matched local empty brackets on CPU '+str(c['slot']),
            'Accounting end read through the immediately following pinned clock read.')))
    E.require(cost, 'no actual IRQ accounting intervals')
    events = rows['EVENT']; E.require([e['sequence'] for e in events] == list(range(s['events'])), 'missing/duplicate/truncated task events')
    previous = {}; migrations = []; placements = 0; same = 0; wakes = {}; obsolete = 0
    for event in events:
        key = (event['task_id'],event['lifecycle'])
        E.require(key in cohort and 0 <= event['slot'] < cpus and event['valid'] == 1 and event['ns'] > 0,
                  'task event identity/CPU/clock mismatch')
        identity = (*key,event['wait_generation'],event['wake_sequence'])
        if event['kind'] == 1:
            E.require(identity not in wakes and event['wait_generation'] > cohort[key]['initial_wait'] and
                      event['aux'] & 255 in (1,2), 'duplicate, cancelled or invalid wake winner')
            wakes[identity] = {'wake':event}
        elif event['kind'] == 2:
            if key not in previous: placements += 1
            elif previous[key]['slot'] == event['slot']: same += 1
            else: migrations.append({'task':list(key),'previous':previous[key]['sequence'],'next':event['sequence'],
                                     'from':previous[key]['slot'],'to':event['slot']})
            previous[key] = event
            if identity in wakes and 'handoff' not in wakes[identity] and 'resume' not in wakes[identity]:
                wakes[identity]['handoff'] = event
        elif event['kind'] == 3:
            E.require(identity in wakes and 'resume' not in wakes[identity], 'resume without unique causal wake')
            pair = wakes[identity]
            E.require('handoff' in pair or pair['wake']['aux'] >> 8,
                      'worker resume precedes the first completed handoff')
            if 'handoff' in pair:
                E.require(pair['handoff']['ns'] <= event['ns'],
                          'worker resume timestamp precedes the first completed handoff')
            wakes[identity]['resume'] = event
        elif event['kind'] == 4: obsolete += 1
        else: raise ValueError('unknown task event')
    E.require(set(previous)==set(cohort), 'missing completed-handoff history for a registered worker')
    E.require(len(wakes) == sum(w['sleeps'] for w in workers), 'wake population does not reconcile to actual worker waits')
    populations = {(boundary,remote):[] for boundary in ('handoff','resume') for remote in (False,True)}
    deferred = 0
    for identity, pair in wakes.items():
        E.require('resume' in pair, 'outstanding wake at session close')
        wake = pair['wake']; deferred += bool(wake['aux'] >> 8)
        if 'handoff' not in pair: E.require(wake['aux'] >> 8, 'wake lacks completed handoff without deferred-ready transition')
        for boundary in ('handoff','resume'):
            if boundary not in pair: continue
            end = pair[boundary]
            E.require(end['ns'] >= wake['ns'] and end['sequence'] > wake['sequence'], 'backward or noncausal wake endpoint')
            populations[boundary,wake['slot'] != end['slot']].append(end['ns']-wake['ns'])
    applicability = name != 'cpu-batch'
    metrics = {f'wake_to_{boundary}_{"remote" if remote else "local"}':measured_interval(values,
        ('Different' if remote else 'Same')+' wake-source and '+
        ('completed-handoff' if boundary=='handoff' else 'worker-resume')+
        ' slots, registered worker lifecycles.',
        'Successful wait transition to '+('completed physical handoff on destination stack.' if boundary=='handoff'
        else 'worker observation immediately after the sleep API returns.'),applicable=applicability,
        reason='CPU-only workload has no waits.' if not applicability else 'No sample in this population.')
        for (boundary,remote),values in populations.items()}
    coverage = True
    if name == 'wake-churn':
        coverage = bool(populations['handoff',True] and populations['resume',True] and
                        migrations and sum(c['contended'] for c in rows['CPU']))
    if name == 'mixed-priority':
        coverage = bool(wakes and sum(c['interactive_choices'] for c in rows['CPU']) and sum(c['normal_choices'] for c in rows['CPU']))
    elapsed = s['end_ns']-s['begin_ns']
    result.update(session=s,metrics=metrics,clock_references=clock_references,
                  accounting=measured_interval(cost,'All actual IRQ accounting invocations across discovered CPUs.',
                    account_boundary),
                  empty_bracket=measured_interval(empty,'One matched local empty bracket per accounting interval.',
                    'Accounting end read through the immediately following pinned clock read.'),cpus=cpu_results,
                  migrations={'count':len(migrations),'elapsed_ns':elapsed,'per_second':len(migrations)*1e9/elapsed,
                              'first_observed_placements':placements,'same_cpu_resumptions':same,'transitions':migrations,
                              'completed_handoffs':placements+same+len(migrations),
                              'retired_workers':r['retired_workers'],'truncated_events':0,
                              'history_before_session':'UNOBSERVED_WARMUP',
                              'history':'Consecutive completed handoffs since start-barrier release. First observed placement is not a lifecycle-first placement or a migration.'},
                  wake_reconciliation={'successful':len(wakes),'obsolete':obsolete,'cancelled':0,'deferred_ready':deferred,'outstanding':0},
                  coverage_status='PASS' if coverage else 'INCONCLUSIVE_COVERAGE',
                  timing_authority='REQUIRES_HOST_AND_BOOT_CLOCK_QUALIFICATION')
    return result


def serial_capture(path,cpus,recorder,wake_batches=1,*,kvm_reference_policy='refine'):
    """Replay real serial bytes without pretending that a log authenticates hardware."""
    import clocksource_evidence as clock
    data=path.read_bytes()
    E.require(data.endswith(b'\n'),'serial capture ends in a partial line')
    lines=data.decode('utf-8',errors='strict').splitlines()
    E.require(not any(marker in line for line in lines for marker in
        ('[KERNEL][PANIC]','[PANIC]','[EXCEPTION]','[HARNESS][FRAME] REJECT','[HARNESS][REPLAY]')),
        'serial capture contains a fault, rejected frame or replay')
    records=[];cursor=0
    for sequence,name in enumerate(NAMES,1):
        payload='concurrency '+name
        crc=f'{zlib.crc32(payload.encode())&0xffffffff:08x}'
        accepted=[i for i,line in enumerate(lines) if line==
            f'[HARNESS][FRAME] ACCEPT seq={sequence} crc={crc} len={len(payload)}']
        begin=[i for i,line in enumerate(lines) if line==f'[HARNESS][BEGIN] seq={sequence}']
        end=[i for i,line in enumerate(lines) if line==f'[HARNESS][END] seq={sequence} status=0']
        E.require(len(accepted)==len(begin)==len(end)==1 and cursor<=accepted[0]<begin[0]<end[0],
                  'serial capture frame identity/order/status differs')
        segment=lines[begin[0]+1:end[0]]
        E.require(not any('[HARNESS]' in line for line in segment),'nested or interleaved serial frame')
        records.append(reduce_workload(segment,name,cpus,recorder,wake_batches,
                                       kvm_reference_policy=kvm_reference_policy))
        cursor=end[0]+1
    E.require(sum('[HARNESS][BEGIN]' in line for line in lines)==3 and
              sum('[HARNESS][END]' in line for line in lines)==3 and
              sum('[HARNESS][FRAME] ACCEPT' in line for line in lines)==3,
              'serial capture contains missing or additional commands')
    selection=clock.boot(data.decode('utf-8'),cpus)
    for row in records:
        reference_boot_binding(row,selection)
    return {'schema':1,'status':'SERIAL_CONSISTENCY_VERIFIED','serial_sha256':E.sha(path),
            'clock_qualification':selection,'workloads':records,
            'physical_execution_authority':'NOT_ESTABLISHED_BY_LOG_REPLAY',
            'required_external_binding':'Maintainer capture receipt, hardware configuration and exact candidate/payload identities.'}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('serial',type=Path)
    kind=parser.add_mutually_exclusive_group(required=True)
    kind.add_argument('--workload',choices=NAMES)
    kind.add_argument('--capture',action='store_true',help='Replay all three framed commands from a complete real serial log.')
    parser.add_argument('--cpus',type=int,required=True)
    parser.add_argument('--control',action='store_true')
    parser.add_argument('--wake-batches',type=int,choices=(1,32),default=1)
    parser.add_argument('--kvm-reference-policy',choices=KVM_REFERENCE_POLICIES,default='refine',
                        help='Bind to the identified producer. Use legacy only for pre-refinement archives.')
    args = parser.parse_args()
    policy=dict(kvm_reference_policy=args.kvm_reference_policy)
    result=serial_capture(args.serial,args.cpus,not args.control,args.wake_batches,**policy) if args.capture else \
        reduce_workload(args.serial.read_text().splitlines(),args.workload,args.cpus,not args.control,args.wake_batches,**policy)
    print(json.dumps(result,indent=2))

if __name__ == '__main__': main()
