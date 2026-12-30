"""Current functional applicability, with inherited semantic oracles unchanged."""
import json
import os
import subprocess
from pathlib import Path
import memory_evidence as E
import device_cache_current as CACHE
import per_cpu_current as LOCAL

BASE = 'bd4f0343e7be3a0f68ad8c207877216b54262dd4'
TREE = '70f6a2a02cd3bce8aa7565280d8977d1840ec467'
BRANCH = 'feat/smp-concurrency'
NAME = 'functional-regression'
PRODUCTION_LABORATORY = ('irq check','irq controllers','irq routes','irq boot','int',
    'accounttest check','reaptest timer-ref','taskdiag check','inputtest check',
    'modaltest check','taskmantest check','concurrency','concurrency wake-churn',
    'panic normal-image-smoke')
if LOCAL.enabled():PRODUCTION_LABORATORY += LOCAL.LABORATORY_COMMANDS
PRODUCTION_COMMANDS = ('mem','cpu',*PRODUCTION_LABORATORY,'clear','taskman 1000','mem')
TERMINAL_COMMANDS = ('stacktest overflow','stacktest timeout','lowmap crash','tlbtest context-failure',
    'cpulocal underflow','cpulocal overflow','cpulocal late-gdt','cpulocal bad-gs',
    'schedtest negative-finish','schedtest negative-guard')
if __import__('lock_validator_current').enabled():
    TERMINAL_COMMANDS += tuple('lockdiag '+name for name in
        ('cycle','recursive','instance-order','live-reinit','double-unlock','irq-use','irq-enable'))
if __import__('tsc_current').enabled():
    TERMINAL_COMMANDS += ('clockdiag counter-regression','clockdiag configuration','clockdiag recursive','clockdiag reference-drift')
if __import__('registry_accounting_current').enabled():
    TERMINAL_COMMANDS += ('taskdiag registry-order-fault',)
if __import__('task_state_current').enabled():
    TERMINAL_COMMANDS += tuple('taskdiag task-state-fault '+kind for kind in
        ('order','missing-lock','wrong-lifecycle','wrong-task','missing-reference','extra-reference','double-finish'))


def source_continuity(root=E.ROOT):
    """Verify retained tested inputs and the bounded compiled-out export delta."""
    proof=json.loads((root/'scripts/concurrency-source-continuity.json').read_text())
    E.require(proof['schema']==1 and proof['status']=='VERIFIED' and
              proof['after_source_sha256']==E.identity(E.manifest(root)), 'source continuity current identity')
    E.safe(proof['snapshot']);snapshot=root/proof['snapshot']
    before=E.manifest(snapshot);after=E.manifest(root)
    E.require(E.identity(before)==proof['before_source_sha256'], 'retained tested source identity')
    old={r['path']:r for r in before['files']};new={r['path']:r for r in after['files']}
    E.require(old.keys()==new.keys(), 'source continuity input inventory changed')
    changes={p:{'before':old[p],'after':new[p]} for p in old if old[p]!=new[p]}
    E.require(changes==proof['changed_inputs'] and set(changes)=={
        'kernel/src/shell/commands/cmd_concurrency.c','makefile','scripts/memory_evidence.py'},
        'unrelated source continuity change')
    E.require(set(proof['roles'])=={'debug','production','selftest','framebuffer-reference'},
              'compiled-out continuity role coverage')
    for role,row in proof['roles'].items():
        for key in ('old','new'):E.safe(row[key])
        previous=root/row['old'];current=root/row['new']
        a=json.loads((previous/'candidate.json').read_text());b=json.loads((current/'candidate.json').read_text())
        E.require(E.identity(a)==row['old_candidate_id'] and E.identity(b)==row['new_candidate_id'] and
                  a['source_sha256']==proof['before_source_sha256'] and b['source_sha256']==proof['after_source_sha256'],
                  'continuity candidate/source binding: '+role)
        x=json.loads((previous/'build-receipt.json').read_text());y=json.loads((current/'build-receipt.json').read_text())
        E.require(x['payload']['files']==y['payload']['files']==row['payloads'], 'continuity payload identities: '+role)
        for binary in ('kernel.elf','BOOTX64.EFI'):
            E.require(E.sha(previous/binary)==E.sha(current/binary)==row['payloads'][binary]['sha256'],
                      'continuity executable changed: '+role)
    E.require({row['role'] for row in proof['preprocessed']}==set(proof['roles']) and len(proof['preprocessed'])==4,
              'preprocessed continuity role coverage')
    for row in proof['preprocessed']:
        for key in ('before','after'):E.safe(row[key])
        E.require(E.sha(root/row['before'])==E.sha(root/row['after'])==row['sha256'],
                  'compiled-out preprocessed command differs')
    return proof,snapshot


def tested_source_root(candidate, root=E.ROOT):
    if candidate['source_sha256']==E.identity(E.manifest(root)):return root
    E.require(not LOCAL.enabled(), 'per-CPU runtime cannot inherit an earlier candidate')
    if CACHE.enabled(): return CACHE.reference_source(candidate, root)
    proof,snapshot=source_continuity(root)
    E.require(candidate['source_sha256']==proof['before_source_sha256'], 'unrecognized historical candidate source')
    # This authenticates the retained candidate against its own source. Current
    # measurement selection separately requires the new candidate and schema.
    return snapshot


