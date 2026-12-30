"""Select complete calibration maxima without changing native qualification."""
from irq_host_trace_events import require


def key(probe):
    return probe['role'], probe['index'], probe['probe']


def select(guest):
    probes = guest['probes']
    require(len({key(p) for p in probes}) == len(probes), 'DUPLICATE_PROBE_ID')
    rows = {(r['role'], r['cpu']): r for r in guest['cpu_roles']}
    require(len(rows) == len(guest['cpu_roles']) and
            set(rows) == {(r, c) for r in (0, 1) for c in range(guest['cpus'])},
            'MAXIMA_CPU_ROLE_COVERAGE')
    selected = {}
    for (role, cpu), row in sorted(rows.items()):
        eligible = [p for p in probes if p['valid'] and p['role'] == role and p['cpu'] == cpu]
        require(eligible, 'MISSING_ELIGIBLE_MAXIMUM')
        maximum = max(p['segments_cycles']['envelope'] for p in eligible)
        require(maximum == row['native']['overhead_max'], 'MAXIMUM_NATIVE_BINDING')
        allowance = 2 * rows[0, cpu]['native']['overhead_max']
        require(allowance == row['unchanged_allowance_cycles'], 'MAXIMUM_ALLOWANCE_BINDING')
        witnesses = [p for p in eligible if p['segments_cycles']['envelope'] == maximum]
        require(sorted(witnesses, key=key) == sorted(row['maximum_witnesses'], key=key),
                'MAXIMUM_WITNESS_CLOSURE')
        for p in eligible:
            reasons = []
            if p in witnesses:
                reasons.append('CPU_ROLE_MAXIMUM')
            if role == 1 and p['segments_cycles']['envelope'] > allowance:
                reasons.append('ORIGINAL_POST_EXCEEDANCE')
            if reasons:
                selected[key(p)] = {'probe': p, 'selection': reasons,
                                    'allowance_guest_cycles': allowance}
    return [selected[k] for k in sorted(selected)]
