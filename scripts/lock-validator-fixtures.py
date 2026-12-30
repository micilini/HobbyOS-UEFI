#!/usr/bin/env python3
"""Causal decoder controls seeded from authenticated current guest records."""
import copy
import json
from pathlib import Path
import re
import tempfile
import memory_evidence as E
import lock_validator_evidence as L
import per_cpu_evidence as V


def atomic_record_controls(local, stats, topology):
    """Finite decoder controls; supplied records keep their original identity."""
    local=L.atomic_lines(local,'[LOCK_VALIDATOR]',('[LOCAL]','[CHECK]'))
    stats=L.atomic_lines(stats,'[LOCK_STAT]',('[SNAPSHOT]','[CLASS]','[END]'))
    timing=['[LOCK_STAT][TIMING] enabled=1 collection=2 validation=enabled counts=continuous reset=none']
    local_predicate=lambda lines:L.local(lines,topology)
    timing_predicate=lambda lines:L.timing_control(lines,True)
    domains=[('local',local,local_predicate,['[LOCK_VALIDATOR][LOCAL]','[LOCK_VALIDATOR][CHECK]']),
             ('statistics',stats,L.statistics,['[LOCK_STAT][SNAPSHOT]','[LOCK_STAT][CLASS]','[LOCK_STAT][END]']),
             ('timing',timing,timing_predicate,['[LOCK_STAT][TIMING]'])]
    fragments=['[REAPER] FREE id=','41',' generation=',' reason=',' stack_bytes=',
               'NORMAL','KILLED','INIT_FAILURE','INTERNAL_ERROR','NONE',
               '[REAPER] FREE id=41 generation=10 reason=NORMAL stack_bytes=16384']
    positives=[];cases=[]
    for domain,seed,predicate,markers in domains:
        expected=predicate(seed)
        for marker in markers:
            index=next(i for i,line in enumerate(seed) if line.startswith(marker+' '))
            for fragment in fragments:
                changed=list(seed);changed[index]=fragment+changed[index]
                E.require(predicate(changed)==expected,'LOCK_ATOMIC_POSITIVE_CHANGED')
                positives.append(dict(domain=domain,marker=marker,prefix=fragment,
                                      fixture_sha256=E.identity(changed)))
    def reject(name,changed,predicate,expected):
        try:predicate(changed)
        except ValueError as error:reason=str(error)
        else:raise ValueError('LOCK_ATOMIC_MUTATION_ACCEPTED: '+name)
        E.require(reason==expected,'LOCK_ATOMIC_NEGATIVE_REASON: '+name+': '+reason)
        cases.append(dict(name=name,reason=reason,fixture_sha256=E.identity(changed)))
    def replace(seed,marker,operation):
        changed=list(seed);index=next(i for i,line in enumerate(seed) if line.startswith(marker+' '))
        changed[index]=operation(changed[index]);return changed
    sample='[LOCK_VALIDATOR][LOCAL]'
    line=next(line for line in local if line.startswith(sample+' '))
    reject('foreign-prefix',replace(local,sample,lambda s:'foreign'+s),local_predicate,'LOCK_ATOMIC_PREFIX')
    reject('panic-prefix',replace(local,sample,lambda s:'[PANIC] '+s),local_predicate,'LOCK_ATOMIC_PREFIX')
    reject('two-markers-one-line',replace(local,sample,lambda s:s+s),local_predicate,'LOCK_ATOMIC_CARDINALITY')
    reject('duplicate-record',local+[line],local_predicate,'LOCK_LOCAL_POPULATION')
    reject('missing-record',[s for s in local if s!=line],local_predicate,'LOCK_LOCAL_POPULATION')
    split=list(local);index=split.index(line);split[index:index+1]=[line[:8],line[8:]]
    reject('split-marker',split,local_predicate,'LOCK_LOCAL_POPULATION')
    split=list(local);index=split.index(line);offset=line.index(' slot=');split[index:index+1]=[line[:offset],line[offset:]]
    reject('split-body',split,local_predicate,'LOCK_LOCAL_FIELDS')
    reject('unknown-kind',replace(local,sample,lambda s:s.replace('[LOCAL]','[UNKNOWN]',1)),local_predicate,'LOCK_ATOMIC_KIND')
    reject('extra-field',replace(local,sample,lambda s:s+' extra=1'),local_predicate,'LOCK_LOCAL_FIELDS')
    reject('suffix-fragment',replace(local,sample,lambda s:s+' [REAPER]'),local_predicate,'LOCK_RECORD_FIELD')
    reject('duplicate-field',replace(local,sample,lambda s:s+' held=1'),local_predicate,'LOCK_RECORD_FIELD')
    reject('missing-field',replace(local,sample,lambda s:re.sub(r' held=\d+','',s)),local_predicate,'LOCK_LOCAL_FIELDS')
    reject('altered-count',replace(local,sample,lambda s:re.sub(r' count=\d+',' count=0',s)),local_predicate,'LOCK_LOCAL_COUNT_CONTEXT')
    check='[LOCK_VALIDATOR][CHECK]'
    reject('handler-failure',replace(local,check,lambda s:s.replace(' PASS ',' FAIL ',1)),local_predicate,'LOCK_LOCAL_HANDLER_ORACLE')
    reject('handler-suffix',replace(local,check,lambda s:s+' extra=1'),local_predicate,'LOCK_LOCAL_HANDLER_ORACLE')
    reject('handler-missing',[s for s in local if not s.startswith(check+' ')],local_predicate,'LOCK_LOCAL_HANDLER_ORACLE')
    for marker in ('[LOCK_STAT][SNAPSHOT]','[LOCK_STAT][CLASS]'):
        reject(marker+'-extra-field',replace(stats,marker,lambda s:s+' extra=1'),L.statistics,'LOCK_STAT_FIELDS')
        reject(marker+'-foreign-prefix',replace(stats,marker,lambda s:'foreign'+s),L.statistics,'LOCK_ATOMIC_PREFIX')
    reject('stats-end-suffix',replace(stats,'[LOCK_STAT][END]',lambda s:s+' extra=1'),L.statistics,'LOCK_STAT_COMPLETION')
    reject('stats-internal-fragment',replace(stats,'[LOCK_STAT][CLASS]',lambda s:s.replace(' acquired=',' [REAPER] acquired=',1)),L.statistics,'LOCK_RECORD_FIELD')
    reject('timing-extra-field',[timing[0]+' extra=1'],timing_predicate,'LOCK_TIMING_FIELDS')
    reject('timing-foreign-prefix',['foreign'+timing[0]],timing_predicate,'LOCK_ATOMIC_PREFIX')
    reject('timing-false-control',[timing[0].replace('enabled=1','enabled=0',1)],timing_predicate,'LOCK_TIMING_CONTROL_STATE')
    return dict(status='PASS',positives=positives,cases=cases,
                local_seed_sha256=E.identity(local),statistics_seed_sha256=E.identity(stats),
                timing_seed='Synthetic control record, no VM credit.',new_vm_boots=0)


