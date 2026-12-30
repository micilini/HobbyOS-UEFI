"""Authenticate the global scheduler class extension against the accepted remote delivery."""
import os

import memory_evidence as E
import remote_wake_current as REMOTE

NAME = 'scheduler-global-class'
BASE = 'aaa7e889f29e303a47d8c98695937f982611c276'
TREE = '1ccb25ccffcee3b859915c730cb34868d3b36c8f'
BRANCH = REMOTE.BRANCH
FILE = 'scripts/global-class-contract.json'
WORKLOAD = 'scripts/global-class-workload-spec.json'
PREDECESSOR = REMOTE.FILE
COMMANDS = REMOTE.COMMANDS
LOADED_COMMANDS = REMOTE.LOADED_COMMANDS
LOADED_ITERATIONS = REMOTE.LOADED_ITERATIONS
LOADED_WORKERS = REMOTE.LOADED_WORKERS
CLASS_COMMANDS = ('taskdiag class-rule',)
CLASS_LOADED = LOADED_COMMANDS[:2] + CLASS_COMMANDS + LOADED_COMMANDS[3:]


def enabled():
    selected = os.environ.get('GLOBAL_CLASS_CONTRACT')
    E.require(selected in (None, NAME), 'GLOBAL_CLASS_UNKNOWN_CONTRACT')
    E.require(not selected or REMOTE.enabled(), 'GLOBAL_CLASS_REQUIRES_REMOTE_WAKE')
    return selected == NAME