def compatible_nonmeasurement_source(digest, root=E.ROOT):
    if digest==E.identity(E.manifest(root)):return True
    if LOCAL.enabled(): return False
    if not enabled():return False
    proof,_=source_continuity(root)
    return digest==proof['before_source_sha256']


def formatter_capture_predecessor(name, digest):
    """Two exact captured inputs retained across a harness/compiled-out delta."""
    if not enabled(): return False
    if name == 'makefile':
        # An identical current input needs no historical equivalence claim.
        if digest == E.sha(E.ROOT/name): return False
        proof, _ = source_continuity()
        return digest == proof['changed_inputs']['makefile']['before']['sha256']
    if name == 'scripts/verify-libc-format-evidence.py':
        contract()
        return digest == '9bc772540ad176df10a3f549392f427621b85285db6e564ba6e91fc25164fc7e'
    return False


def verify_clock_hot_path(text):
    """Follow the current wrapper into its pinned qualified-provider reader."""
    import tlb_current
    bodies = tlb_current.functions(text)
    hot = bodies.get('clock_read_ns', '')
    for name in ('clock_monotonic_ns', 'clock_monotonic_read_ns'):
        E.require('clock_read_ns(' in bodies.get(name, ''), 'clock API lost qualified reader: '+name)
    for token in ('irq_save()', 'const irq_flags_t entry_flags = flags;',
                  'irq_restore(entry_flags)', 'clock_hpet_sample',
                  'clocksource_read_local', 'clock_publish_max',
                  'after_slot!=index', 'resumed_slot != index', 'cpu->read_revision != revision'):
        E.require(token in hot, 'clock hot path is missing '+token)
    lookup = 'cpu_local_current_slot(' if LOCAL.enabled() else 'smp_current_cpu_slot('
    E.require(hot.index('irq_save()') < hot.index(lookup) and
              hot.rindex('irq_restore(entry_flags)') > hot.rindex('cpu->read_revision'),
              'clock CPU-local pinning boundary changed')
    for token in ('spin_lock(', 'spin_lock_irqsave(', 'spin_cpu_relax(', 'g_clock_lock'):
        E.require(token not in hot, 'clock hot path regained blocking state: '+token)


def native_role_binary(artifact, role, digest):
    """Bind a native runtime/final-build role to its retained real executable."""
    E.require(enabled() and role in ('selftest', 'production'), 'unsupported native role binding')
    parents = [p for p in Path(artifact).resolve().parents if p.name == 'regression-attempts']
    E.require(len(parents) == 1, 'native role lacks a unique current campaign')
    directory = parents[0].parent/'candidates'/role
    candidate = json.loads((directory/'candidate.json').read_text())
    receipt = json.loads((directory/'build-receipt.json').read_text())
    E.verify_candidate(candidate, receipt)
    flags = dict(item.split('=', 1) for item in candidate['profile'])
    E.require(flags['SELFTEST'] == ('1' if role == 'selftest' else '0') and
              flags['DEBUG_ASSERT'] == ('1' if role == 'selftest' else '0') and
              flags.get('CONCURRENCY_MEASURE', '0') == '0', 'native candidate role differs')
    binary = directory/'kernel.elf'
    E.require(E.sha(binary) == digest == candidate['artifacts']['kernel.elf']['sha256'],
              'native runtime/final candidate mismatch: '+role)
    return binary


def enabled():
    if LOCAL.enabled(): return True
    if CACHE.enabled(): return True
    selected = os.environ.get('CONCURRENCY_VALIDATION_CONTRACT')
    E.require(selected in (None, NAME), 'unknown concurrency validation contract')
    if selected:
        E.require(os.environ.get('HOBBYOS_VALIDATION_CONTRACT') == 'guarded-kernel-stacks',
                  'functional regression requires inherited stack semantics')
        E.require(not os.environ.get('HOBBYOS_MEMORY_OBSERVER_ROLE'),
                  'ordinary functional execution cannot inherit the latency recorder')
    return selected == NAME


def expected_branch():
    if LOCAL.enabled():
        E.require(os.environ.get('CONCURRENCY_EXPECTED_BRANCH', LOCAL.BRANCH) == LOCAL.BRANCH and
                  os.environ.get('CONCURRENCY_BASE_COMMIT', LOCAL.BASE) == LOCAL.BASE,
                  'per-CPU branch/base override differs from frozen identity')
        return LOCAL.BRANCH
    if CACHE.enabled(): return CACHE.BRANCH
    if not enabled(): return 'feat/memory-hardening'
    E.require(os.environ.get('CONCURRENCY_EXPECTED_BRANCH', BRANCH) == BRANCH and
              os.environ.get('CONCURRENCY_BASE_COMMIT', BASE) == BASE,
              'functional branch/base override differs from frozen identity')
    return BRANCH


def active_base(historical):
    if LOCAL.enabled(): return LOCAL.BASE
    if CACHE.enabled(): return CACHE.BASE
    return BASE if enabled() else historical