def focal_population_controls(evidence):
    native=V.module('per-cpu-area');positive=native.local_proof(evidence)
    declaration=evidence/'local-boot-dispatch-plan.json'
    if not declaration.exists():return {'status':'NOT_APPLICABLE','reason':'Original focal series has no preparation successor.'}
    cases=[]
    for name,expected in [('wrong-profile-label','LOCAL_FOCAL_PROFILE_BINDING'),
                          ('mixed-series','LOCAL_FOCAL_SERIES_MIXED'),
                          ('removed-preparation','LOCAL_FOCAL_DISPATCH_PLAN_CHANGED')]:
        with tempfile.TemporaryDirectory(prefix='lock-focal-population-') as temporary:
            area=Path(temporary)
            for path in evidence.iterdir():
                (area/path.name).symlink_to(path.resolve(),target_is_directory=path.is_dir())
            index=json.loads((evidence/'local-boots.json').read_text())
            if name=='wrong-profile-label':index['runs'][0]['profile']='q35-tcg-smp4'
            if name=='mixed-series':
                # A fresh prepared series need not retain an original boot.
                # Supply real immutable bytes under a foreign private prefix
                # so the native series check, rather than missing I/O, rejects.
                original_path=index['runs'][0]['path'];E.safe(original_path)
                foreign=area/'local-boots-foreign';foreign.mkdir()
                (foreign/Path(original_path).name).symlink_to(
                    (evidence/original_path).resolve(),target_is_directory=True)
                index['runs'][0]['path']='local-boots-foreign/'+Path(original_path).name
            target=area/'local-boots.json';target.unlink();target.write_bytes(E.canonical(index))
            if name=='removed-preparation':
                plan=json.loads(declaration.read_text());plan['commands']=plan['commands'][1:]
                target=area/declaration.name;target.unlink();target.write_bytes(E.canonical(plan))
            try:native.local_proof(area)
            except ValueError as error:reason=str(error)
            else:raise ValueError('LOCK_FOCAL_MUTATION_ACCEPTED: '+name)
            E.require(reason==expected,'LOCK_FOCAL_WRONG_REJECTION: '+name+': '+reason)
            cases.append({'name':name,'status':'REJECTED','reason':reason})
    return {'status':'PASS','qualified_boots':positive['boots'],
            'actual_boots':positive['actual_boots'],'cases':cases,'new_vm_boots':0}


