"""C11 task registry contract, preserving the accepted allocator campaigns."""
import os
import memory_evidence as E
import per_cpu_allocator_current as ALLOCATOR
from per_cpu_allocator_current import (BRANCH, QUEUE, TIMERS, PLACEMENT, LIFETIME,
    IDLE, CLASSES, REMOTE, COMMANDS, LOADED_COMMANDS, LOADED_ITERATIONS,
    LOADED_WORKERS, CLASS_COMMANDS, CLASS_LOADED, IDLE_COMMANDS)

NAME = 'rcu-task-registry'
BASE = '252fdd39bbf3b4e63c2c9d6fb57ce04fe33405fe'
TREE = '7d08d8ade98194dce072f73a1553f22f02b7ea7d'
FILE = 'scripts/rcu-contract.json'
WORKLOAD = 'scripts/rcu-workload-spec.json'
PREDECESSOR = ALLOCATOR.FILE


def enabled():
    selected = os.environ.get('RCU_CONTRACT')
    E.require(selected in (None, NAME), 'RCU_UNKNOWN_CONTRACT')
    E.require(not selected or ALLOCATOR.enabled(), 'RCU_REQUIRES_ALLOCATOR')
    return selected == NAME


# The accepted units correction has its own commit after the allocator
# contract. It changed three existing paths and added two integrated tests.
UNITS = {
    'docs/concurrency/per-cpu-allocators.md': ('f03487646329f799d3c64973fe7d0a9aa4a745b8b7e24983991d8594e4d12424',
        'bff31a7530008737fac9cbf2ce963b8cfeeb039b9f6cd8b40c6db54749174a45'),
    'kernel/src/shell/commands/cmd_mem.c': ('a9eda30a37023bbf1fbda25743c9d5275de5372f504ee62d0d883efe295a6c81',
        'a328372be19b2adb5245d27696ae56012937b092258a2155547b8f3919a47fea'),
    'scripts/memory-page-counts-host.c': (None,
        '93773441594ae90aa72481a3b2b3e537ef9b2e3beedb8767c440cfc594d02061'),
    'scripts/test-memory-page-counts.py': (None,
        '639fc4e08a2c94588d731e1478700def1f751366f3ac7c7541eb853d849f9f75'),
    'scripts/test-per-cpu-allocator.sh': ('641e7700c0479a8c8604fbf0033ead0a82f42818550fdb0447401f3ac6ed40e7',
        'a624ff393ad4873ebb974c947cae80ff397fb22b546a0c30223bcaf054ff6529'),
}
