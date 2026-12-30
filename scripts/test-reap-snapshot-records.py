#!/usr/bin/env python3
"""Closed record grammar and conservation controls; no guest or C credit."""
import json
import memory_evidence as E
import reap_snapshot_evidence as R


def controls():
    command = 'reaptest concurrent-churn 1000 1000 1000'
    clean = (R.MARKER+' schema=1 refused=0 limit=5000 retries=0 exhausted=0 '
        'first=0 cause=0 stage=0 id=0 lifecycle=0 attempts=0 '
        'last=0 last_cause=0 last_stage=0 last_attempts=0 completed=1000')
    transient = (R.MARKER+' schema=1 refused=3 limit=5000 retries=3 exhausted=0 '
        'first=5 cause=3 stage=4 id=0 lifecycle=0 attempts=4 '
        'last=5 last_cause=4 last_stage=0 last_attempts=4 completed=1000')
    for line in (clean, transient, '[REAPER] FREE id=42'+transient,
                 transient.replace('id=0 lifecycle=0', 'id=17 lifecycle=31')):
        E.require(R.observation([line], command)['status'] == 'PASS', 'REAP_RECORD_POSITIVE')
    mutations = (
        ('schema', 'schema=1', 'schema=2', 'CONSERVATION'),
        ('raised-budget', 'limit=5000', 'limit=5001', 'CONSERVATION'),
        ('budget-exhausted', 'exhausted=0', 'exhausted=1', 'CONSERVATION'),
        ('unbalanced-retry', 'retries=3', 'retries=2', 'CONSERVATION'),
        ('partial-population', 'completed=1000', 'completed=999', 'CONSERVATION'),
        ('stable-first-error', 'cause=3', 'cause=7', 'TRANSIENT'),
        ('stable-last-error', 'last_cause=4', 'last_cause=7', 'TRANSIENT'),
        ('lost-first-cause', 'first=5', 'first=0', 'TRANSIENT'),
        ('internal-budget', ' attempts=4', ' attempts=5', 'TRANSIENT'),
        ('invalid-stage', 'stage=4', 'stage=7', 'TRANSIENT'),
        ('invalid-handle', 'id=0 lifecycle=0', 'id=17 lifecycle=0', 'TRANSIENT'),
        ('extra-field', 'schema=1', 'schema=1 extra=1', 'FIELDS'),
        ('suffix', 'completed=1000', 'completed=1000 suffix=1', 'FIELDS'),
        ('overflow', 'id=0 lifecycle=0', 'id=18446744073709551616 lifecycle=1', 'FIELDS'),
        ('signed-value', 'refused=3', 'refused=-3', 'FIELDS'),
    )
    negative = []
    for name, before, after, reason in mutations:
        E.require(transient.count(before) == 1, 'REAP_RECORD_MUTATION_ANCHOR')
        try:
            R.observation([transient.replace(before, after)], command)
        except ValueError as error:
            E.require(str(error) == 'REAP_OBSERVATION_'+reason, 'REAP_RECORD_NEGATIVE_REASON')
        else:
            raise ValueError('REAP_RECORD_FALSE_ACCEPTANCE: '+name)
        negative.append(name)
    for name, lines, reason in (
            ('missing', [], 'REAP_OBSERVATION_RECORD_COUNT'),
            ('duplicate', [clean, clean], 'REAP_OBSERVATION_RECORD_COUNT'),
            ('foreign-prefix', ['foreign'+clean], 'LOCK_ATOMIC_PREFIX'),
            ('unearned-cause', [clean.replace('first=0', 'first=5')], 'REAP_OBSERVATION_EMPTY_CAUSE'),
            ('partial-line', [clean.split(' limit=',1)[0], 'limit='+clean.split(' limit=',1)[1]],
             'REAP_OBSERVATION_FIELDS')):
        try:
            R.observation(lines, command)
        except ValueError as error:
            E.require(str(error) == reason, 'REAP_RECORD_NEGATIVE_REASON: '+name+': '+str(error))
        else:
            raise ValueError('REAP_RECORD_FALSE_ACCEPTANCE: '+name)
        negative.append(name)
    return dict(schema=1, status='PASS', synthetic_positives=4, negative_controls=negative,
                guest_boots=0, c_executions=0,
                verifier_sha256=E.sha(E.ROOT/'scripts/reap_snapshot_evidence.py'),
                controls_sha256=E.sha(E.ROOT/'scripts/test-reap-snapshot-records.py'))


if __name__ == '__main__':
    print(json.dumps(controls(), sort_keys=True))