def unchanged_source(name):
    """Bind an inherited native producer to the complete verified input tree."""
    value = contract()
    import tsc_current
    if tsc_current.enabled() and name in value['promoted_sources']:
        return tsc_current.source_promotion(name)
    if (CACHE.enabled() or LOCAL.enabled()) and name in value['promoted_sources']:
        return value['promoted_sources'][name]
    digest = value['immutable_reviewed_anchors'][name]
    E.require(E.sha(E.ROOT/name) == digest, 'inherited producer changed: '+name)
    return {'baseline_sha256': digest, 'candidate_sha256': digest,
            'purpose': 'Unchanged inherited producer in the verified functional base.',
            'invariant': 'Exact source bytes and native semantic predicates retained.'}


def ordinary_scheduler_source():
    """Actual compiler view with the recorder explicitly disabled."""
    import re
    contract()
    source = subprocess.check_output(['gcc','-E','-P','-fdirectives-only','-ffreestanding',
        '-DHOBBYOS_SELFTEST=1','-DHOBBYOS_DEBUG_ASSERT=1','-DHOBBYOS_CONCURRENCY_MEASURE=0',
        'kernel/src/core/scheduler.c'], cwd=E.ROOT, text=True)
    return re.sub(r'\s+\)', ')', source)


def contract(root=E.ROOT):
    if LOCAL.enabled(): return LOCAL.contract(root)
    if CACHE.enabled(): return CACHE.contract(root)
    import tlb_current as T
    value = json.loads((root/'scripts/concurrency-baseline-contract.json').read_text())
    E.require((value['base_commit'], value['base_tree'], value['name'], value['work_branch']) ==
              (BASE, TREE, NAME, BRANCH), 'functional contract identity')
    E.require(E.sha(root/'scripts/memory-current-requirements.json') == value['requirements_sha256'],
              'inherited seventeen-family inventory changed')
    inherited = json.loads((root/'scripts/stack-guard-scope.json').read_text())
    E.require(value['trampoline_abi'] == inherited['trampoline_abi'],
              'functional trampoline ABI differs from the inherited native contract')
    for name, digest in value['immutable_reviewed_anchors'].items():
        E.require(E.sha(root/name) == digest, 'functional protected source drift: '+name)
    for name, row in value['promoted_sources'].items():
        E.require(row['purpose'] and row['invariant'] and E.sha(root/name) == row['candidate_sha256'],
                  'functional observation source drift: '+name)
    T.dispatch_semantics((root/'kernel/src/core/interrupts.c').read_text())
    T.caller_semantics(root)
    return value


def scope(family):
    if LOCAL.enabled(): return LOCAL.scope(family)
    if CACHE.enabled(): return CACHE.scope(family)
    value = contract()
    if (E.ROOT/'.git').exists():
        run = lambda *args: subprocess.check_output(['git', *args], cwd=E.ROOT, text=True).strip()
        E.require(run('branch', '--show-current') == expected_branch(), 'wrong functional work branch')
        E.require(run('rev-parse', 'refs/heads/Kernel-Version') == BASE and
                  run('rev-parse', BASE+'^{tree}') == TREE, 'functional base ref/tree drift')
        E.require(subprocess.call(['git','merge-base','--is-ancestor',BASE,'HEAD'], cwd=E.ROOT) == 0,
                  'functional base is not an ancestor')
        names = run('diff','--name-only','-z',BASE).split('\0')
        names += run('ls-files','--others','--exclude-standard','-z').split('\0')
        changed = {n for n in names if n and Path(n).suffix not in E.GENERATED_SUFFIXES}
    else:
        import device_current
        changed = device_current.portable_changes(E.ROOT.parent, base=BASE, tree_id=TREE)
    E.require(changed <= set(value['allowed_paths']), 'unrelated functional edit: '+
              ', '.join(sorted(changed-set(value['allowed_paths']))))
    return {'schema':1,'status':'PASS','family':family,'contract':NAME,
            'base_commit':BASE,'base_tree':TREE,'work_branch':BRANCH,'changed_paths':sorted(changed),
            'scope_contract_sha256':E.sha(E.ROOT/'scripts/concurrency-baseline-contract.json'),
            'protected':value['immutable_reviewed_anchors']}


def audit_sites(root=E.ROOT):
    if LOCAL.enabled(): return LOCAL.audit_sites(root)
    if CACHE.enabled(): return CACHE.audit_sites(root)
    import tlb_current as T
    actual = T.instruction_sites(root)
    E.require(actual == contract(root)['instruction_sites'], 'functional architectural instruction drift')
    return {'sites':len(actual),'sha256':E.identity(actual)}


def source_guard(root=E.ROOT):
    if LOCAL.enabled(): return LOCAL.source_guard(root)
    if CACHE.enabled(): return CACHE.source_guard(root)
    import device_current
    return device_current.source_guard(root, inventory='concurrency-baseline-contract.json', base=BASE)