def registry_lock_seed(evidence, role=None):
    """Select one exact current capture carrying both original lock records."""
    E.require(__import__('wake_current').enabled(),'LOCK_FIXTURE_SEED_SCOPE')
    registry=V.module('scheduler-registry-accounting')
    expected=next(row for row in registry.roles() if row['name']=='kvm-smp8-1')
    role=expected if role is None else role
    E.require(E.canonical(role)==E.canonical(expected),'LOCK_FIXTURE_SEED_ROLE')
    source=Path(evidence)/'registry-accounting-boots'/role['name']
    proof=__import__('registry_accounting_evidence').positive(source,role)
    candidate=Path(evidence)/'candidates/selftest'
    identity=V.module('memory-observation-gate').verify_local_candidate(candidate)
    E.require(proof['identity']['candidate_id']==identity,'LOCK_FIXTURE_SEED_CANDIDATE')
    envelope=V.module('verify-device-mapping-cache').envelope(
        source,role['commands'],role['cpus'],'normal',role['accel'])
    E.require(set(L.COMMANDS)<=set(role['commands']),'LOCK_FIXTURE_SEED_COMMANDS')
    binding=dict(role=role,path=source.relative_to(evidence).as_posix(),identity=proof['identity'],
        raw={name:E.sha(source/name) for name in ('qemu-serial.log','framed.jsonl','result.json')},
        authority='One current registry/accounting capture, complete native role and frozen candidate verified; no new boot.')
    return source,envelope,binding


def registry_lock_seed_controls(evidence):
    _,_,binding=registry_lock_seed(evidence)
    registry_lock_seed(evidence,json.loads(E.canonical(binding['role'])))
    cases=[]
    for field,value in [('name','kvm-smp8-2'),('cpus',4),('cpus',True),('accel','tcg'),
                        ('kind','fault'),('repeat',99),('commands',L.COMMANDS),('unknown',1)]:
        changed=copy.deepcopy(binding['role']);changed[field]=value
        try:registry_lock_seed(evidence,changed)
        except ValueError as error:
            E.require(str(error)=='LOCK_FIXTURE_SEED_ROLE','LOCK_FIXTURE_SEED_CONTROL_REASON')
        else:raise ValueError('LOCK_FIXTURE_SEED_MUTATION_ACCEPTED: '+field)
        cases.append(dict(field=field,value=value,reason='LOCK_FIXTURE_SEED_ROLE'))
    return dict(status='PASS',positive=2,cases=cases,new_vm_boots=0)


