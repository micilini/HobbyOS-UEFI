"""Keep a frozen parent plan distinct from its explicit dispatch preparation."""
import memory_evidence as E


def verify(previous, current, field, legacy_commands, validate_preparation):
    """Accept only the already validated preparation prefix, never plan drift."""
    E.require(field in ('local_commands', 'positive_commands'), 'FOCAL_PLAN_COMMAND_FIELD')
    original = {key:value for key,value in previous.items() if key != 'harness_inputs'}
    expected = {key:value for key,value in current.items() if key != 'harness_inputs'}
    if original == expected:
        return
    E.require(field in original and field in expected and
              {key:value for key,value in original.items() if key != field} ==
              {key:value for key,value in expected.items() if key != field},
              'FOCAL_PLAN_NONCOMMAND_DRIFT')
    E.require(original[field] == list(legacy_commands) and
              expected[field] == ['cpulocal migration', *legacy_commands],
              'FOCAL_PLAN_COMMAND_DRIFT')
    preparation = validate_preparation()
    E.require(isinstance(preparation, dict) and
              preparation.get('commands') == expected[field] and
              preparation.get('new_boots') == 6 and
              preparation.get('boots_per_profile') == 3 and
              preparation.get('profiles') == [['kvm', 8], ['tcg', 4]] and
              preparation.get('directory') == 'local-boots-prepared' and
              preparation.get('original_series_credit') == 0,
              'FOCAL_PLAN_PREPARATION_NOT_VALIDATED')
