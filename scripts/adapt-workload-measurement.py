#!/usr/bin/env python3
"""Add the common opt-in measurement window to an already identified W1 copy.

Call only on a new derivative tree. Original trees and previous captures remain
immutable. The caller binds input/output manifests, builds and reader inventory.
"""
import argparse
import difflib
import hashlib
import json
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
GUARD = '#if defined(HOBBYOS_MEASUREMENT_PLAN) || defined(HOBBYOS_SERIAL_WORKLOAD_MEASURE)'
OPT = '#ifdef HOBBYOS_SERIAL_WORKLOAD_MEASURE'


def replace(text, before, after):
    assert text.count(before) == 1, ('adaptation anchor', before[:120], text.count(before))
    return text.replace(before, after)


def conditional(text, marker):
    position = text.index(marker)
    prefix = text[:position]
    start = max(prefix.rfind(GUARD), prefix.rfind(OPT))
    assert start >= 0
    depth = 0
    end = start
    for line in text[start:].splitlines(True):
        if line.startswith('#if'):
            depth += 1
        elif line.startswith('#endif'):
            depth -= 1
        end += len(line)
        if not depth:
            return text[start:end].replace(GUARD, OPT)
    raise AssertionError('unclosed conditional')


def function(text, signature):
    start = text.index(signature)
    brace = text.index('{', start)
    depth = 0
    for end in range(brace, len(text)):
        if text[end] == '{':
            depth += 1
        elif text[end] == '}':
            depth -= 1
        if not depth:
            return text[start:end+2]
    raise AssertionError('unclosed function')


