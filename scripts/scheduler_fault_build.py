"""Exact diagnostic contracts for inherited fault-only compilation branches."""
import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import memory_evidence as E

HISTORICAL_WAIT = 'HOBBYOS_WAIT_NEGATIVE_IGNORE_PREBLOCK_CANCEL'
HISTORICAL_TIMER = 'void timers_test_fail_next_allocation(void);\n'

PROFILES = {
    'HOBBYOS_CLOCK_NEGATIVE_GLOBAL_ONLY_REGRESSION':
        ('kernel/src/core/clock.c', [('unused-function', 'decision_is')]),
    'HOBBYOS_CLOCK_NEGATIVE_LOCAL_BACKWARD':
        ('kernel/src/core/clock.c', [('unused-function', 'decision_is'), ('unused-parameter', 'retries')]),
    'HOBBYOS_MODAL_NEGATIVE_ACCEPT_STALE_TOKEN':
        ('kernel/src/shell/commands/cmd_modaltest.c', [('unused-parameter', 'token')]),
    HISTORICAL_WAIT:
        ('kernel/src/shell/commands/cmd_synctest.c', [('unused-variable', 'after')]),
    'HOBBYOS_TASKMAN_NEGATIVE_RENDER_ALL_ROWS':
        ('kernel/src/shell/commands/cmd_taskman.c', [('unused-parameter', 'visible')]),
    'HOBBYOS_TASKMAN_NEGATIVE_FIXED_128':
        ('kernel/src/shell/commands/cmd_taskmantest.c', [('unused-variable', 'captured'), ('unused-variable', 'expected')]),
}


def read(path):return json.loads(Path(path).read_text())


def extra_flags(macro):
    E.require(macro in PROFILES, 'FAULT_BUILD_UNKNOWN_PROFILE')
    kinds=sorted({kind for kind,_ in PROFILES[macro][1]})
    return ' '.join(['-D'+macro,*('-Wno-error='+kind for kind in kinds)])


def diagnostics(text,macro,source=None):
    original,expected=PROFILES[macro];source=source or original;found=[]
    for line in text.splitlines():
        E.require(': error:' not in line and ': fatal error:' not in line,'FAULT_BUILD_ERROR')
        if ': warning:' not in line:continue
        match=re.fullmatch(r'(.+):[0-9]+:[0-9]+: warning: (.+) \[-W([^\]]+)\]',line)
        E.require(match is not None and match[1]==source,'FAULT_BUILD_DIAGNOSTIC_SOURCE')
        symbol=re.fullmatch(r"unused (?:variable|parameter) ['‘]([A-Za-z0-9_]+)['’]",match[2])
        if not symbol:symbol=re.fullmatch(r"['‘]([A-Za-z0-9_]+)['’] defined but not used",match[2])
        E.require(symbol is not None,'FAULT_BUILD_DIAGNOSTIC_KIND')
        found.append((match[3],symbol[1]))
    E.require(sorted(found)==sorted(expected),'FAULT_BUILD_DIAGNOSTIC_POPULATION')
    return [{'kind':kind,'symbol':name} for kind,name in sorted(found)]


def diagnostic_controls(text,macro,source):
    warning=next(line for line in text.splitlines() if ': warning:' in line)
    cases=[]
    for name,changed,reason in [
        ('missing',text.replace(warning+'\n','',1),'FAULT_BUILD_DIAGNOSTIC_POPULATION'),
        ('duplicate',text+warning+'\n','FAULT_BUILD_DIAGNOSTIC_POPULATION'),
        ('wrong-source',text.replace(warning,warning.replace(source,source+'.wrong',1),1),'FAULT_BUILD_DIAGNOSTIC_SOURCE'),
        ('hidden','','FAULT_BUILD_DIAGNOSTIC_POPULATION'),
        ('compile-error',text+source+':1:1: error: unexpected\n','FAULT_BUILD_ERROR'),
    ]:
        actual=None
        try:diagnostics(changed,macro,source)
        except ValueError as error:actual=str(error)
        E.require(actual==reason,'FAULT_BUILD_CONTROL_REASON: '+name)
        cases.append({'name':name,'reason':actual,'status':'REJECTED'})
    return cases


def mutant(text,macro):
    kinds={kind for kind,_ in PROFILES[macro][1]}
    if 'unused-parameter' in kinds:
        extra='__attribute__((used)) static void extra_diagnostic(unsigned unexpected_unused) {}\n'
    elif 'unused-variable' in kinds:
        extra='__attribute__((used)) static void extra_diagnostic(void) { unsigned unexpected_unused; }\n'
    else:extra='static void unexpected_unused(void) {}\n'
    return text+'\n'+extra


