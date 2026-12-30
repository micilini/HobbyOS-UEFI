#!/usr/bin/env python3
"""Explicit source-qualified window adapter around the unchanged W1 readers."""
import argparse
from functools import partial
import importlib.util
import json
from pathlib import Path
from unittest.mock import patch

import workload_measurement as M
from workload_pending_policy import PROFILE, qualify
from serial_workload_control import require


def replay(args):
    require(args.pending_wait_policy == PROFILE and args.measurement_profile == M.PROFILE and
            args.cpus == 24 and args.event_capacity == 65536, 'PENDING_READER_PROFILE')
    qualification = qualify(args.source, args.source_id, args.cpus)
    current = args.source_id == '2f8250f144642c1a'
    require(current == (args.reader == 'current'), 'PENDING_READER_SOURCE_ROLE')
    require(current or (args.reference and args.reference_source), 'PENDING_REFERENCE_ARGUMENTS')
    path = Path(__file__).with_name('verify-serial-workloads.py' if current else 'verify-serial-workload-reference.py')
    spec = importlib.util.spec_from_file_location('pending_window_base_reader', path)
    reader = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(reader)
    options = dict(pending_source=args.source, pending_source_id=args.source_id)
    # Only the explicitly selected window entry points receive the qualified
    # inventory. The source-specific workload, clock and transport readers stay
    # unchanged; the historical process still uses its isolated window helper.
    with patch.object(M, 'window', partial(M.window, **options)), \
         patch.object(M, 'isolated_window', partial(M.isolated_window, **options)):
        if current:
            result = reader.replay(args.serial.read_bytes(), json.loads(args.control_receipt.read_text()),
                                   args.source_id, args.cpus, args.physical,
                                   args.event_capacity, args.measurement_profile)
        else:
            result = reader.replay(args)
    require(qualify(args.source, args.source_id, args.cpus) == qualification,
            'PENDING_SOURCE_CHANGED_DURING_REPLAY')
    result['pending_wait_policy'] = qualification
    return result


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('serial', type=Path)
    parser.add_argument('--control-receipt', required=True, type=Path)
    parser.add_argument('--source-id', required=True)
    parser.add_argument('--source', required=True, type=Path)
    parser.add_argument('--reader', required=True, choices=('current', 'reference'))
    parser.add_argument('--pending-wait-policy', required=True, choices=(PROFILE,))
    parser.add_argument('--measurement-profile', required=True, choices=(M.PROFILE,))
    parser.add_argument('--reference')
    parser.add_argument('--reference-source', type=Path)
    parser.add_argument('--event-capacity', type=int, choices=(65536,), default=65536)
    parser.add_argument('--cpus', type=int, default=24)
    parser.add_argument('--physical', action='store_true')
    print(json.dumps(replay(parser.parse_args()), indent=2))
