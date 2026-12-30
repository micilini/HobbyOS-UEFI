"""Replay one explicitly authorized native-clock placement diagnostic."""
import copy
import json
from pathlib import Path
import memory_evidence as E
import per_cpu_evidence as V
import host_tickless_placement as P


def read(path):return json.loads(Path(path).read_text())


def start_barrier(boot,launch,application,events):
    """Bind the paused process and the recorded sole release to its placement."""
    E.require(boot['vm_id']==launch['vm_id']==application['vm_id'] and
              boot['pid']==application['vm_lifetime'][0] and
              P.lifetime(boot['process_stat'])==tuple(application['vm_lifetime']),
              'TSC_PLACEMENT_START_IDENTITY')
    E.require(launch['argv'].count('-S')==1 and
              application['completed_ns']<boot['observed_ns'],
              'TSC_PLACEMENT_START_ORDER')
    sent=[r for r in events if r['direction']=='send']
    E.require([r['message'].get('execute') for r in sent]==
              ['qmp_capabilities','query-uuid','query-status','cont'] and
              len({r['message']['id'] for r in sent})==4,
              'TSC_PLACEMENT_START_COMMANDS')
    previous=boot['observed_ns']
    responses=[]
    for request in sent:
        answers=[r for r in events if r['direction']=='receive' and
                 r['message'].get('id')==request['message']['id']]
        E.require(len(answers)==1 and 'return' in answers[0]['message'] and
                  'error' not in answers[0]['message'],'TSC_PLACEMENT_START_RESPONSE')
        begin=int(request['host_monotonic']*10**9)
        end=int(answers[0]['host_monotonic']*10**9)
        E.require(previous<=begin<=end,'TSC_PLACEMENT_START_CHRONOLOGY')
        previous=end;responses.append(answers[0]['message']['return'])
    E.require(responses[1]['UUID']==boot['vm_id'],'TSC_PLACEMENT_START_UUID')
    E.require(responses[2]['running'] is False and responses[2]['status'] in ('prelaunch','paused'),
              'TSC_PLACEMENT_ALREADY_RAN')
    E.require(responses[3]=={},'TSC_PLACEMENT_RELEASE_FAILED')
    return {'status':'PASS','release_begin_ns':int(sent[3]['host_monotonic']*10**9),
            'release_end_ns':previous,'vm_id':boot['vm_id'],
            'scope':'Owned task threads placed before the only recorded guest start.'}


def start_controls(boot,launch,application,events):
    positive=start_barrier(boot,launch,application,events);cases=[]
    def reply(rows,command):
        key=next(r['message']['id'] for r in rows if r['direction']=='send' and
                 r['message']['execute']==command)
        return next(r['message']['return'] for r in rows if r['direction']=='receive' and
                    r['message'].get('id')==key)
    mutations=[
        ('foreign-vm','TSC_PLACEMENT_START_IDENTITY',lambda b,l,a,e:b.update(vm_id='foreign')),
        ('recycled-pid','TSC_PLACEMENT_START_IDENTITY',lambda b,l,a,e:a['vm_lifetime'].__setitem__(1,a['vm_lifetime'][1]+1)),
        ('unpaused-launch','TSC_PLACEMENT_START_ORDER',lambda b,l,a,e:l['argv'].remove('-S')),
        ('late-placement','TSC_PLACEMENT_START_ORDER',lambda b,l,a,e:a.update(completed_ns=b['observed_ns']+1)),
        ('wrong-qmp-vm','TSC_PLACEMENT_START_UUID',lambda b,l,a,e:reply(e,'query-uuid').update(UUID='other')),
        ('already-running','TSC_PLACEMENT_ALREADY_RAN',lambda b,l,a,e:reply(e,'query-status').update(running=True)),
        ('extra-command','TSC_PLACEMENT_START_COMMANDS',lambda b,l,a,e:e.append(copy.deepcopy(next(r for r in e if r['direction']=='send')))),
        ('extra-response','TSC_PLACEMENT_START_RESPONSE',lambda b,l,a,e:e.append(copy.deepcopy(next(r for r in e if r['direction']=='receive' and 'id' in r['message'])))),
        ('missing-release','TSC_PLACEMENT_START_COMMANDS',lambda b,l,a,e:e.__setitem__(slice(None),[r for r in e if not(r['direction']=='send' and r['message'].get('execute')=='cont')])),
        ('time-reversed','TSC_PLACEMENT_START_CHRONOLOGY',lambda b,l,a,e:next(r for r in e if r['direction']=='send').update(host_monotonic=0))]
    for name,reason,mutation in mutations:
        b,l,a,e=map(copy.deepcopy,(boot,launch,application,events));mutation(b,l,a,e)
        try:start_barrier(b,l,a,e)
        except ValueError as error:E.require(str(error)==reason,'TSC_PLACEMENT_CONTROL_CAUSE: '+name)
        else:raise ValueError('TSC_PLACEMENT_FALSE_ACCEPTANCE: '+name)
        cases.append({'name':name,'rejection':reason})
    return {'status':'PASS','positive':positive,'negative_controls':cases,'new_vm_boots':0}