def replay_attempt(root, start_path, finish, validate, *, publish=False):
    """Keep a failed validator receipt and replay only a completed raw boot."""
    if not enabled() or finish['status'] != 'FAIL': return finish
    start = json.loads(start_path.read_text())
    path = root/'replayed-attempts'/start_path.name
    if not path.exists() and not publish: return finish
    # Uncorrected failures remain failures in the series chronology. Collection
    # may resume under its declared budget, but never promote such an attempt.
    if finish.get('reason') not in ('TLB source-bound current/historical timing schema',
                                   "'list' object is not callable") and not path.exists():
        return finish
    E.require(finish.get('reason') in ('TLB source-bound current/historical timing schema',
              "'list' object is not callable"), 'attempt has no diagnosed source-contract correction')
    directory = root/start['path']; raw = json.loads((directory/'result.json').read_text())
    E.require(raw['status'] == 'COLLECTED' and raw['cleanup'] and
              raw['candidate_id'] == start['candidate_id'], 'failed guest/transport cannot be promoted by replay')
    validate(directory)
    value = {'schema':1,'status':'PASS','classification':'HARNESS_REPLAY','fresh_boots':0,
             'original_sha256':E.sha(start_path.with_suffix('.result.json')),
             'start_sha256':E.sha(start_path),'result_sha256':E.sha(directory/'result.json'),
             'candidate_id':start['candidate_id'],
             'correction':'Bind the unchanged schema-7 TLB producer to its native local-cycle validator.'}
    if path.exists():
        recorded = json.loads(path.read_text())
        E.require(all(recorded[k] == v for k,v in value.items()), 'attempt replay original/raw binding changed')
    else:
        path.parent.mkdir(exist_ok=True)
        E.write(path,dict(value,harness=E.manifest(harness=True)))
    return dict(finish,status='PASS',result_sha256=value['result_sha256'],replay=path.relative_to(root).as_posix())


def production_modal_layout(directory):
    """Compile offsets from the unchanged production modal/task definitions."""
    fields={'ui_size':'sizeof(modal_ui_runtime_t)',
        'ui_active':'offsetof(modal_ui_runtime_t,active_context)',
        'ui_live':'offsetof(modal_ui_runtime_t,stats.contexts_live)',
        'ui_quarantined':'offsetof(modal_ui_runtime_t,stats.contexts_quarantined)',
        'ui_created':'offsetof(modal_ui_runtime_t,stats.workers_created)',
        'ui_completed':'offsetof(modal_ui_runtime_t,stats.normal_completions)',
        'ui_closed':'offsetof(modal_ui_runtime_t,stats.cleanup_closes)',
        'ui_signaled':'offsetof(modal_ui_runtime_t,stats.completion_signals)',
        'ui_duplicates':'offsetof(modal_ui_runtime_t,stats.completion_duplicates)',
        'ui_last':'offsetof(modal_ui_runtime_t,last_run)',
        'last_caller':'offsetof(modal_ui_test_run_snapshot_t,caller)',
        'last_worker':'offsetof(modal_ui_test_run_snapshot_t,worker)',
        'last_cleanup':'offsetof(modal_ui_test_run_snapshot_t,cleanup_completed)',
        'last_status':'offsetof(modal_ui_test_run_snapshot_t,status)',
        'task_size':'sizeof(task_t)','task_id':'offsetof(task_t,id)',
        'task_lifecycle':'offsetof(task_t,lifecycle_generation)',
        'task_registry':'offsetof(task_t,registry_list)',
        'reaper_size':'sizeof(task_reaper_stats_t)',
        'reaper_free':'offsetof(task_reaper_stats_t,free_inflight)',
        'lock_size':'sizeof(spinlock_t)','lock_owned':'offsetof(spinlock_t,word)'}
    if __import__('runqueue_current').enabled():fields={'schema':'2',**fields}
    source='#include <stdio.h>\n#include <stddef.h>\n#include "kernel/src/core/modal_ui.c"\nint main(void){puts("{");\n'
    for index,(name,expression) in enumerate(fields.items()):
        ending=',' if index+1<len(fields) else ''
        source+='printf("\\"'+name+'\\":%zu'+ending+'\\n",(size_t)('+expression+'));\n'
    source+='puts("}");return 0;}\n'
    cfile=directory/'production-modal-layout.c';binary=directory/'production-modal-layout'
    cfile.write_text(source)
    frozen=__import__('retained_layouts').lookup('modal')
    if frozen is not None:return frozen
    argv=['gcc','-std=gnu11','-O2','-ffunction-sections','-fdata-sections',
        '-DHOBBYOS_DEBUG_ASSERT=0','-I',str(E.ROOT),str(cfile),'-Wl,--gc-sections','-o',str(binary)]
    built=subprocess.run(argv,capture_output=True,text=True)
    (directory/'production-modal-layout-build.log').write_text(built.stdout+built.stderr)
    E.require(built.returncode==0,'production modal actual layout failed to compile')
    observed=subprocess.run([str(binary)],capture_output=True,text=True)
    E.require(observed.returncode==0,'production modal layout producer failed')
    value=json.loads(observed.stdout)
    E.write(directory/'production-modal-layout.json',{'layout':value,'argv':argv,
        'source_sha256':E.sha(cfile),'binary_sha256':E.sha(binary),
        'build_input_sha256':E.identity(E.manifest())})
    return value


def modal_object_sizes(layout):
    sizes={'g_ui':layout['ui_size'],'g_scheduler_lock':layout['lock_size'],
           'g_all_tasks':16,'g_all_tasks_count':4,'g_reaper_stats':layout['reaper_size']}
    E.require(layout.get('schema',1) in (1,2),'modal layout schema')
    if layout.get('schema',1)==2:sizes['g_task_registry_lock']=layout['lock_size']
    return sizes


