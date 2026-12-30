"""Reconcile the bounded churn consumer inside its checked command envelope."""
import re
import memory_evidence as E
import lock_validator_evidence as L

MARKER = '[REAPTEST][SNAPSHOT_OBSERVATION]'
FIELDS = set('schema refused limit retries exhausted first cause stage id lifecycle attempts '
             'last last_cause last_stage last_attempts completed'.split())


def observation(lines, command):
    match = re.fullmatch(r'reaptest (?:concurrent-churn|churn|churn-concurrent) '
                         r'([1-9][0-9]*) ([1-9][0-9]*) ([1-9][0-9]*)', command)
    E.require(match is not None, 'REAP_OBSERVATION_COMMAND')
    normal, killed, snapshots = map(int, match.groups())
    E.require(all(1 <= n <= 1000 for n in (normal, killed, snapshots)), 'REAP_OBSERVATION_POPULATION')
    selected = [line for line in lines if MARKER in line]
    E.require(len(selected) == 1, 'REAP_OBSERVATION_RECORD_COUNT')
    selected = L.atomic_lines(selected, '[REAPTEST]', ('[SNAPSHOT_OBSERVATION]',))
    rows = L.records(selected, MARKER)
    E.require(len(rows) == 1 and set(rows[0]) == FIELDS and
              all(type(value) is int and 0 <= value < 2**64 for value in rows[0].values()),
              'REAP_OBSERVATION_FIELDS')
    row = rows[0]
    E.require(row['schema'] == 1 and row['limit'] == 2*(normal+killed)+snapshots and
              row['refused'] == row['retries'] < row['limit'] and not row['exhausted'] and
              row['completed'] == snapshots, 'REAP_OBSERVATION_CONSERVATION')
    if row['refused']:
        E.require(row['first'] == row['last'] == 5 and
                  row['cause'] in (3, 4) and row['last_cause'] in (3, 4) and
                  row['stage'] <= 6 and row['last_stage'] <= 6 and
                  row['attempts'] == row['last_attempts'] == 4 and
                  bool(row['id']) == bool(row['lifecycle']), 'REAP_OBSERVATION_TRANSIENT')
    else:
        E.require(all(row[key] == 0 for key in FIELDS -
                      {'schema', 'limit', 'completed'}), 'REAP_OBSERVATION_EMPTY_CAUSE')
    return dict(status='PASS', observation=row,
                authority='One complete typed consumer receipt in the current VM/command envelope; '
                          'refusals do not count as snapshots or generation restarts.')