def verify(evidence):
    evidence=Path(evidence);selection=read(evidence/'native-statistics-placement.json')
    E.require(selection['schema']==1 and selection['new_boots']==1 and
              selection['directory']=='native-statistics-placement' and
              selection['timing_acceptance'] is False,'TSC_PLACEMENT_SELECTION')
    directory=evidence/selection['directory']
    for name,digest in selection['inputs'].items():
        E.safe(name);E.require(E.sha(directory/name)==digest,'TSC_PLACEMENT_INPUT: '+name)
    proposal=read(directory/'proposal.json');auth=read(directory/'authorization.json')
    E.require(auth['approved'] is True and auth['new_boots']==proposal['new_boots']==1 and
              auth['scope']=='OWNED_QEMU_THREADS_ONLY' and
              auth['proposal_sha256']==E.sha(directory/'proposal.json') and
              auth['executor_sha256']==E.sha(directory/'execute.py'),
              'TSC_PLACEMENT_AUTHORIZATION')
    candidate=evidence/'candidates/lock-observed-workloads'
    E.require(proposal['runtime_build']==E.identity(E.manifest()) and
              proposal['candidate_id']==E.sha(candidate/'candidate.json') and
              proposal['elf_sha256']==E.sha(candidate/'kernel.elf') and
              proposal['image_sha256']==E.sha(candidate/'hobbyos.img'),
              'TSC_PLACEMENT_CANDIDATE')
    original=evidence/'native-clock-statistics/q35-kvm-smp8-1'
    E.require(proposal['historical_serial_sha256']==E.sha(original/'qemu-serial.log'),
              'TSC_PLACEMENT_ORIGINAL_HISTORY')
    envelope=V.module('verify-device-mapping-cache').envelope(original,proposal['commands'],8)
    import clocksource_evidence
    refusal=clocksource_evidence.boot(envelope['serial'],8)
    E.require(refusal['source']!=4 and refusal['native']['status']=='REJECTED_NATIVE_SOURCE',
              'TSC_PLACEMENT_ORIGINAL_REFUSAL')
    capture=directory/'native-clock-statistics/q35-kvm-smp8-1'
    raw=read(capture/'result.json');boot=read(capture/'boot-receipt.json');launch=read(capture/'launch.json')
    old=read(original/'result.json')
    E.require(raw['vm_id']!=old['vm_id'] and raw['boot_id']!=old['boot_id'],
              'TSC_PLACEMENT_DUPLICATE_VM')
    E.require(raw['candidate_id']==proposal['candidate_id'] and raw['cleanup'] and
              read(directory/'collector-exit.json')=={'exit':0,'new_boots':1},'TSC_PLACEMENT_COMPLETION')
    application=read(capture/'placement-application.json');plan=read(capture/'placement-plan.json')
    E.require(plan['experiment_cpus']=='4-11' and plan['housekeeping_cpus']=='0-3' and
              plan['guest_cpus']==8 and plan['guest_memory']=='2G' and
              raw['host_placement']=={'contract':'ISOLATED_HOST_DIAGNOSTIC',
                  'plan_sha256':P.identity(plan),'timing_acceptance':False},
              'TSC_PLACEMENT_AUTHORIZED_GEOMETRY')
    hosts=[read(capture/'host-before.json')]
    hosts += [read(p) for p in sorted(capture.glob('host-command-*.json'))]
    hosts += [read(capture/'host-after.json')]
    placement=P.verify_application(plan,application,hosts)
    events=[json.loads(line) for line in (directory/'start-qmp.jsonl').read_text().splitlines()]
    controls=start_controls(boot,launch,application,events)
    with (capture/'serial-observations.jsonl').open() as stream:first=json.loads(stream.readline())
    E.require(first['monotonic_ns']>=controls['positive']['release_begin_ns'],
              'TSC_PLACEMENT_SERIAL_PRECEDES_START')
    statistics=V.module('lock-validator').statistics(directory,False,True)
    return {'status':'PASS','original_refusal':refusal,'controlled_statistics':statistics,
            'placement':placement,'start_controls':controls,'actual_vm_launches':2,
            'ordinary_boot_credit':0,'timing_acceptance':False,
            'authority':'One default-placement refusal plus one separately authorized controlled diagnostic. No retry, performance claim or retrospective host-cause attribution.'}