def modal_retirement_sample(sample,layout,addresses):
    """Decode a stopped, bounded registry census; never dereference retired storage."""
    memory={}
    for item in sample['memory']:
        data=bytes.fromhex(item['hex'])
        E.require(item['address'] not in memory and len(data)==item['size'],'modal memory duplicate/size')
        memory[item['address']]=data
    def data(name):return memory[addresses[name]]
    def number(raw,offset=0,size=8):
        E.require(0<=offset and offset+size<=len(raw),'modal layout read outside object')
        return int.from_bytes(raw[offset:offset+size],'little')
    sizes=modal_object_sizes(layout)
    E.require(set(addresses)==set(sizes) and all(addresses[n] in memory and
              len(data(n))==size for n,size in sizes.items()),'modal base capture extent')
    locked=number(data('g_scheduler_lock'),layout['lock_owned'],4)
    registry=number(data('g_task_registry_lock'),layout['lock_owned'],4) if 'g_task_registry_lock' in sizes else 0
    from lock_word import valid as valid_word
    E.require(valid_word(locked) and valid_word(registry),'modal invalid lock state')
    if locked:return {'status':'LOCK_ACTIVE'}
    if registry:return {'status':'REGISTRY_ACTIVE'}
    ui=data('g_ui');last=layout['ui_last'];head=addresses['g_all_tasks']
    E.require(not number(ui,layout['ui_active']) and not number(ui,layout['ui_live']) and
              not number(ui,layout['ui_quarantined']) and number(ui,last+layout['last_cleanup'],1)==1 and
              number(ui,last+layout['last_status'],4)==0,'modal completion/context ownership differs')
    E.require(number(ui,last)==1 and not number(ui,layout['ui_duplicates']) and
        all(number(ui,layout[key])==1 for key in ('ui_created','ui_completed','ui_closed','ui_signaled')),
        'modal fresh-session cleanup/completion cardinality differs')
    caller=(number(ui,last+layout['last_caller']),number(ui,last+layout['last_caller']+8))
    worker=(number(ui,last+layout['last_worker']),number(ui,last+layout['last_worker']+8))
    E.require(min(*caller,*worker)>0 and caller!=worker,'modal caller/worker lifecycle invalid')
    cursor=number(data('g_all_tasks'));previous=head;seen=set();identities=[]
    while cursor!=head:
        E.require(cursor not in seen and len(seen)<1664,'modal registry cycle/capacity')
        seen.add(cursor);task=memory[cursor-layout['task_registry']]
        E.require(number(task,layout['task_registry']+8)==previous,'modal registry reciprocity')
        identities.append((number(task,layout['task_id']),number(task,layout['task_lifecycle'])))
        previous=cursor;cursor=number(task,layout['task_registry'])
    E.require(number(data('g_all_tasks'),8)==previous and len(identities)==number(data('g_all_tasks_count'),0,4) and
              len(set(identities))==len(identities),'modal registry cardinality/identity')
    E.require(caller in identities,'modal shell caller disappeared')
    inflight=number(data('g_reaper_stats'),layout['reaper_free'])
    return {'status':'RETIRED' if worker not in identities and inflight==0 else 'PENDING_RETIREMENT',
            'caller':list(caller),'worker':list(worker),'free_inflight':inflight,'registered':len(identities)}


def capture_production_modal(elf,directory,process,deadline,output,commands,native,async_response):
    import time
    layout=production_modal_layout(directory)
    sizes_by_name=modal_object_sizes(layout);names=tuple(sizes_by_name)
    addresses=native.elf_symbol_addresses(elf,names)
    sizes=tuple(sizes_by_name.values())
    token=10000;samples=[];stable=0;identity=None
    def request(command):
        nonlocal token
        token+=1
        return native.mi_command(process,token,command,deadline,output,commands)
    E.require(async_response=='10000^done','modal observer was not configured before attachment')
    while time.monotonic()<deadline:
        sample={'memory':[],'observed_monotonic':time.monotonic()}
        def read(address,size):
            response=request(f'-data-read-memory-bytes 0x{address:x} {size}')
            raw=native.mi_memory_bytes(response,size)
            sample['memory'].append({'address':address,'size':size,'hex':raw.hex(),'response':response})
            return raw
        objects={name:read(addresses[name],size) for name,size in zip(names,sizes)}
        lock_names=('g_scheduler_lock','g_task_registry_lock') if 'g_task_registry_lock' in objects else ('g_scheduler_lock',)
        if all(not int.from_bytes(objects[name][layout['lock_owned']:layout['lock_owned']+4],'little') for name in lock_names):
            cursor=int.from_bytes(objects['g_all_tasks'][:8],'little');visited=set()
            while cursor!=addresses['g_all_tasks']:
                E.require(cursor not in visited and len(visited)<1664,'modal registry traversal bound')
                visited.add(cursor);raw=read(cursor-layout['task_registry'],layout['task_size'])
                cursor=int.from_bytes(raw[layout['task_registry']:layout['task_registry']+8],'little')
        sample['proof']=modal_retirement_sample(sample,layout,addresses);samples.append(sample)
        proof=sample['proof']
        if proof['status']=='RETIRED':
            current=(tuple(proof['caller']),tuple(proof['worker']))
            E.require(identity is None or identity==current,'modal identity changed during retirement')
            identity=current;stable+=1
        else:stable=0
        if stable==3:break
        request('-exec-continue');time.sleep(min(.05,max(0,deadline-time.monotonic())))
        start=len(output);request('-exec-interrupt --all')
        if not any(line.startswith('*stopped') for line in output[start:]):
            native.mi_wait_stopped(process,deadline,output)
    E.require(stable==3,'production modal exact retirement not observed within the command deadline')
    return {'schema':layout.get('schema',1),'layout_file':'production-modal-layout.json',
        'async_response':async_response,
        'layout_sha256':E.sha(directory/'production-modal-layout.json'),'addresses':addresses,
        'samples':samples,'stable_absence':stable,'worker':list(identity[1]),'caller':list(identity[0])}


