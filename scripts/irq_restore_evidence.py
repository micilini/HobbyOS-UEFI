"""Actual uninstrumented IRQ restoration, GS counter and causal source controls."""
import argparse
import json
from pathlib import Path
import re
import resource
import subprocess
import tempfile
import memory_evidence as E
import tlb_current as T

SOURCES = ('kernel/src/core/preempt.c', 'kernel/src/core/idt.c',
           'kernel/src/core/preempt.h', 'kernel/src/core/idt.h',
           'kernel/src/core/lock_validator.h', 'kernel/src/core/lock_classes.h',
           'kernel/src/core/interrupt_context.h', 'kernel/src/core/interrupts.h',
           'kernel/src/core/scheduler.h', 'kernel/src/smp/cpu_local.h',
           'scripts/irq_restore_boundary_test.c', 'scripts/irq_restore_evidence.py',
           'scripts/tlb_current.py')


def directory(evidence):
    # Preserve the original incomplete extraction receipt. This role adds the
    # actual header dependency; it still tests the uninstrumented restore path.
    name='restore-boundary-lock-context' if __import__('lock_validator_current').enabled() else 'restore-boundary'
    return Path(evidence)/'local-host'/name


def hosted(preempt, idt):
    """Substitute only privileged IF instructions; compile actual C and GS RMW."""
    pattern = r'__asm__ volatile\("pushq %0; popfq" :: "r"\(flags\) : "memory", "cc"\);'
    preempt, count = re.subn(pattern, 'host_restore_flags(flags);', preempt)
    E.require(count == 1, 'RESTORE_COUNTER_PRIVILEGE_SEAM')
    functions = T.functions(idt)
    body = functions['irq_restore'] + '\n' + functions['enable_interrupts']
    body, count = re.subn(pattern, 'host_restore_flags(flags);', body)
    E.require(count == 1, 'RESTORE_IDT_PRIVILEGE_SEAM')
    body, count = re.subn(r'__asm__ volatile\("sti" ::: "memory"\);',
                         'host_restore_flags(512u);', body)
    E.require(count == 1, 'RESTORE_ENABLE_PRIVILEGE_SEAM')
    return 'void host_restore_flags(unsigned long);\n' + preempt, body


def mutations():
    # Move only the preemption check across POPFQ. Preserve the timing hook.
    check = '    preempt_irq_restore_before(flags);'
    restore = ('#ifdef HOBBYOS_INPUT_TIMING\n'
               '    input_intervals_restore(flags);\n'
               '#endif\n'
               '    __asm__ volatile("pushq %0; popfq" :: "r"(flags) : "memory", "cc");')
    return [
        ('missing-restore-check', 'idt', check, '',
         'reschedule check delayed until after IF restoration'),
        ('late-restore-check', 'idt',
         check + '\n' + restore, restore + '\n' + check,
         'reschedule check delayed until after IF restoration'),
        ('missing-enable-check', 'idt', '    preempt_irq_restore_before(512u);', '',
         'host_if&&checks==1&&!area.need_resched&&!area.preempt_count'),
        ('masked-caller-scheduled', 'preempt',
         '    if (!(restored_flags & 512u)) return;\n    if (irq_is_enabled()) preempt_check_resched();',
         '    (void)restored_flags;\n    if (irq_is_enabled()) preempt_check_resched();',
         '!host_if&&!checks&&area.need_resched'),
        ('external-count-ignored', 'preempt', 'bool eligible = !preempt_count()',
         'bool eligible = true', '!host_if&&!area.preempt_count&&!depth&&!area.exception_depth'),
        ('irq-context-ignored', 'preempt', ' && !context.depth &&', ' &&',
         '!host_if&&!area.preempt_count&&!depth&&!area.exception_depth'),
        ('exception-context-ignored', 'preempt', ' && !area->exception_depth', '',
         '!host_if&&!area.preempt_count&&!depth&&!area.exception_depth'),
        ('duplicate-restore-check', 'idt', '    preempt_irq_restore_before(flags);',
         '    preempt_irq_restore_before(flags);\n    preempt_irq_restore_before(flags);',
         'host_if&&checks==1&&area.need_resched'),
    ]


