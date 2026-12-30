"""Constrain diagnostics from the inherited semaphore fault-injection profile."""
import json
from pathlib import Path
import re
import os
import shlex
import subprocess
import memory_evidence as E

SOURCE = 'kernel/src/shell/commands/cmd_synctest.c'
MACRO = 'HOBBYOS_SYNC_NEGATIVE_OLD_SEM_GAP'
DIAGNOSTICS = ('-Wno-error=unused-variable', '-Wno-error=unused-function')
EXPECTED = {
    ('unused-variable', 'previous_generation'),
    ('unused-variable', 'waiter_present'),
    ('unused-variable', 'failure_observation'),
    ('unused-variable', 'counts_ok'),
    ('unused-variable', 'noise_ok'),
    ('unused-function', 'boundary_emit_failure'),
}


def extra_flags(macro):
    E.require(re.fullmatch(r'HOBBYOS_[A-Z0-9_]+', macro) is not None,
              'NEGATIVE_BUILD_MACRO')
    return ' '.join(['-D' + macro, *(DIAGNOSTICS if macro == MACRO else ())])


def diagnostics(text, source=SOURCE):
    """Accept exactly the six known unreachable positive-path diagnostics."""
    found = []
    for line in text.splitlines():
        if ': error:' in line or ': fatal error:' in line:
            raise ValueError('NEGATIVE_BUILD_ERROR')
        if ': warning:' not in line:
            continue
        match = re.fullmatch(r'(.+):[0-9]+:[0-9]+: warning: (.+) \[-W([^\]]+)\]', line)
        E.require(match is not None and match[1] == source,
                  'NEGATIVE_BUILD_UNEXPECTED_DIAGNOSTIC')
        symbol = re.fullmatch(r"unused variable ['‘]([A-Za-z0-9_]+)['’]", match[2])
        if not symbol:
            symbol = re.fullmatch(r"['‘]([A-Za-z0-9_]+)['’] defined but not used", match[2])
        E.require(symbol is not None, 'NEGATIVE_BUILD_UNEXPECTED_DIAGNOSTIC')
        found.append((match[3], symbol[1]))
    E.require(len(found) == len(EXPECTED) and set(found) == EXPECTED,
              'NEGATIVE_BUILD_DIAGNOSTIC_POPULATION')
    return [{'kind': kind, 'symbol': symbol} for kind, symbol in sorted(found)]


def diagnostic_controls(text, source):
    lines=text.splitlines()
    warnings=[line for line in lines if ': warning:' in line]
    E.require(len(warnings)==6, 'NEGATIVE_BUILD_CONTROL_INPUT')
    cases=[]
    for name,changed,expected in [
        ('missing',text.replace(warnings[0]+'\n','',1),'NEGATIVE_BUILD_DIAGNOSTIC_POPULATION'),
        ('duplicate',text+warnings[0]+'\n','NEGATIVE_BUILD_DIAGNOSTIC_POPULATION'),
        ('wrong-file',text.replace(warnings[0],warnings[0].replace(source+':',source+'.unrelated:',1),1),'NEGATIVE_BUILD_UNEXPECTED_DIAGNOSTIC'),
        ('other-warning',text+source+':1:1: warning: unrelated diagnostic [-Wformat]\n','NEGATIVE_BUILD_UNEXPECTED_DIAGNOSTIC'),
        ('compile-error',text+source+':1:1: error: invalid type\n','NEGATIVE_BUILD_ERROR'),
        ('warnings-hidden','','NEGATIVE_BUILD_DIAGNOSTIC_POPULATION'),
    ]:
        reason=None
        try:diagnostics(changed,source)
        except ValueError as error:reason=str(error)
        E.require(reason==expected, 'NEGATIVE_BUILD_CONTROL_REASON: '+name)
        cases.append({'name':name,'status':'REJECTED','reason':reason})
    return cases