def verify_modal_async(value,row,directory,log):
    E.require(value.get('async_response')=='10000^done' and
              log.count(value['async_response'])==1,
              'modal retirement requires a successful asynchronous GDB session')
    commands=(directory/row['gdb_command']).read_text().splitlines()
    connection=[i for i,c in enumerate(commands) if c.startswith('3-target-select remote ')]
    E.require(commands.count('10000-gdb-set mi-async on')==1 and len(connection)==1 and
              commands.index('10000-gdb-set mi-async on')<connection[0] and
              log.index('10000^done')<log.index('3^connected'),
              'modal asynchronous configuration must precede target attachment')


def verify_production_modal(row,directory,transcript,candidate_hash):
    import re
    import tempfile
    value=row['modal_retirement'];path=directory/value['layout_file']
    E.require(value['schema']==(2 if __import__('runqueue_current').enabled() else 1) and
              path.name==value['layout_file'] and E.sha(path)==value['layout_sha256'],
              'modal retirement layout identity')
    receipt=json.loads(path.read_text());layout=receipt['layout']
    E.require(receipt['build_input_sha256']==E.identity(E.manifest()) and
        E.sha(directory/'production-modal-layout.c')==receipt['source_sha256'] and
        E.sha(directory/'production-modal-layout')==receipt['binary_sha256'],'modal layout source/binary binding')
    with tempfile.TemporaryDirectory(prefix='concurrency-modal-layout-replay-') as temp:
        replay=Path(temp)
        E.require(production_modal_layout(replay)==layout and
            (replay/'production-modal-layout.c').read_bytes()==(directory/'production-modal-layout.c').read_bytes(),
            'modal layout differs from actual current C definitions')
    import memory_elf_proof as elf
    candidate=directory.parent.parent/'candidate/kernel.elf'
    E.require(E.sha(candidate)==candidate_hash,'modal retirement candidate differs')
    # The native ELF decoder authenticates symbol addresses and object extents.
    decoded=elf.replay(elf.capture(candidate))
    sizes=modal_object_sizes(layout)
    E.require(set(value['addresses'])==set(sizes),'modal object inventory differs')
    for name,address in value['addresses'].items():
        E.require(decoded.symbol(name)['value']==address and decoded.symbol(name)['size']==sizes[name],
                  'modal object address/extent differs from linked ELF')
    log=(directory/row['gdb_log']).read_text().splitlines();stable=0;worker=None;caller=None;last_time=0
    verify_modal_async(value,row,directory,log)
    for sample in value['samples']:
        E.require(last_time<sample['observed_monotonic'] and row['handler_return_monotonic']<=
            sample['observed_monotonic']<=row['completed_monotonic'],'modal retirement sample ordering')
        last_time=sample['observed_monotonic']
        for item in sample['memory']:
            E.require(log.count(item['response'])==1,'modal read absent/duplicated in raw GDB')
            match=re.search(r'contents="([0-9a-fA-F]+)"',item['response'])
            E.require(match and match[1].lower()==item['hex'],'modal read differs from raw GDB')
            begin=re.search(r'begin="(0x[0-9a-fA-F]+)"',item['response'])
            end=re.search(r'end="(0x[0-9a-fA-F]+)"',item['response'])
            E.require(begin and end and int(begin[1],16)==item['address'] and
                int(end[1],16)==item['address']+item['size'],'modal raw read address/extent differs')
        proof=modal_retirement_sample(sample,layout,value['addresses'])
        E.require(proof==sample['proof'],'modal retirement proof differs from bytes')
        if proof['status']=='RETIRED':
            E.require(worker is None or (worker==proof['worker'] and caller==proof['caller']),
                      'modal retirement mixed task lifecycle')
            worker=proof['worker'];caller=proof['caller'];stable+=1
        else:stable=0
    E.require(stable==value['stable_absence']==3 and worker==value['worker'] and caller==value['caller'],
              'modal exact stable absence incomplete')
    owner=f'[TASKMAN][OWNER] shell_id={caller[0]} ui_id={worker[0]} distinct=1'
    E.require(transcript.count(owner)==1,'modal retirement belongs to another UI or shell')
    return {'status':'PASS','worker':worker,'caller':caller,'stable_absence':stable,'free_inflight':0}