def controls(output):
    output=Path(output);output.mkdir(parents=True,exist_ok=False);commands=[]
    # The archived sources need their original prototypes. Neither forced
    # include reaches current code. No historical object is linked.
    (output/'legacy-accessor.h').write_text('#include "smp_topology.h"\nbool smp_current_cpu_slot(cpu_slot_t *out_slot);\n')
    (output/'legacy-timer.h').write_text(HISTORICAL_TIMER)
    for macro,(name,_) in PROFILES.items():
        area=output/macro;area.mkdir();original=(E.ROOT/name).read_text()
        (area/'current.c').write_text(original)
        (area/'mutant.c').write_text(mutant(original,macro))
        accepted=subprocess.check_output(['git','show','df57f1f5998c8b9870479e465b766cc176a4efa9:'+name],cwd=E.ROOT)
        (area/'accepted.c').write_bytes(accepted)
        for role,source,extra in [('ordinary','current.c',''),('accepted','accepted.c','-D'+macro),
                                  ('declared','current.c',extra_flags(macro)),('mutant','mutant.c',extra_flags(macro))]:
            flags=['DEBUG_ASSERT=1','SELFTEST=1','SELFTEST_AUTORUN=0']
            if extra:flags+=['KERNEL_EXTRA_CFLAGS='+extra]
            make=['make','--no-print-directory','-s','-f','makefile','-f','-','fault-flags',*flags]
            expanded=subprocess.run(make,input='.PHONY: fault-flags\nfault-flags:\n\t@$(info FLAGS=$(CFLAGS_KERNEL)):\n',
                                    text=True,capture_output=True,check=True,cwd=E.ROOT)
            lines=[line[6:] for line in expanded.stdout.splitlines() if line.startswith('FLAGS=')]
            E.require(len(lines)==1,'FAULT_BUILD_MAKE_FLAGS')
            compiler=shlex.split(lines[0]);E.require('-Werror' in compiler,'FAULT_BUILD_STRICT_POLICY')
            if role=='accepted':
                compiler+=['-iquote',str(E.ROOT/'kernel/src/smp'),'-include',str(output/'legacy-accessor.h')]
                if macro==HISTORICAL_WAIT:
                    compiler+=['-include',str(output/'legacy-timer.h')]
            argv=['gcc',*compiler,'-iquote',str((E.ROOT/name).parent),'-c',str(area/source),'-o',str(area/(role+'.o'))]
            result=subprocess.run(argv,text=True,capture_output=True,cwd=E.ROOT,timeout=180,
                                  env={**os.environ,'LC_ALL':'C'})
            log=area/(role+'.log');log.write_text(result.stdout+result.stderr)
            commands.append({'macro':macro,'role':role,'source':name,'argv':argv,'make_argv':make,
                'flags':compiler,'exit_status':result.returncode,'log':log.relative_to(output).as_posix(),
                'log_sha256':E.sha(log)})
    E.write(output/'commands.json',{'commands':commands})
    result=verify_controls(output,require_receipt=False)
    E.write(output/'result.json',result);return result


