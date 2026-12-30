#!/usr/bin/env python3
"""Enclosing snapshots, historical class inventories and per-CPU work totals."""
import copy
from pathlib import Path
import re
import unittest
import workload_measurement as M

ROOT = Path(__file__).resolve().parents[1]
NAMES = re.findall(r' X\([A-Z0-9_]+, "([a-z-]+)"\)',
                   (ROOT/'kernel/src/core/lock_classes.h').read_text())


def fixture(names):
    target = names.index('cpu-runqueue' if 'cpu-runqueue' in names else 'scheduler')
    def record(prefix, row):
        return prefix+' '+' '.join(f'{k}={v}' for k,v in row.items())
    def outer(sequence, collection, completed):
        result = [record('[LOCK_STAT][SNAPSHOT]', dict(sequence=sequence, epoch='boot', pending=0,
            owned=0, classes=len(names)-1, unit='ns', authority='diagnostic', reset='none',
            timing='disabled', collection=collection))]
        rows = []
        for i, name in enumerate(names[1:], 1):
            active = completed and i == target
            row = dict(id=i, name=name, attempts=0, acquired=0, released=0, contended=0,
                       try_failed=0, pending=0, owned=0, wait_total=0, wait_max=0, hold_max=0,
                       wait_valid=0, wait_invalid=0, wait_unavailable=0,
                       hold_valid=0, hold_invalid=0, hold_unavailable=0,
                       wait_state='unavailable', hold_state='unavailable')
            if active:
                row.update(attempts=3, acquired=3, released=3, contended=1,
                           wait_total=15, wait_max=10, hold_max=20, wait_valid=2,
                           wait_unavailable=1, hold_valid=2, hold_unavailable=1,
                           wait_state='measured', hold_state='measured')
            rows.append(row)
        result += [record('[LOCK_STAT][CLASS]', r) for r in sorted(rows, key=lambda r:(-r['wait_total'],r['id']))]
        return result+['[LOCK_STAT][END] status=PASS snapshot=copy-only comparison=NOT_AUTHORITATIVE']
    lines = [M.MARKER, *outer(1,1,False), *outer(4,3,True),
             '[WINDOW][TIMING] collection=2 source=4 divisor=1 unit=ns validation=continuous']
    for i in range(1,len(names)):
        row = dict(collection=2, id=i, acquired=0, released=0, contended=0,
                   wait_ns=0, wait_peak_ns=0, waits=0, wait_invalid=0, wait_unavailable=0,
                   hold_ns=0, hold_peak_ns=0, holds=0, hold_invalid=0, hold_unavailable=0)
        if i == target:
            row.update(acquired=2,released=2,contended=1,wait_ns=15,wait_peak_ns=10,waits=2,
                       hold_ns=24,hold_peak_ns=20,holds=2)
        lines.append(record('[WINDOW][LOCK]',row))
    lines += ['[WINDOW][BATCH] index=0 slot=0 batches=5', '[WINDOW][BATCH] index=0 slot=1 batches=4']
    return dict(lines=lines, generation=1, source=4, workers=[dict(index=0,batches=9,slots=3)], names=names)


class Tests(unittest.TestCase):
    def test_historical_and_current_classes(self):
        self.assertEqual(len(NAMES),43)
        for size in (39,42,43):
            args=fixture(NAMES[:size])
            result=M.window(**args)
            self.assertEqual(len(result['classes']),size-1)
            self.assertEqual(result['batch_endpoints'],[5,4]+[0]*22)
            positive=[r for r in result['classes'] if r['waits']]
            self.assertEqual(len(positive),1)
            self.assertEqual(positive[0]['name'],'scheduler' if size==39 else 'cpu-runqueue')
            if size==39:
                self.assertEqual(M.isolated_window(**args),result)

    def test_refusals(self):
        original=fixture(NAMES)
        def changed(old,new):
            args=copy.deepcopy(original)
            args['lines']=[line.replace(old,new) for line in args['lines']]
            return args
        variants = {
            'wrong-generation':dict(original,generation=2),
            'wrong-source':dict(original,source=1),
            'missing-batches':dict(original,lines=original['lines'][:-1]),
            'duplicate-batch':dict(original,lines=original['lines']+original['lines'][-1:]),
            'wrong-distribution':changed('slot=1 batches=4','slot=1 batches=5'),
            'wrong-identity':changed('name=cpu-runqueue','name=fixture-first'),
            'missing-snapshot':dict(original,lines=[s for s in original['lines'] if not s.startswith('[LOCK_STAT][SNAPSHOT] sequence=1 ')]),
            'changed-snapshot-sequence':changed('sequence=4 ','sequence=5 '),
            'changed-collection':changed('collection=3','collection=4'),
            'changed-class-sum':changed('wait_total=15','wait_total=14'),
            'unaccounted-hold':changed('hold_unavailable=1','hold_unavailable=2'),
            'hold-total-too-small':changed('hold_ns=24','hold_ns=19'),
            'wrong-sampling':changed('divisor=1','divisor=64'),
            'unknown-window':dict(original,lines=original['lines']+['[WINDOW][UNKNOWN] value=1']),
            'extra-statistics':dict(original,lines=original['lines']+[original['lines'][1]]),
        }
        for label,args in variants.items():
            with self.subTest(label=label),self.assertRaises(ValueError):
                M.window(**args)


if __name__ == '__main__':
    unittest.main()
