"""Independent timestamp checks for the explicitly selected allocator budget."""
from numa_verify import require

PROFILE = 'split-preparation-v1'
PREPARATION_NS = 30_000_000_000
BARRIER_NS = 10_000_000_000
REAP_NS = 30_000_000_000
FIELDS = {'tag', 'seq', 'run', 'schema', 'prepare_begin', 'prepare_end',
          'barrier_begin', 'barriers_end', 'reap_begin', 'reap_end',
          'prepare_limit', 'barrier_limit', 'reap_limit', 'status'}


def validate(rows, n):
    require(len(rows) == n + 6, 'ALLOCATOR_BUDGET_POPULATION')
    budget = rows[-1]
    require(set(budget) == FIELDS and budget['tag'] == '[ALLOCATOR][BUDGET]' and
            budget['schema'] == 1 and budget['seq'] == n + 6 and budget['status'] == 1,
            'ALLOCATOR_BUDGET_SCHEMA')
    require((budget['prepare_limit'], budget['barrier_limit'], budget['reap_limit']) ==
            (PREPARATION_NS, BARRIER_NS, REAP_NS), 'ALLOCATOR_BUDGET_LIMITS')
    begin, end = budget['prepare_begin'], budget['prepare_end']
    require(0 < begin == budget['run'] == rows[0]['run'] <= end <= (1 << 64) - 1 - BARRIER_NS and
            end - begin < PREPARATION_NS and budget['barrier_begin'] == end,
            'ALLOCATOR_PREPARATION_BOUND')
    workers = rows[:n]
    require(all('barrier_ns' in w and w['tag'] == '[ALLOCATOR][WORKER]' and
                end <= w['barrier_ns'] < end + BARRIER_NS for w in workers),
            'ALLOCATOR_BARRIER_BOUND')
    require(budget['barriers_end'] == max(w['barrier_ns'] for w in workers) and
            budget['barriers_end'] <= budget['reap_begin'] <= budget['reap_end'] < (1 << 64) and
            budget['reap_end'] - budget['reap_begin'] < REAP_NS, 'ALLOCATOR_REAP_BOUND')
    return dict(profile=PROFILE, preparation_ns=end - begin,
                barriers_ns=budget['barriers_end'] - end,
                reaping_ns=budget['reap_end'] - budget['reap_begin'])