def verify_controls(output,require_receipt=True):
    output=Path(output);commands=read(output/'commands.json')['commands'];proofs=[]
    E.require((output/'legacy-accessor.h').read_text()==
              '#include "smp_topology.h"\nbool smp_current_cpu_slot(cpu_slot_t *out_slot);\n',
              'FAULT_BUILD_ACCEPTED_DECLARATION')
    header=subprocess.check_output(['git','show','df57f1f5998c8b9870479e465b766cc176a4efa9:kernel/src/core/timers.h'],
                                   cwd=E.ROOT,text=True)
    E.require((output/'legacy-timer.h').read_text()==HISTORICAL_TIMER and
              header.splitlines(keepends=True).count(HISTORICAL_TIMER)==1,
              'FAULT_BUILD_ACCEPTED_TIMER_DECLARATION')
    E.require(len(commands)==len(PROFILES)*4,'FAULT_BUILD_CONTROL_POPULATION')
    for macro,(name,_) in PROFILES.items():
        area=output/macro;original=(E.ROOT/name).read_text()
        E.require((area/'current.c').read_text()==original and
                  (area/'mutant.c').read_text()==mutant(original,macro),'FAULT_BUILD_CONTROL_SOURCE')
        expected=subprocess.check_output(['git','show','df57f1f5998c8b9870479e465b766cc176a4efa9:'+name],cwd=E.ROOT)
        E.require((area/'accepted.c').read_bytes()==expected,'FAULT_BUILD_ACCEPTED_SOURCE')
        selected=[row for row in commands if row['macro']==macro]
        E.require([row['role'] for row in selected]==['ordinary','accepted','declared','mutant'],
                  'FAULT_BUILD_CONTROL_ROLES')
        texts={};paths={}
        for row in selected:
            role=row['role'];log=output/row['log'];text=log.read_text()
            E.require(E.sha(log)==row['log_sha256'] and row['exit_status']==(1 if role=='accepted' else 0),
                      'FAULT_BUILD_CONTROL_EXIT')
            allowed=shlex.split(extra_flags(macro))[1:] if role in ('declared','mutant') else []
            E.require('-Werror' in row['flags'] and [flag for flag in row['flags'] if flag.startswith('-Wno')]==allowed,
                      'FAULT_BUILD_CONTROL_FLAGS')
            paths[role]=row['argv'][row['argv'].index('-c')+1];texts[role]=text
            origin=Path(paths[role]).parent.parent
            expected_headers=[]
            if role=='accepted':
                expected_headers=[str(origin/'legacy-accessor.h')]
                if macro==HISTORICAL_WAIT:
                    expected_headers.append(str(origin/'legacy-timer.h'))
            argv=row['argv']
            E.require(argv[1:-6]==row['flags'] and
                      [argv[i+1] for i,x in enumerate(argv[:-1]) if x=='-include']==expected_headers and
                      not any(x.startswith('-include') and x!='-include' for x in argv),
                      'FAULT_BUILD_ACCEPTED_INCLUDES')
        E.require(texts['ordinary']=='','FAULT_BUILD_ORDINARY_WARNING')
        strict=texts['accepted']
        E.require(strict.count(': error:')==len(PROFILES[macro][1]) and ': warning:' not in strict,
                  'FAULT_BUILD_ACCEPTED_DIAGNOSTICS')
        diagnostics(strict.replace(': error:',': warning:').replace('[-Werror=','[-W'),macro,paths['accepted'])
        diagnostics(texts['declared'],macro,paths['declared'])
        reason=None
        try:diagnostics(texts['mutant'],macro,paths['mutant'])
        except ValueError as error:reason=str(error)
        E.require(reason=='FAULT_BUILD_DIAGNOSTIC_POPULATION' and 'unexpected_unused' in texts['mutant'],
                  'FAULT_BUILD_ACTUAL_MUTANT')
        cases=diagnostic_controls(texts['declared'],macro,paths['declared'])
        cases.append({'name':'actual-extra-unused-diagnostic','reason':reason,'status':'REJECTED'})
        proofs.append({'macro':macro,'source_sha256':E.sha(E.ROOT/name),'negative_controls':cases})
    result={'status':'PASS','producer_sha256':E.sha(Path(__file__)),'actual_compilations':len(commands),
            'profiles':proofs,'new_vm_boots':0,'authority':'Actual fault-only diagnostics; no guest-negative credit.'}
    if require_receipt:E.require(read(output/'result.json')==result,'FAULT_BUILD_CONTROL_REPLAY')
    return result


def verify(candidate,macro):
    candidate=Path(candidate);receipt=read(candidate/'build-receipt.json')
    profile=['DEBUG_ASSERT=1','SELFTEST=1','SELFTEST_AUTORUN=0','KERNEL_EXTRA_CFLAGS='+extra_flags(macro)]
    E.require(receipt['profile']==profile and receipt['status']=='PASS' and len(receipt['commands'])==2,
              'FAULT_BUILD_CANDIDATE_PROFILE')
    proofs=[]
    for target,row in zip(('kernel-check','image'),receipt['commands']):
        command_path=candidate/row['receipt'];command=read(command_path);log=candidate/row['output']
        E.require(E.sha(command_path)==row['receipt_sha256'] and E.sha(log)==row['output_sha256']==command['stdout_sha256'] and
                  command['exit_status']==0 and command['argv']==['make',target,'JOBS=4',*profile],
                  'FAULT_BUILD_CANONICAL_COMMAND')
        text=log.read_text()
        if target=='kernel-check':
            diagnostics(text,macro);E.require('kernel-check: PASS' in text,'FAULT_BUILD_KERNEL_CHECK')
        else:E.require(': warning:' not in text and ': error:' not in text,'FAULT_BUILD_IMAGE_WARNING')
        proofs.append({'target':target,'output_sha256':E.sha(log)})
    import per_cpu_evidence as V
    S=V.module('per-cpu-scheduler');S.verify_candidate_stack(candidate)
    stack=read(candidate/'stack-usage.json');command_path=Path(stack['command_receipt']);command=read(command_path)
    E.require(command['argv']==['make','stack-check','JOBS=4',*S.stack_flags(profile)],'FAULT_BUILD_STACK_FLAGS')
    log=command_path.with_name('stdout.log');diagnostics(log.read_text(),macro)
    proofs.append({'target':'stack-check','output_sha256':E.sha(log)})
    return {'status':'PASS_EXACT_FAULT_DIAGNOSTICS','macro':macro,'builds':proofs,'new_vm_boots':0}
