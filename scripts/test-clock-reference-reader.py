#!/usr/bin/env python3
"""Exercise the KVM reference reader independently of the controller and guest."""
import argparse
import importlib.util
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import memory_evidence as E


def load(name):
    spec = importlib.util.spec_from_file_location(name, HERE / (name + '.py'))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


V = load('verify-concurrency-baseline')


def point(center, width=200, resumed=False):
    # The endpoints straddle an independent 10 ns HPET tick. One tick of
    # this synthetic TSC converts to exactly 1 ns using the recorded scale.
    fields = {}
    start = center - width // 2
    for side, ns in enumerate((start, start + width)):
        for key, value in dict(tsc=ns, ns=ns, ver=2, mul=1 << 31, shift=1,
                               flags=1, retry=0, stopped=int(resumed and not side)).items():
            fields[key + str(side)] = value
    return dict(fields, ticks=center // 10, ns=center, period=10_000_000, mode=1, retries=0, valid=1)


def attempts(decisions, cpu=0, previous=None, width=8_000_000):
    previous = previous or point(1_000_000_000)
    for attempt, outcome in enumerate(map(int, decisions), 1):
        center = previous['ns'] + 1_000_000_000 + (attempt - 1) * 50_000_000
        span = {2: 30_000_000, 6: width}.get(outcome, 200)
        yield cpu, attempt, outcome, previous, point(center, span, outcome == 5)


def stream(*groups):
    def line(kind, **fields):
        return f'[CONCURRENCY][{kind}] ' + ' '.join(f'{k}={v}' for k, v in fields.items())
    raw = []
    for seq, (cpu, attempt, outcome, previous, current) in enumerate(groups):
        raw.append(line('REFERENCE', sequence=seq, cpu=cpu, attempt=attempt, outcome=outcome))
        for side, sample in enumerate((previous, current)):
            raw.append(line('REFERENCEPOINT', sequence=seq, side=side, **sample))
    return V.records(raw)


def check(rows, policy='refine'):
    session = dict(source=2, schema=5, references=len(rows['REFERENCE']), reference_capacity=512,
                   hpet_period_fs=10_000_000, begin_ns=1, end_ns=1_900_000_001)
    return V.reference_observations(rows, session, 2, kvm_reference_policy=policy)


def test():
    passed, refused = {}, {}

    def reject(name, rows, policy='refine'):
        try:
            check(rows, policy)
        except ValueError as error:
            refused[name] = str(error)
        else:
            raise AssertionError('Unexpected acceptance: ' + name)

    def accepted(name, rows, counts, policy='refine'):
        proof = check(rows, policy)
        actual = (proof['completed_groups'], proof['uncertain_rejected_acquisitions'],
                  proof['resumed_groups'], proof.get('refined_acquisitions', 0))
        E.require(actual == counts, 'reference population ' + name)
        groups, uncertain, resumed, refined = actual
        E.require(proof['samples'] == groups + uncertain + refined and
                  proof['accepted_brackets']['samples'] == groups - resumed and
                  proof['uncertain_brackets']['samples'] == uncertain and
                  sum(row.get('refined', 0) for row in proof['per_cpu']) == refined,
                  'bracket accounting ' + name)
        if refined:
            E.require(proof['endpoint_budget_ns'] == 5_000_000 and
                      proof['refined_brackets']['samples'] == refined and
                      proof['refined_brackets']['minimum'] > 5_000_000 and
                      all(row['interval']['classification'] == 1
                          for row in proof['rows'] if row['outcome'] == 6), 'refinement accounting')
        passed[name] = E.identity(proof)

    for decisions, counts in [('1', (1, 0, 0, 0)), ('21', (1, 1, 0, 0)), ('5', (1, 0, 1, 0)),
                              ('61', (1, 0, 0, 1)), ('661', (1, 0, 0, 2)), ('65', (1, 0, 1, 1)),
                              ('261', (1, 1, 0, 1)), ('621', (1, 1, 0, 1))]:
        rows = stream(*attempts(decisions))
        accepted(decisions, rows, counts)
        if '6' not in decisions:
            E.require(check(rows) == check(rows, 'legacy'), 'historical receipt changed')
    wide = list(attempts('61'))
    narrow = next(attempts('1'))
    exact = (*narrow[:-1], point(2_000_000_000, 5_000_000))
    accepted('exact', stream(exact), (1, 0, 0, 0))
    accepted('one-above', stream(*attempts('61', width=5_000_001)), (1, 0, 0, 1))
    resumed = (0, 1, 5, narrow[3], point(2_000_000_000, 8_000_000, resumed=True))
    accepted('wide-resume', stream(resumed), (1, 0, 1, 0))
    fourth = list(attempts('6666'))
    fourth[-1] = (0, 4, 1, *fourth[-1][3:])
    accepted('fourth-wide', stream(*fourth), (1, 0, 0, 3))
    historical = (0, 1, 1, *wide[0][3:])
    accepted('archive-wide', stream(historical), (1, 0, 0, 0), 'legacy')
    other = list(attempts('21', cpu=1))
    accepted('interleaved', stream(wide[0], other[0], wide[1], other[1]), (2, 1, 0, 1))
    next_group = next(attempts('1', previous=wide[1][-1]))
    accepted('committed-predecessor', stream(*wide, next_group), (2, 0, 0, 1))

    reject('wide-accepted-early', stream(historical))
    reject('legacy-refine', stream(*wide), 'legacy')
    reject('auto-policy', stream(*wide), 'auto')
    reject('old-and-new', stream((1, *historical[1:]), *wide))
    reject('new-and-old', stream(*wide, (1, *historical[1:])))
    reject('at-threshold', stream(*attempts('61', width=5_000_000)))
    reject('below-threshold', stream(*attempts('61', width=4_999_999)))
    for position in (2, 3):
        group = list(attempts('6' * position))
        group[-1] = (0, position, 1, *group[-1][3:])
        reject(f'wide-accepted-at-{position}', stream(*group))
    reject('uncommitted-predecessor', stream(*wide, *attempts('1', previous=wide[0][-1])))
    reject('wrong-CPU', stream(wide[0], (1, *wide[1][1:])))
    reject('dangling-CPU', stream(wide[0], *other))
    reject('reused-endpoint', stream(wide[0], (0, 2, 6, *wide[0][3:]), (0, 3, 1, *wide[1][3:])))
    for sequence in ('6', '66', '666', '6666', '6222', '2222', '63', '64', '67'):
        reject(sequence, stream(*attempts(sequence)))
    for name, kind, index, key, value in [
        ('restart', 'REFERENCE', 1, 'attempt', 1), ('gap', 'REFERENCE', 1, 'attempt', 3),
        ('wrong-predecessor', 'REFERENCEPOINT', 2, 'ver0', 4),
        ('wrong-period', 'REFERENCEPOINT', 1, 'period', 1),
        ('uncertain-as-refine', 'REFERENCEPOINT', 1, 'ns1', 2_030_000_000),
        ('mismatch-as-refine', 'REFERENCEPOINT', 1, 'ns0', 2_040_000_000),
        ('resume-as-refine', 'REFERENCEPOINT', 1, 'stopped0', 1),
        ('refine-as-resume', 'REFERENCE', 0, 'outcome', 5),
        ('refine-as-uncertain', 'REFERENCE', 0, 'outcome', 2),
        ('wrong-side', 'REFERENCEPOINT', 3, 'side', 0),
    ]:
        rows = stream(*wide)
        if name == 'mismatch-as-refine':
            rows['REFERENCEPOINT'][1]['ns1'] = 2_048_000_000
        rows[kind][index][key] = value
        reject(name, rows)
    rows = stream(*wide)
    rows['REFERENCEPOINT'].pop()
    reject('partial-point', rows)
    return dict(passed=passed, refused=refused)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    result = test()
    inputs = {name: E.sha(HERE / name) for name in
              (Path(__file__).name, 'verify-concurrency-baseline.py', 'memory_evidence.py',
               'clocksource_evidence.py', 'irq_latency_evidence.py')}
    E.write(args.output / 'receipt.json', dict(result, inputs=inputs, status='PASS'))
    print('PASS KVM reference reader', len(result['passed']), 'accepted,', len(result['refused']), 'refused')