def run(source, output):
    source, output = source.resolve(), output.resolve()
    assert source != ROOT and source.is_dir() and not output.exists()
    before, after = {}, {}

    def read(name):
        value = (source/name).read_text()
        before[name] = value
        return value

    def fresh(name):
        return (ROOT/name).read_text()

    name = 'kernel/src/shell/commands/cmd_concurrency.c'
    text, current = read(name), fresh(name)
    assert 'HOBBYOS_MEASUREMENT_PLAN' not in text and 'HOBBYOS_SERIAL_WORKLOAD_MEASURE' not in text
    def block(marker):
        return conditional(current, marker)
    inserts = [
        ('#include "cmd_accounttest.h"\n', block('#include "cmd_lockdiag.h"')),
        ('#include "../../libc/memory.h"\n', block('#include "../../memory/heap.h"').replace(
            '#include "../../memory/heap.h"',
            '#include "../../memory/heap.h"\n#include "../../core/clocksource.h"')),
        ('static uint64_t g_deadline;\n', block('static uint64_t *slot_batches;')),
        ('            worker->participating_slots |= UINT64_C(1) << pin.slot;\n',
         block('++slot_batches[')),
        ('            scheduler_cpu_unpin(&pin);\n        }\n', block('else ++worker->wait_errors;')),
        ('    memset(g_initial_wait, 0, sizeof(g_initial_wait));\n',
         block('char *stats_args[]') + block('size_t bytes = (size_t)requested')),
        ('    end = clock_monotonic_ns();\n', block('bool measured = timed')),
        ('    clock_stats_snapshot(&clock_after);\n',
         block('if (cmd_lockdiag(2, stats_args))') + block('if (measured) export_counts();')),
        ('            continue; /* Never inspect fields still owned by a running worker. */\n',
         block('uint64_t total = 0;')),
        ('    unsigned recorder = 0;\n', block('if (retired && slot_batches)')),
    ]
    # Later references guard the 64-bit participation mask. Preserve that guard.
    mask, insert = inserts[3]
    if mask not in text:
        inserts[3] = ('            if (pin.slot < 64) worker->participating_slots |= UINT64_C(1) << pin.slot;\n', insert)
    for anchor, addition in inserts:
        text = replace(text, anchor, anchor+addition)
    anchor = 'static uint64_t arithmetic_batch(uint64_t value)'
    text = replace(text, anchor, block('static void export_counts(void)')+'\n'+anchor)
    anchor = function(text, 'static bool pack_hex(')
    text = replace(text, anchor, anchor+'\n'+block('static bool pack_events('))
    anchor = '    begin = clock_monotonic_ns();\n'
    text = replace(text, anchor, block('bool timed = ok')+anchor)
    encoding = block('for (uint32_t i = 0; i < snapshot->events && i < CONCURRENCY_EVENT_CAPACITY; i += 4u)')
    legacy = encoding.split('#else\n', 1)[1].rsplit('#endif\n', 1)[0]
    text = replace(text, legacy, encoding)
    after[name] = text

    name = 'kernel/src/core/lock_graph.h'
    text, current = read(name), fresh(name)
    anchor = '    uint64_t pending, owned; /* Filled only in a coherent copy-only snapshot. */\n'
    after[name] = replace(text, anchor, anchor+conditional(current, 'uint64_t collection, recent_wait_max'))
    name = 'kernel/src/core/lock_graph.c'
    text, current = read(name), fresh(name)
    old = function(text, 'static bool sample(')
    replacement = function(current, 'static bool sample(').replace(GUARD, OPT)
    # The only new graph behavior is inside the new opt-in guards.
    stripped = replacement
    while OPT in stripped:
        start = stripped.index(OPT)
        end = stripped.index('#endif\n', start)+len('#endif\n')
        stripped = stripped[:start]+stripped[end:]
    assert old == stripped, 'historical sample differs beyond the measurement additions'
    after[name] = replace(text, old, replacement)

    name = 'kernel/src/core/lock_validator.h'
    text, current = read(name), fresh(name)
    anchor = 'lock_stamp_t lock_validator_stamp(void);\n'
    after[name] = replace(text, anchor, anchor+conditional(current, 'unsigned lock_validator_sample_divisor(void);'))
    name = 'kernel/src/core/lock_validator.c'
    text, current = read(name), fresh(name)
    anchor = 'void lock_validator_acquired('
    text = replace(text, anchor, conditional(current, 'unsigned lock_validator_sample_divisor(void)')+'\n'+anchor)
    header = (source/'kernel/src/core/lock_graph.h').read_text()
    assert 'lock_held_t held[LOCK_GRAPH_CONTEXTS][LOCK_GRAPH_DEPTH];' in header
    text = replace(text, 'lock_stamp_t now=lock_validator_stamp();',
                   'lock_stamp_t now=lock_validator_attempt_stamp(\n'
                   '        g_lock_graph.held[c.cpu][token.entry].sequence);')
    after[name] = text
    name = 'kernel/src/core/spinlock.c'
    text = read(name)
    assert text.count('lock_validator_stamp()') == 4
    after[name] = text.replace('lock_validator_stamp()', 'lock_validator_attempt_stamp(validation.attempt.token)')

    name = 'makefile'
    text, current = read(name), fresh(name)
    start = current.index('SERIAL_WORKLOAD_MEASURE ?= 0\n')
    end = current.index('SERIAL_WORKLOAD_REBOOT ?= 0\n', start)
    anchor = 'SERIAL_WORKLOAD_IO ?= 0\n'
    text = replace(text, anchor, anchor+current[start:end])
    text = replace(text, "$(SERIAL_WORKLOAD_REBOOT)' > $@.tmp",
                   "$(SERIAL_WORKLOAD_REBOOT) $(SERIAL_WORKLOAD_MEASURE)' > $@.tmp")
    text = replace(text, 'SERIAL_WORKLOAD_CONTROL=0 ', 'SERIAL_WORKLOAD_CONTROL=0 SERIAL_WORKLOAD_MEASURE=0 ')
    after[name] = text

    patch = ''.join(line for name in before for line in difflib.unified_diff(
        before[name].splitlines(True), after[name].splitlines(True),
        fromfile='parent/'+name, tofile='measurement/'+name))
    output.mkdir(parents=True)
    (output/'measurement.diff').write_text(patch)
    digest = lambda text: hashlib.sha256(text.encode()).hexdigest()
    result = dict(profile='lock-window-v1', before={n:digest(s) for n,s in before.items()},
                  after={n:digest(s) for n,s in after.items()}, patch_sha256=digest(patch),
                  scope='Common lab lock windows, real enclosing stats, CPU batch endpoints and post-window lossless encoding; original clock/scheduler/workloads retained',
                  qualification='PENDING_CANONICAL_HOSTED_AND_GUEST_VALIDATION', physical_credit=False)
    (output/'adaptation.json').write_text(json.dumps(result, indent=2)+'\n')
    for name, text in after.items():
        (source/name).write_text(text)
    print(json.dumps(result, indent=2))


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--source', type=Path, required=True)
    p.add_argument('--output', type=Path, required=True)
    args = p.parse_args()
    run(args.source, args.output)
