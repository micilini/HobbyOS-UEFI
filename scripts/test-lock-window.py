#!/usr/bin/env python3
"""Unit controls for the two inner and two outer lock statistics snapshots."""
import unittest
import bare_metal_v2 as reader


def sample(scheduler=0, queues=0, *, name='scheduler', sequence=4, inner=None, outer=None):
    first = dict(snapshot=dict(sequence=1, collection=1, timing='disabled'), classes=[])
    last = dict(snapshot=dict(sequence=sequence, collection=3, timing='disabled'), classes=[])
    lines = ['[WINDOW][TIMING] collection=2 source=4 divisor=1 unit=ns validation=continuous']
    for index, cls, extra in [(1, name, scheduler), (41, 'cpu-runqueue', queues)]:
        # Two measured acquisitions plus one untimed pair outside the window.
        row = dict(collection=2, id=index, acquired=2, released=2, contended=1,
                   waits=2, wait_ns=15, wait_peak_ns=10, wait_unavailable=0, wait_invalid=0,
                   holds=2, hold_ns=24, hold_peak_ns=20, hold_unavailable=0, hold_invalid=0)
        end = dict(id=index, name=cls, acquired=3+extra, released=3+extra, contended=1,
                   wait_valid=2+extra, wait_total=15+extra*5, wait_max=10,
                   wait_unavailable=1, wait_invalid=0, hold_valid=2, hold_max=20,
                   hold_unavailable=1+extra, hold_invalid=0)
        if index == 1:
            row.update(inner or {})
            end.update(outer or {})
        start = {k: 0 for k in end}
        start.update(id=index, name=cls)
        first['classes'].append(start)
        last['classes'].append(end)
        lines.append('[WINDOW][LOCK] ' + ' '.join(f'{k}={v}' for k,v in row.items()))
    return reader.window(lines, 1, 4, first, last, [])


class LockWindowTests(unittest.TestCase):
    def test_preserve_inner_results(self):
        exact = sample()
        self.assertNotIn('outside_waits', exact)
        pending = sample(1, 3)
        self.assertEqual(pending.pop('outside_waits'), [
            dict(id=1, name='scheduler', samples=1, wait_ns=5),
            dict(id=41, name='cpu-runqueue', samples=3, wait_ns=15)])
        self.assertEqual(exact, pending)
        self.assertEqual(sample(1, outer=dict(wait_total=28, wait_max=13))
                         ['outside_waits'][0]['wait_ns'], 13)
        self.assertEqual(sample(1, outer=dict(wait_total=15))
                         ['outside_waits'][0]['wait_ns'], 0)

    def test_refuse_inconsistent_windows(self):
        for label, args, reason in [
            ('missing cut', dict(sequence=3), 'timing window boundaries'),
            ('extra cut', dict(sequence=5), 'timing window boundaries'),
            ('lost wait', dict(outer=dict(wait_valid=1, wait_unavailable=2)),
             'outside window population'),
            ('lost nanoseconds', dict(outer=dict(wait_total=14)), 'wait sum or maximum'),
            ('no extra sample', dict(outer=dict(wait_total=16)), 'wait sum or maximum'),
            ('above peak', dict(scheduler=1, outer=dict(wait_total=26)), 'wait sum or maximum'),
            ('unexplained peak', dict(scheduler=1, outer=dict(wait_max=11)), 'wait sum or maximum'),
            ('unaccounted release', dict(outer=dict(hold_unavailable=2)), 'outside window population'),
            ('late hold', dict(outer=dict(hold_valid=3, hold_unavailable=0)), 'outside window population'),
            ('changed hold peak', dict(outer=dict(hold_max=21)), 'hold peak vs lifetime'),
            ('invalid wait', dict(outer=dict(wait_invalid=1)), 'duration count vs lifetime'),
            ('invalid hold', dict(outer=dict(hold_invalid=1)), 'duration count vs lifetime'),
            ('contention', dict(outer=dict(contended=3)), 'outside window population'),
            ('unavailable', dict(outer=dict(wait_unavailable=2)), 'outside window population'),
            ('unbounded class', dict(scheduler=1, name='task-state'), 'exceed available instances'),
            ('same instance', dict(scheduler=2), 'exceed available instances'),
            ('still held', dict(scheduler=1, inner=dict(released=1, holds=1, hold_ns=20),
                                outer=dict(hold_valid=1, hold_unavailable=3)), 'exceed available instances'),
            ('publisher CPU', dict(scheduler=1, queues=reader.N-1), 'pending acquisition CPU count'),
            ('queues', dict(queues=reader.N+1), 'exceed available instances'),
        ]:
            with self.subTest(label=label), self.assertRaisesRegex(ValueError, reason):
                sample(**args)


if __name__ == '__main__':
    unittest.main()