def run(output):
    output = Path(output); output.mkdir(parents=True, exist_ok=False)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    frozen = {p: E.sha(E.ROOT/p) for p in SOURCES}
    E.write(output/'source-before.json', frozen)
    preempt = (E.ROOT/SOURCES[0]).read_text()
    idt = (E.ROOT/SOURCES[1]).read_text()
    commands = []
    with tempfile.TemporaryDirectory(prefix='hobbyos-irq-restore-') as temporary:
        directory = Path(temporary)
        cases = [('normal', [], None), ('ubsan', ['-fsanitize=undefined', '-fno-sanitize-recover=all'], None),
                 ('asan', ['-fsanitize=address'], None)]
        cases += [(row[0], [], row) for row in mutations()]
        for name, flags, mutation in cases:
            p, i = preempt, idt
            if mutation:
                _, target, old, new, diagnostic = mutation
                text = p if target == 'preempt' else i
                E.require(text.count(old) == 1, 'RESTORE_MUTATION_SITE: '+name)
                text = text.replace(old, new)
                if target == 'preempt': p = text
                else: i = text
            p, body = hosted(p, i)
            (directory/'preempt.c').write_text(p)
            (directory/'restore-body.inc').write_text(body)
            binary = directory/name
            argv = ['gcc', '-std=gnu11', '-O2', '-g', '-Wall', '-Wextra', '-Werror',
                    '-fno-pie', '-no-pie', '-DHOBBYOS_IRQ_LATENCY=0',
                    '-I'+str(E.ROOT/'kernel/src'), '-I'+str(directory),
                    '-iquote', str(E.ROOT/'kernel/src/core'), *flags,
                    str(E.ROOT/'scripts/irq_restore_boundary_test.c'),
                    str(directory/'preempt.c'), '-o', str(binary)]
            for kind, args in [('compile', argv), ('execute', [str(binary)])]:
                result = subprocess.run(args, cwd=E.ROOT, capture_output=True, text=True, timeout=90)
                log = output/(name+'-'+kind+'.log'); log.write_text(result.stdout+result.stderr)
                row = dict(name=name, kind=kind, argv=args, exit_status=result.returncode,
                           log=log.name, sha256=E.sha(log))
                commands.append(row); E.write(output/(name+'-'+kind+'.json'), row)
                if mutation and kind == 'execute':
                    E.require(result.returncode == -6 and diagnostic in result.stderr,
                              'RESTORE_WRONG_NEGATIVE: '+name)
                else:
                    E.require(result.returncode == 0, 'RESTORE_COMMAND_FAILED: '+name+'-'+kind)
                    if kind == 'execute':
                        E.require(result.stdout == 'PASS actual restore boundary cases=8\n',
                                  'RESTORE_CASE_POPULATION')
    E.require(frozen == {p: E.sha(E.ROOT/p) for p in SOURCES}, 'RESTORE_SOURCE_CHANGED')
    result = dict(schema=1, status='PASS', executions=3, cases_per_execution=8,
                  negative_executions=len(mutations()), source=frozen, commands=commands,
                  authority='Actual idt/preempt C and GS instructions; IF delivery and scheduler service are hosted. Zero guest boot credit.')
    E.write(output/'result.json', result)
    return result


def verify(output):
    output = Path(output); result = json.loads((output/'result.json').read_text())
    E.require(result['status'] == 'PASS' and result['executions'] == 3 and
              result['cases_per_execution'] == 8 and result['negative_executions'] == 8,
              'RESTORE_HOST_POPULATION')
    E.require(result['source'] == {p: E.sha(E.ROOT/p) for p in SOURCES}, 'RESTORE_HOST_SOURCE')
    negative = {r[0]: r[-1] for r in mutations()}
    E.require([(r['name'], r['kind']) for r in result['commands']] ==
              [(n, k) for n in ['normal', 'ubsan', 'asan', *negative] for k in ('compile', 'execute')],
              'RESTORE_HOST_COMMAND_COVERAGE')
    for row in result['commands']:
        log = output/row['log']; E.require(E.sha(log) == row['sha256'], 'RESTORE_HOST_LOG')
        if row['name'] in negative and row['kind'] == 'execute':
            E.require(row['exit_status'] == -6 and negative[row['name']] in log.read_text(),
                      'RESTORE_HOST_NEGATIVE')
        else:
            E.require(row['exit_status'] == 0, 'RESTORE_HOST_EXIT')
            if row['kind'] == 'execute':
                E.require(log.read_text() == 'PASS actual restore boundary cases=8\n', 'RESTORE_HOST_POSITIVE')
    return result


if __name__ == '__main__':
    parser = argparse.ArgumentParser(); parser.add_argument('--evidence', type=Path, required=True)
    result = run(parser.parse_args().evidence)
    print(json.dumps({k: result[k] for k in ('status', 'executions', 'negative_executions')}))