def complete_live_input(qmp, row, expected, virtual, physical, layout, deadline,
                        native):
    """Keep the original physical character observer and terminate without a stop."""
    import time
    snapshot=native['qmp_input_snapshot'];key_events=native['qmp_key_events']
    wait_running=native['wait_qmp_running']
    limit = min(deadline, time.monotonic()+5.0)
    checks = wait_running(qmp, limit)
    event = qmp.input(key_events('ret',True)+key_events('ret',False),limit)
    samples = []
    terminal=row.get('payload') in TERMINAL_COMMANDS
    if not terminal:
        while time.monotonic() < limit:
            item = snapshot(qmp,virtual,physical,layout,limit)
            samples.append(item)
            if item['shell_snapshot_stable'] and item['keyboard_release_observed']: break
            time.sleep(min(.05,max(0,limit-time.monotonic())))
        E.require(samples and samples[-1]['shell_snapshot_stable'] and
                  samples[-1]['keyboard_release_observed'], 'live Enter release timeout')
    else:
        row.update(terminal_trigger_monotonic=event['started_monotonic'],
            terminal_observation='NONRETURNING_COMMAND_REQUIRES_NATIVE_FAULT_ORACLE',
            terminal_key_release='UNAVAILABLE_AFTER_TERMINAL_FAULT')
    row.update(schema=28 if terminal else 27, input_observation='qmp-live-physical-framed-input',
               guest_input_status='PASS', guest_input_bytes_hex=expected.hex(),
               guest_input_text=expected.decode('ascii'),guest_input_length=len(expected),
               dispatcher_status='FRAMED_ACCEPT_REQUIRED', debugger_pauses=0,
               qmp_enter_events=[event], qmp_enter_status='PASS',
               live_enter_runstate_checks=checks,live_enter_release_samples=samples,
               transport_status='PASS',qmp_input_status='PASS',
               qmp_input_completed_monotonic=time.monotonic(),transport_completed_monotonic=time.monotonic())


def live_input_errors(row, directory, frame, native, *, terminal=False):
    """Rebuild every physical snapshot and QMP operation with native decoders."""
    errors = []
    def require(value, reason):
        if not value: errors.append(reason)
    try:
        require(enabled(), 'live input requires the named functional contract')
        require(row['schema'] == (28 if terminal else 27) and row['debugger_pauses'] == 0 and
                row['input_observation'] == 'qmp-live-physical-framed-input' and
                row['dispatcher_status'] == 'FRAMED_ACCEPT_REQUIRED', 'live transport identity')
        require(not any(k.startswith('input_observer_') for k in row), 'stopped debugger receipt in live transport')
        expected = frame.encode('ascii')
        virtual = {k:int(v,16) for k,v in row['input_symbol_addresses'].items()}
        layout = native['validated_input_layout'](row,directory,errors)
        # The enclosing native adapter binds saved ELF facts to the candidate.
        physical, faults = native['input_address_map_errors'](row,directory,virtual)
        errors.extend(faults)
        if layout is None or physical is None: return errors
        events = []
        def sample(item):
            return native['qmp_snapshot_values'](item,virtual,physical,layout,events,errors)
        def running(checks):
            require(bool(checks),'live runstate evidence missing')
            for check in checks:
                value=check['response_return']
                require(check['qmp_execute']=='query-status' and check['arguments']=={} and
                        check['expected_return']==value and value.get('running') is True and
                        value.get('status')=='running', 'live runstate was paused or differs')
                events.append(check)
        boundaries=[sample(x) for x in row['input_boundary_samples']]
        require(bool(boundaries) and boundaries[-1] is not None and
                boundaries[-1][:3] == (1,0,0) and boundaries[-1][5] and boundaries[-1][7],
                'live shell initial ownership/release boundary')
        require(row['input_boundary_status']=='CLEAN' and row['input_delivery_status']=='COMPLETE' and
                row['input_character_boundary_status']=='PASS' and row['qmp_text_status']=='PASS' and
                row['input_delivery_timeout_seconds']==90.0 and row['input_delivery_stability_seconds']==.5 and
                row['input_key_release_timeout_seconds']==5.0 and row['input_delivery_sample_delay_seconds']==.05,
                'live physical delivery policy/completion differs')
        pulses=row['qmp_text_events']; require(len(pulses)==len(expected),'live input character count')
        for index,pulse in enumerate(pulses,1):
            require(pulse['character_index']==index and pulse['target_length']==index and
                    pulse['character_hex']==expected[index-1:index].hex() and pulse['atomic_down_up'] is True,
                    'live character identity/order')
            running(pulse['pre_pulse_runstate_checks'])
            event=pulse['stroke_event']; key=chr(expected[index-1])
            require(event['events']==native['expected_qmp_key_events'](key,True)+native['expected_qmp_key_events'](key,False),
                    'live physical key stroke differs')
            events.append(event)
        completed={}; stable=[]
        for item in row['input_delivery_samples']:
            value=sample(item)
            if value is None: continue
            target=item['target_length']; active,length,position,terminated,observed,released,_,same=value
            exact=active==1 and length==position==target and terminated and observed==expected[:target] and same
            if item['character_complete']:
                require(exact and released,'live character completion inconsistent with raw memory')
                completed[target]=item['observed_monotonic']
                if target==len(expected):stable.append(item['observed_monotonic'])
        require(set(completed)==set(range(1,len(expected)+1)),'live physical character coverage incomplete')
        require(stable and stable[-1]-pulses[-1]['stroke_event']['completed_monotonic']>=.5,
                'live completed input stability interval missing')
        running(row['live_enter_runstate_checks'])
        enter=row['qmp_enter_events'];require(len(enter)==1,'live Enter count')
        require(enter[0]['events']==native['expected_qmp_key_events']('ret',True)+native['expected_qmp_key_events']('ret',False),
                'live Enter is not an atomic key stroke')
        events+=enter
        if terminal:
            require(row['payload'] in TERMINAL_COMMANDS and not row['live_enter_release_samples'] and
                row['terminal_key_release']=='UNAVAILABLE_AFTER_TERMINAL_FAULT' and
                row['terminal_observation']=='NONRETURNING_COMMAND_REQUIRES_NATIVE_FAULT_ORACLE' and
                row['terminal_trigger_monotonic']==enter[0]['started_monotonic'],
                'terminal input identity/recognition anchor differs')
        else:
            releases=[sample(x) for x in row['live_enter_release_samples']]
            require(releases and releases[-1] and releases[-1][5] and releases[-1][7], 'live Enter was not released')
        path=directory/row['qmp_input_log'];require(path.name==row['qmp_input_log'] and E.sha(path)==row['qmp_input_log_sha256'], 'live QMP log identity')
        errors.extend(native['qmp_input_log_errors'](path,events))
        raw=[json.loads(x) for x in path.read_text().splitlines()]
        require(not any(x['message'].get('event') in ('STOP','RESET','SHUTDOWN') for x in raw), 'VM stopped/reset during live input')
        require(row['guest_input_bytes_hex']==expected.hex() and row['guest_input_length']==len(expected), 'live pre-dispatch byte binding')
    except (KeyError,ValueError,TypeError,OSError,IndexError) as error:
        errors.append('live input evidence invalid: '+str(error))
    return errors