def run(evidence):
    evidence=Path(evidence);binding=None
    if __import__('wake_current').enabled():
        source,envelope,binding=registry_lock_seed(evidence)
    else:
        rows=json.loads((evidence/'local-boots.json').read_text())['runs']
        commands=V.focal_commands(evidence)
        source=evidence/rows[0]['path'];V.verify(source,commands)
        envelope=V.module('verify-device-mapping-cache').envelope(source,commands,8,'normal','kvm')
    lines=envelope['serial'].splitlines();foundation=V.module('verify-memory-observation').FOUNDATION
    segments={row['payload']:foundation.transaction_segment(lines,row) for row in envelope['commands']
              if row['payload'].startswith('lockdiag ')}
    local=L.atomic_lines(segments['lockdiag check'],'[LOCK_VALIDATOR]',('[LOCAL]','[CHECK]'))
    stats=L.atomic_lines(segments['lockdiag stats'],'[LOCK_STAT]',('[SNAPSHOT]','[CLASS]','[END]'))
    L.local(local,envelope['topology']);L.statistics(stats);cases=[]
    atomic=atomic_record_controls(local,stats,envelope['topology'])
    def reject(name,changed,predicate,expected):
        try:predicate(changed)
        except ValueError as error:reason=str(error)
        else:raise ValueError('LOCK_DECODER_MUTATION_ACCEPTED: '+name)
        E.require(reason==expected,'LOCK_DECODER_NEGATIVE_REASON: '+name+': '+reason)
        cases.append({'name':name,'reason':reason,'fixture_sha256':E.identity(changed)})
    def field(lines,prefix,index,key,value):
        result=list(lines);matched=[i for i,line in enumerate(result) if line.startswith(prefix+' ')]
        i=matched[index];old=result[i]
        result[i],count=re.subn(r'(?<!\S)'+key+r'=\S+',key+'='+str(value),old)
        E.require(count==1 and old!=result[i],'LOCK_DECODER_FIXTURE_SITE');return result
    prefix='[LOCK_VALIDATOR][LOCAL]'
    for name,index,key,value,reason in [
        ('count',1,'count',0,'LOCK_LOCAL_COUNT_CONTEXT'),('irq-mask',1,'if',0,'LOCK_LOCAL_COUNT_CONTEXT'),
        ('wrong-task',2,'task',0,'LOCK_LOCAL_IDENTITY'),('owner',2,'first_owned',1,'LOCK_LOCAL_INSTANCE'),
        ('stale-instance',2,'first_generation',0,'LOCK_LOCAL_INSTANCE'),
        ('reordered-event',4,'sequence',0,'LOCK_LOCAL_SEQUENCE')]:
        reject(name,field(local,prefix,index,key,value),lambda lines:L.local(lines,envelope['topology']),reason)
    missing=list(local);missing.remove(next(line for line in missing if line.startswith(prefix+' ')))
    reject('missing-local-event',missing,lambda lines:L.local(lines,envelope['topology']),'LOCK_LOCAL_POPULATION')
    prefix='[LOCK_STAT][CLASS]';parsed=L.records(stats,prefix);first=parsed[0]
    for name,key,value,reason in [
        ('unreconciled-acquisition','acquired',first['acquired']+1,'LOCK_STAT_CONSERVATION'),
        ('invalid-as-valid','wait_invalid',first['wait_invalid']+1,'LOCK_STAT_SAMPLE_POPULATION'),
        ('false-zero-label','wait_state','unavailable' if first['wait_valid'] else 'measured','LOCK_STAT_MISSING_IS_NOT_ZERO'),
        ('wrong-maximum','wait_max',first['wait_total']+1,
         'LOCK_STAT_MAXIMUM_SUM' if first['wait_valid'] else 'LOCK_STAT_INVALID_MAXIMUM')]:
        reject(name,field(stats,prefix,0,key,value),L.statistics,reason)
    header=L.records(stats,'[LOCK_STAT][SNAPSHOT]')[0]
    reject('lost-inflight',field(stats,'[LOCK_STAT][SNAPSHOT]',0,'pending',header['pending']+1),L.statistics,'LOCK_STAT_INFLIGHT_SNAPSHOT')
    reject('promote-timing',field(stats,'[LOCK_STAT][SNAPSHOT]',0,'authority','qualified'),L.statistics,'LOCK_STAT_DOMAIN')
    reject('missing-collection',field(stats,'[LOCK_STAT][SNAPSHOT]',0,'collection',0),L.statistics,'LOCK_STAT_COLLECTION')
    reject('unknown-collection-state',field(stats,'[LOCK_STAT][SNAPSHOT]',0,'timing','unknown'),L.statistics,'LOCK_STAT_COLLECTION')
    # The explicit measured baseline supplies a separate positive seed for
    # maxima/sums even though ordinary/focal boots leave timestamps disabled.
    measured=evidence/'lock-statistics/q35-kvm-smp8-1'
    series=V.module('lock-validator').statistics(evidence,False)
    measured_lines=(measured/'qemu-serial.log').read_text().splitlines()
    measured_commands=[json.loads(line) for line in (measured/'framed.jsonl').read_text().splitlines()]
    measured_stats=next(L.atomic_lines(foundation.transaction_segment(measured_lines,row),'[LOCK_STAT]',('[SNAPSHOT]','[CLASS]','[END]')) for row in measured_commands
                        if row['payload']=='lockdiag stats' and
                        any(r['wait_valid'] for r in L.records(L.atomic_lines(foundation.transaction_segment(measured_lines,row),'[LOCK_STAT]',('[SNAPSHOT]','[CLASS]','[END]')),'[LOCK_STAT][CLASS]')))
    L.statistics(measured_stats)
    observed=L.records(measured_stats,'[LOCK_STAT][CLASS]')
    index=next(i for i,r in enumerate(observed) if r['wait_valid'])
    reject('measured-maximum-exceeds-sum',field(measured_stats,'[LOCK_STAT][CLASS]',index,'wait_max',observed[index]['wait_total']+1),
           L.statistics,'LOCK_STAT_MAXIMUM_SUM')
    control=L.atomic_lines(next(foundation.transaction_segment(measured_lines,row) for row in measured_commands if row['payload']=='lockdiag timing-on'),'[LOCK_STAT]',('[TIMING]',))
    L.timing_control(control,True)
    for key,value in [('enabled',0),('validation','disabled'),('counts','reset'),('collection',0)]:
        reject('timing-control-'+key,field(control,'[LOCK_STAT][TIMING]',0,key,value),lambda lines:L.timing_control(lines,True),
               'LOCK_TIMING_CONTROL_STATE')
    reversed_rows=list(stats);indices=[i for i,x in enumerate(stats) if x.startswith(prefix+' ')]
    reversed_rows[indices[0]],reversed_rows[indices[-1]]=reversed_rows[indices[-1]],reversed_rows[indices[0]]
    reject('wrong-sort',reversed_rows,L.statistics,'LOCK_STAT_SORT_ORDER')
    reject('wrong-class-name',field(stats,prefix,0,'name','foreign-class'),L.statistics,'LOCK_STAT_CLASS_IDENTITY')
    # Complete atomic CPU records can follow independently emitted reaper
    # fragments. Preserve the failing boot and test its original transactions.
    identity=evidence/'local-identity/q35-kvm-smp24'
    identity_commands=['cpulocal migration','cpulocal check','cpulocal migration','cpulocal check']
    if (evidence/'local-identity-retirement-plan.json').exists():
        # Authenticate every rejected capture and all declared retirement
        # boundaries before mutating the accepted final transaction.
        import migration_retirement as migration
        V.module('per-cpu-area').identity_populations(evidence,False)
        name=(migration.FINAL_ROLE if (evidence/migration.FINAL_PLAN).exists()
              else identity.name+'-after-retirement')
        identity=identity.with_name(name)
    elif (evidence/'local-identity-serial-plan.json').exists():
        V.module('per-cpu-area').identity_populations(evidence,False)
        identity=identity.with_name(identity.name+'-serial-complete')
    V.verify(identity,identity_commands)
    identity_envelope=V.module('verify-device-mapping-cache').envelope(identity,identity_commands,24,'normal','kvm')
    identity_lines=identity_envelope['serial'].splitlines()
    identity_segment=foundation.transaction_segment(identity_lines,identity_envelope['commands'][-1])
    bindings,bases=V.boot_binding(identity_envelope['serial'],identity_envelope['topology'],identity_envelope['root'])
    predicate=lambda lines:V.segment_proof(lines,'cpulocal check',identity_envelope['topology'],bases)
    positive=predicate(identity_segment)
    normalized=V.identity_atomic_lines(identity_segment)
    E.require(positive==predicate(normalized),'LOCAL_ATOMIC_POSITIVE_CHANGED')
    sample=next(line for line in normalized if line.startswith('[CPU_LOCAL][SAMPLE] '))
    reject('duplicate-atomic-sample',normalized+[sample],predicate,'LOCAL_SAMPLE_CPU_COVERAGE')
    omitted=list(normalized);omitted.remove(sample)
    reject('missing-atomic-sample',omitted,predicate,'LOCAL_SAMPLE_CPU_COVERAGE')
    hostile=list(normalized);hostile[hostile.index(sample)]='untrusted-prefix'+sample
    reject('foreign-atomic-prefix',hostile,predicate,'LOCAL_ATOMIC_PREFIX')
    split=list(normalized);i=split.index(sample);split[i:i+1]=[sample[:8],sample[8:]]
    reject('split-atomic-sample',split,predicate,'LOCAL_SAMPLE_CPU_COVERAGE')
    failed=[line.replace('[CPU_LOCAL][CHECK] PASS','[CPU_LOCAL][CHECK] FAIL') for line in normalized]
    reject('atomic-handler-failure',failed,predicate,'LOCAL_CHECK_END')
    terminal_seeds=[]
    for name in L.FAULTS:
        path=evidence/'lock-destructive'/name
        native=V.module('verify-memory-observation')
        native.verify_run(path/'qemu-serial.log',failure_experiment='lock-validator-'+name)
        raw=(path/'qemu-serial.log').read_text().splitlines()
        result=json.loads((path/'result.json').read_text())
        # Native framing above authenticates command, VM and terminal context.
        # These controls mutate only the terminal record predicate, not framing.
        top={int(s):(int(a),role) for s,a,role in re.findall(
            r'^\[SMP\]\[CPU\] ONLINE slot=(\d+) apic=(\d+) role=(BSP|AP)$','\n'.join(raw),re.M)}
        command=[json.loads(line) for line in (path/'framed.jsonl').read_text().splitlines()]
        terminal=lambda lines:L.destructive_records(path,lines,top,command,result,'lock-validator-'+name)
        terminal(raw)
        terminal_seeds.append({'name':name,'serial_sha256':E.sha(path/'qemu-serial.log')})
        reject(name+'-wrong-error',field(raw,'[LOCK_VALIDATOR][FAILURE]',0,'error',99),terminal,'LOCK_FAULT_ERROR')
        reject(name+'-wrong-cpu',field(raw,'[LOCK_VALIDATOR][FAILURE]',0,'cpu',999),terminal,'LOCK_FAULT_CPU_CONTEXT')
        reject(name+'-lost-chain',field(raw,'[LOCK_VALIDATOR][FAILURE]',0,'held',999),terminal,'LOCK_FAULT_HELD_CHAIN')
    # A disassembler presentation difference is not an opcode change. Seed
    # hashes still refer to the authenticated capture used for each mutation.
    decoder=V.module('per-cpu-codegen');seed=decoder.captured_seed(evidence)
    changed=re.sub(r',(?!\s)',', ',seed)
    if changed==seed:changed=seed.replace(', ', ',  ')
    canonical=lambda text:{name:[decoder.instruction_text(line) for line in body]
                           for name,body in decoder.bodies(text).items()}
    E.require(changed!=seed and canonical(changed)==canonical(seed),'GS_WHITESPACE_POSITIVE')
    decoder.inspect_kernel(changed)
    hostile=changed+'\n0000000000000001 <unapproved_writer>:\n   1:\twrgsbase %rax\n'
    reject('whitespace-does-not-hide-writer',hostile,decoder.inspect_kernel,'GS_UNAUTHORIZED_OPCODE')
    mutated=re.sub(r'^(\s*)[0-9a-f]+:',r'\g<1>ffffffff:',seed,count=1,flags=re.M)
    E.require(canonical(mutated)!=canonical(seed),'GS_CHANGED_ENDPOINT_ACCEPTED')
    native=V.module('lock-native-adapter-tests').run()
    result={'status':'PASS','cases':cases,'native_adapters':native,'atomic_records':atomic,
            'focal_population':focal_population_controls(evidence),
            'serial_completion':V.module('test-serial-completion').run(),
            'source_serial_sha256':E.sha(source/'qemu-serial.log'),
            'measured_serial_sha256':E.sha(measured/'qemu-serial.log'),'measured_boots':series['boots'],
            'atomic_identity_serial_sha256':E.sha(identity/'qemu-serial.log'),'terminal_seeds':terminal_seeds,
            'elf_sha256':E.sha(evidence/'candidates/selftest/kernel.elf'),
            'disassembler_seed_sha256':E.identity(seed),'presentation_positive_sha256':E.identity(changed),
            'authority':'Record and codegen decoder mutations; original handler/VM identity verified first; no new boots.'}
    if binding is not None:
        result.update(record_seed=binding,record_seed_controls=registry_lock_seed_controls(evidence))
    return result


def verify(evidence):
    result=run(evidence)
    E.require(result==json.loads((Path(evidence)/'lock-fixtures.json').read_text()),'LOCK_FIXTURE_REPLAY_CHANGED')
    return result
