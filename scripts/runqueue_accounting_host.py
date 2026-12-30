"""Retain registry/accounting causal tests with explicit queue-owned callers."""
import importlib.util
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def producer():
    spec = importlib.util.spec_from_file_location('queue_registry_host_runner',
                         ROOT/'scripts/scheduler-registry-accounting-host.py')
    native = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(native)
    original_inputs, original_compile = native.inputs, native.compile_arguments
    native.INTEGRATION = 'scripts/per-cpu-runqueue-accounting-host.c'
    mutants = []
    for row in native.MUTANTS:
        name, path, before, after, reason, target = row
        if name == 'unprotected-registry':
            before = '    } else spin_lock(&g_task_registry_lock);'
            after = '    } else { /* Mutation: omit blocking registry exclusion. */ }'
        elif name == 'reference-released-before-copy':
            before = '    scheduler_task_transaction_t transaction=scheduler_task_read(reference->task);\n    uint64_t now_ns=clock_monotonic_ns();'
            after = ('    task_t *stale=reference->task;\n    scheduler_reference_put(reference);\n'
                     '    scheduler_task_transaction_t transaction=scheduler_task_read(stale);\n'
                     '    uint64_t now_ns=clock_monotonic_ns();')
        elif name == 'lost-reschedule-on-miss':
            before = '           the pending request and retry at the next scheduling boundary. */\n        interrupts_request_reschedule();'
            after = before.replace('interrupts_request_reschedule();', '(void)interrupts_consume_reschedule();')
        mutants.append((name, path, before, after, reason, target))
    native.MUTANTS = mutants

    def inputs():
        result = original_inputs()
        for path in ('scripts/runqueue_accounting_host.py',
                     'kernel/src/core/scheduler_runqueue.c', 'kernel/src/core/task_observation.c',
                     'kernel/src/core/task_observation_cut.c','kernel/src/core/reschedule_ipi.c'):
            result[path] = native.sha(ROOT/path)
        return dict(sorted(result.items()))

    def compile_arguments(target, mode, binary, mutation=None, source_root=ROOT):
        argv = original_compile(target, mode, binary, mutation, source_root)
        if target == 'integration':
            argv[-3:-3] = ['kernel/src/core/scheduler_runqueue.c', 'kernel/src/core/task_observation.c',
                          'kernel/src/core/task_observation_cut.c','kernel/src/core/reschedule_ipi.c']
        return argv

    native.inputs, native.compile_arguments = inputs, compile_arguments
    return native