def terminal_native_rows(directory, rows, lines, native):
    """Adapt the host recognition anchor while retaining every native fault rule."""
    import zlib
    E.require(enabled() and len(rows)==1,'terminal current-contract cardinality')
    row=rows[0];payload=row['payload'];sequence=row['sequence']
    frame=f'tasktest exec {sequence} {zlib.crc32(payload.encode())&0xffffffff:08x} {payload}'
    errors=live_input_errors(row,directory,frame,vars(native),terminal=True)
    E.require(not errors,'terminal input proof: '+'; '.join(errors))
    E.require(row['classification']=='GUEST_TERMINAL_DUMP' and row['handler_status'] is None and
        row['accept_count']==row['begin_count']==1 and row['end_count']==row['replay_count']==row['reject_count']==0 and
        row['checksum_verified'] and row['trigger_monotonic']<=row['terminal_trigger_monotonic']<
        row['terminal_dump_observed_monotonic']==row['completed_monotonic'],
        'terminal frame/host recognition differs')
    E.require(lines.count('[PANIC][DUMP_END] status=complete channel=serial')==1,
              'terminal recognition lacks the actual complete dump')
    # The native budget starts before Enter, earlier than dispatch. The raw
    # receipt is unchanged and makes no claim of a debugger dispatch timestamp.
    return [dict(row,dispatcher_observed_monotonic=row['terminal_trigger_monotonic'])]


def freeze_build_details(directory, flags):
    """Same-object relink map and real payload bytes; no ELF normalization."""
    import shlex
    import shutil
    if isinstance(flags,str):
        flags={'selftest':['DEBUG_ASSERT=1','SELFTEST=1'],'debug':['DEBUG_ASSERT=1','SELFTEST=0'],
               'production':['DEBUG_ASSERT=0','SELFTEST=0']}[flags]
    dry=subprocess.check_output(['make','-Bn','kernel.elf',*flags],cwd=E.ROOT,text=True)
    (directory/'make-link-plan.txt').write_text(dry)
    candidates=[]
    for line in dry.splitlines():
        args=shlex.split(line)
        if '-o' in args and args[args.index('-o')+1]=='kernel.elf': candidates.append(args)
    E.require(len(candidates)==1,'unique actual kernel link command')
    args=candidates[0];out=directory/'same-object.elf'
    args[args.index('-o')+1]=str(out);args+=['-Map',str(directory/'kernel.map')]
    proc=subprocess.run(args,cwd=E.ROOT,capture_output=True,text=True)
    E.write(directory/'map-relink.json',{'argv':args,'exit_status':proc.returncode,
        'stdout':proc.stdout,'stderr':proc.stderr,'original_elf':E.sha(directory/'kernel.elf'),
        'relinked_elf':E.sha(out) if out.exists() else None})
    E.require(proc.returncode==0 and E.sha(out)==E.sha(directory/'kernel.elf'), 'same-object map relink changed ELF')
    out.unlink() # Verified duplicate, created and owned by this function.
    (directory/'objects').mkdir()
    for name in ('scheduler','spinlock'):
        source=E.ROOT/'kernel/src/core'/(name+'.o')
        shutil.copy2(source,directory/'objects'/source.name)
        dis=subprocess.check_output(['objdump','-dr',str(source)],text=True)
        (directory/'objects'/(name+'.disassembly.txt')).write_text(dis)
    for name,guest in [('kernel.elf','::/kernel.elf'),('BOOTX64.EFI','::/EFI/BOOT/BOOTX64.EFI'),
            ('zap-light16.psf','::/EFI/fonts/zap-light16.psf'),('logo.bmp','::/EFI/images/logo.bmp'),('startup.nsh','::/startup.nsh')]:
        if (directory/name).exists():continue
        subprocess.run(['mcopy','-i',str(directory/'hobbyos.img'),guest,str(directory/name)],check=True)
