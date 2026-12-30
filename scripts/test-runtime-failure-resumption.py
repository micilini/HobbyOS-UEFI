#!/usr/bin/env python3
"""Keep rejected attempts in chronology without promoting unknown failures."""
import copy
import json
from pathlib import Path
import tempfile
from unittest.mock import patch
import memory_evidence as E
import per_cpu_evidence as V
import concurrency_current as C

SOURCES = ('scripts/test-runtime-failure-resumption.py', 'scripts/concurrency_current.py')


def controls(module=C):
    cases = []
    with tempfile.TemporaryDirectory(prefix='failed-attempt-controls-') as text:
        root = Path(text)
        start = root/'0001.json'
        directory = root/'run'
        directory.mkdir()
        E.write(start, dict(path='run', candidate_id='candidate'))
        finish = dict(status='FAIL', reason='host emulator aborted', finished_ns=17)
        finish_path = start.with_suffix('.result.json')
        E.write(finish_path, finish)
        original = finish_path.read_bytes()
        target = root/'replayed-attempts/0001.json'
        callback_calls = []

        def validate(path):
            assert path == directory
            callback_calls.append(path)

        with patch.object(module, 'enabled', return_value=True):
            for publish in (False, True):
                result = module.replay_attempt(root, start, finish, validate, publish=publish)
                assert result == finish and result['status'] == 'FAIL'
                assert not target.exists() and not callback_calls
                assert finish_path.read_bytes() == original
                cases.append('unknown-failure-preserved-' + str(publish).lower())
            passed = dict(finish, status='PASS')
            assert module.replay_attempt(root, start, passed, validate, publish=True) == passed
            cases.append('existing-pass-unchanged')
            target.parent.mkdir()
            E.write(target, dict(status='PASS'))
            try:
                module.replay_attempt(root, start, finish, validate, publish=True)
            except ValueError as error:
                assert str(error) == 'attempt has no diagnosed source-contract correction'
            else:
                raise AssertionError('Unknown failure replay receipt was accepted')
            target.unlink()
            cases.append('unapproved-replay-receipt-rejected')
            diagnosed = dict(finish, reason='TLB source-bound current/historical timing schema')
            finish_path.write_bytes(E.canonical(diagnosed))
            original = finish_path.read_bytes()
            for name, raw in (
                ('guest-failure', dict(status='FAIL', cleanup=True, candidate_id='candidate')),
                ('missing-cleanup', dict(status='COLLECTED', cleanup=False, candidate_id='candidate')),
                ('different-candidate', dict(status='COLLECTED', cleanup=True, candidate_id='other'))):
                (directory/'result.json').write_bytes(E.canonical(raw))
                try:
                    module.replay_attempt(root, start, diagnosed, validate, publish=True)
                except ValueError as error:
                    assert str(error) == 'failed guest/transport cannot be promoted by replay'
                else:
                    raise AssertionError('Rejected producer was promoted: ' + name)
                assert not target.exists() and not callback_calls
                cases.append(name + '-not-promoted')
            (directory/'result.json').write_bytes(E.canonical(dict(status='COLLECTED', cleanup=True, candidate_id='candidate')))
            proof = module.replay_attempt(root, start, diagnosed, validate, publish=True)
            assert proof['status'] == 'PASS' and len(callback_calls) == 1
            assert json.loads(target.read_text())['original_sha256'] == E.sha(finish_path)
            assert finish_path.read_bytes() == original
            cases.append('known-correction-requires-native-callback')
            altered = copy.deepcopy(json.loads(target.read_text()))
            altered['candidate_id'] = 'other'
            target.write_bytes(E.canonical(altered))
            try:
                module.replay_attempt(root, start, diagnosed, validate, publish=True)
            except ValueError as error:
                assert str(error) == 'attempt replay original/raw binding changed'
            else:
                raise AssertionError('Changed historical replay was accepted')
            cases.append('changed-replay-identity-rejected')
    return dict(status='PASS', cases=cases, guest_boots=0,
                scope='Actual resumption function with a controlled native-validation callback; FAIL remains FAIL and resets the existing series streak.')


def run(evidence):
    path = evidence/'runtime-failure-resumption.json'
    if path.exists():
        return verify(evidence)
    attempt = V.module('memory-observation-gate').run(evidence, 'runtime-failure-resumption',
        ['python3', '-B', SOURCES[0]])
    output = json.loads((attempt/'stdout.log').read_text())
    E.write(path, dict(schema=1, status='PASS', proof=output,
        source_sha256={name: E.sha(E.ROOT/name) for name in SOURCES},
        attempt=attempt.relative_to(evidence).as_posix()))
    return verify(evidence)


def verify(evidence):
    row = json.loads((evidence/'runtime-failure-resumption.json').read_text())
    E.require(row['schema'] == 1 and row['status'] == 'PASS' and row['source_sha256'] ==
              {name: E.sha(E.ROOT/name) for name in SOURCES}, 'FAILURE_RESUMPTION_SOURCE')
    path = evidence/row['attempt']
    command = json.loads((path/'command.json').read_text())
    E.require(command['exit_status'] == 0 and command['stdout_sha256'] == E.sha(path/'stdout.log'),
              'FAILURE_RESUMPTION_EXECUTION')
    E.require(row['proof'] == json.loads((path/'stdout.log').read_text()) == controls(),
              'FAILURE_RESUMPTION_CAUSAL_REPLAY')
    return row['proof']


if __name__ == '__main__':
    print(json.dumps(controls(), sort_keys=True))