def controls(output):
    """Compile the real command, retaining strict roles and one causal mutant."""
    output=Path(output);output.mkdir(parents=True,exist_ok=False)
    original=(E.ROOT/SOURCE).read_text()
    anchor='    sync_boundary_test_t *test = (sync_boundary_test_t *)ctx;'
    E.require(original.count(anchor)==1, 'NEGATIVE_BUILD_MUTANT_ANCHOR')
    current=output/'current.c';current.write_text(original)
    mutant=output/'extra-warning.c'
    mutant.write_text(original.replace(anchor,'    unsigned unrelated_unused_probe;\n'+anchor))
    commands=[]
    for name,source,extra in [
        ('ordinary',current,''),('strict-fault',current,'-D'+MACRO),
        ('declared-fault',current,extra_flags(MACRO)),
        ('unrelated-warning',mutant,extra_flags(MACRO)),
    ]:
        body='.PHONY: negative-build-observe\nnegative-build-observe:\n\t@$(info FLAGS=$(CFLAGS_KERNEL)):\n'
        flags=['DEBUG_ASSERT=1','SELFTEST=1','SELFTEST_AUTORUN=0']
        if extra:flags+=['KERNEL_EXTRA_CFLAGS='+extra]
        make=['make','--no-print-directory','-s','-f','makefile','-f','-',
              'negative-build-observe',*flags]
        expanded=subprocess.run(make,input=body,text=True,capture_output=True,
                                cwd=E.ROOT,check=True,timeout=180)
        matches=[line[6:] for line in expanded.stdout.splitlines() if line.startswith('FLAGS=')]
        E.require(len(matches)==1, 'NEGATIVE_BUILD_MAKE_FLAGS')
        compiler_flags=shlex.split(matches[0])
        E.require('-Werror' in compiler_flags and '-Werror=implicit-function-declaration' in compiler_flags,
                  'NEGATIVE_BUILD_STRICT_POLICY')
        argv=['gcc',*compiler_flags,'-iquote',str((E.ROOT/SOURCE).parent),
              '-c',str(source),'-o',str(output/(name+'.o'))]
        result=subprocess.run(argv,cwd=E.ROOT,text=True,capture_output=True,timeout=180,
                              env={**os.environ,'LC_ALL':'C'})
        log=output/(name+'.log');log.write_text(result.stdout+result.stderr)
        commands.append({'name':name,'argv':argv,'flags':compiler_flags,'make_argv':make,
                         'source':source.name,'exit_status':result.returncode,
                         'log':log.name,'log_sha256':E.sha(log)})
    E.write(output/'commands.json',{'commands':commands})
    result=_verify_controls(output)
    E.write(output/'result.json',result)
    return result


def _verify_controls(output):
    output=Path(output)
    original=(E.ROOT/SOURCE).read_text()
    E.require((output/'current.c').read_text()==original, 'NEGATIVE_BUILD_CONTROL_SOURCE')
    anchor='    sync_boundary_test_t *test = (sync_boundary_test_t *)ctx;'
    E.require((output/'extra-warning.c').read_text()==original.replace(
        anchor,'    unsigned unrelated_unused_probe;\n'+anchor), 'NEGATIVE_BUILD_CONTROL_MUTANT')
    commands=json.loads((output/'commands.json').read_text())['commands']
    E.require([row['name'] for row in commands]==['ordinary','strict-fault','declared-fault','unrelated-warning'],
              'NEGATIVE_BUILD_CONTROL_ROLES')
    texts={}
    for row in commands:
        log=output/row['log'];E.require(E.sha(log)==row['log_sha256'], 'NEGATIVE_BUILD_CONTROL_LOG')
        E.require('-Werror' in row['flags'], 'NEGATIVE_BUILD_STRICT_POLICY')
        extra=tuple(flag for flag in row['flags'] if flag.startswith('-Wno'))
        E.require(extra==(DIAGNOSTICS if row['name'] in ('declared-fault','unrelated-warning') else ()),
                  'NEGATIVE_BUILD_DIAGNOSTIC_SCOPE')
        E.require(row['exit_status']==(1 if row['name']=='strict-fault' else 0),
                  'NEGATIVE_BUILD_CONTROL_EXIT')
        texts[row['name']]=log.read_text()
    E.require(texts['ordinary']=='', 'NEGATIVE_BUILD_ORDINARY_WARNING')
    source=commands[1]['argv'][commands[1]['argv'].index('-c')+1]
    strict=texts['strict-fault']
    E.require(strict.count(': error:')==6 and ': warning:' not in strict,
              'NEGATIVE_BUILD_ORIGINAL_FAILURE')
    diagnostics(strict.replace(': error:',': warning:').replace('[-Werror=','[-W'),source)
    diagnostics(texts['declared-fault'],source)
    mutant=commands[3]['argv'][commands[3]['argv'].index('-c')+1]
    reason=None
    try:diagnostics(texts['unrelated-warning'],mutant)
    except ValueError as error:reason=str(error)
    E.require(reason=='NEGATIVE_BUILD_DIAGNOSTIC_POPULATION' and
              'unrelated_unused_probe' in texts['unrelated-warning'], 'NEGATIVE_BUILD_MUTANT_REASON')
    cases=diagnostic_controls(texts['declared-fault'],source)
    cases.append({'name':'actual-unrelated-unused-variable','status':'REJECTED','reason':reason})
    history=None
    if (output/'collector-failure.json').exists():
        failure=json.loads((output/'collector-failure.json').read_text())
        E.require(failure['exit_status']==1 and
                  failure['reason']=='NEGATIVE_BUILD_CONTROL_REASON: wrong-file' and
                  failure['producer_sha256']==E.sha(output/'rejected-producer.py') and
                  failure['commands_sha256']==E.sha(output/'commands.json'),
                  'NEGATIVE_BUILD_ORIGINAL_CONTROL_FAILURE')
        history={'original':'FAILED_SYNTHETIC_WRONG_FILE_CONTROL',
                 'original_receipt_sha256':E.sha(output/'collector-failure.json'),
                 'completion':'PASS_NATIVE_REPLAY','repeated_compilations':0}
    return {'status':'PASS','actual_compilations':4,'source_sha256':E.sha(E.ROOT/SOURCE),
            'producer_sha256':E.sha(Path(__file__)),'negative_controls':cases,
            'ordinary_warnings':0,'declared_fault_warnings':6,'new_vm_boots':0,
            'collection_history':history,
            'authority':'Actual C compilation and bounded diagnostic controls; no guest negative credit.'}


