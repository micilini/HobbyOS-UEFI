"""Queued lock contract rooted in the accepted per-CPU timer tree."""
import os
import memory_evidence as E
import timer_bases_current as TIMERS

NAME = 'queued-spinlock'
BASE = '282b4487c8e9dff793be4c7dcf152211bfe56dc7'
TREE = '71a81840d0a0d7f1dacf2855edc7a389e9869ea2'
BRANCH = TIMERS.BRANCH
FILE = 'scripts/queued-spinlock-contract.json'
WORKLOAD = 'scripts/queued-spinlock-workload-spec.json'
PREDECESSOR = TIMERS.FILE
PLACEMENT = TIMERS.PLACEMENT
LIFETIME = TIMERS.LIFETIME
IDLE = TIMERS.IDLE
CLASSES = TIMERS.CLASSES
REMOTE = TIMERS.REMOTE
COMMANDS = TIMERS.COMMANDS
LOADED_COMMANDS = TIMERS.LOADED_COMMANDS
LOADED_ITERATIONS = TIMERS.LOADED_ITERATIONS
LOADED_WORKERS = TIMERS.LOADED_WORKERS
CLASS_COMMANDS = TIMERS.CLASS_COMMANDS
CLASS_LOADED = TIMERS.CLASS_LOADED
IDLE_COMMANDS = TIMERS.IDLE_COMMANDS


def enabled():
    selected = os.environ.get('QUEUED_SPINLOCK_CONTRACT')
    E.require(selected in (None, NAME), 'QUEUE_UNKNOWN_CONTRACT')
    E.require(not selected or TIMERS.enabled(), 'QUEUE_REQUIRES_TIMERS')
    return selected == NAME