def verify_controls(output):
    result=_verify_controls(Path(output))
    E.require(result==json.loads((Path(output)/'result.json').read_text()),
              'NEGATIVE_BUILD_CONTROL_REPLAY')
    return result


def verify(candidate):
    """Consume real canonical build logs before the negative VM may start."""
    candidate = Path(candidate)
    receipt = json.loads((candidate / 'build-receipt.json').read_text())
    profile = dict(item.split('=', 1) for item in receipt['profile'])
    E.require(profile == {'DEBUG_ASSERT': '1', 'SELFTEST': '1',
                         'SELFTEST_AUTORUN': '0',
                         'KERNEL_EXTRA_CFLAGS': extra_flags(MACRO)},
              'NEGATIVE_BUILD_PROFILE')
    E.require(receipt['status'] == 'PASS' and len(receipt['commands']) == 2,
              'NEGATIVE_BUILD_CANONICAL_ROLES')
    proofs = []
    for index, record in enumerate(receipt['commands']):
        command_path = candidate / record['receipt']
        log_path = candidate / record['output']
        command = json.loads(command_path.read_text())
        E.require(E.sha(command_path) == record['receipt_sha256'] and
                  E.sha(log_path) == record['output_sha256'] == command['stdout_sha256'] and
                  command['exit_status'] == 0 and
                  command['argv'] == ['make', ('kernel-check', 'image')[index],
                                      'JOBS=4', *receipt['profile']],
                  'NEGATIVE_BUILD_COMMAND')
        text = log_path.read_text()
        if index == 0:
            warnings = diagnostics(text)
            E.require('kernel-check: PASS' in text, 'NEGATIVE_BUILD_CANONICAL_RESULT')
        else:
            E.require(': warning:' not in text and ': error:' not in text,
                      'NEGATIVE_BUILD_IMAGE_DIAGNOSTIC')
            warnings = []
        proofs.append({'target': ('kernel-check', 'image')[index],
                       'output_sha256': E.sha(log_path), 'diagnostics': warnings})
    stack = json.loads((candidate / 'stack-usage.json').read_text())
    command_path = Path(stack['command_receipt'])
    command = json.loads(command_path.read_text())
    log_path = command_path.with_name('stdout.log')
    import per_cpu_evidence as V
    expected_stack=['make','stack-check','JOBS=4',
                    *V.module('per-cpu-scheduler').stack_flags(receipt['profile'])]
    E.require(E.sha(command_path) == stack['command_sha256'] and
              E.sha(log_path) == command['stdout_sha256'] and command['exit_status'] == 0 and
              command['argv']==expected_stack and
              stack['elf_sha256'] == E.sha(candidate / 'kernel.elf'),
              'NEGATIVE_BUILD_STACK_IDENTITY')
    text = log_path.read_text()
    proofs.append({'target': 'stack-check', 'output_sha256': E.sha(log_path),
                   'diagnostics': diagnostics(text)})
    E.require('stack-check: PASS' in text, 'NEGATIVE_BUILD_STACK_RESULT')
    return {'status': 'PASS_EXACT_NEGATIVE_DIAGNOSTICS', 'macro': MACRO,
            'source_sha256': E.sha(E.ROOT / SOURCE), 'builds': proofs,
            'normal_profiles_changed': False, 'guest_negative_credit': 0}
