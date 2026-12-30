"""Qualify an owned host PT smoke, never a guest timing observation."""
import re


def inspect(evlist, decoded, packets, *, capture_status, decoder_status,
            expected_branches=19999, loop_symbol='trace_loop+0x33', timing_acceptance=False):
    reasons = []
    if timing_acceptance:
        reasons.append('DIAGNOSTIC_PROMOTION')
    if capture_status != 0 or decoder_status != 0:
        reasons.append('NATIVE_TOOL_FAILURE')
    attributes = re.findall(r'sample_type: ([^,\n]+)', evlist)
    if len(attributes) != 2 or any(not {'TID', 'TIME', 'CPU', 'IDENTIFIER'} <= set(a.split('|'))
                                  for a in attributes):
        reasons.append('MISSING_TIME_CPU_SIDEBAND')
    if 'intel_pt/' not in evlist or 'dummy:u:' not in evlist:
        reasons.append('WRONG_EVENT_POPULATION')
    errors = decoded.count('instruction trace error')
    if errors:
        reasons.append('INSTRUCTION_DECODE_ERRORS')
    counts = {name: len(re.findall(r'\s' + name + r'(?:\s|$)', packets))
              for name in ('CYC', 'TSC', 'MTC', 'OVF')}
    if not all(counts[k] for k in ('CYC', 'TSC', 'MTC')):
        reasons.append('MISSING_TIMING_PACKETS')
    aux = re.findall(r'PERF_RECORD_AUX offset: \S+ size: \S+ flags: (\S+) \[([^\]]*)\]', packets)
    if not aux or any(int(flags, 0) or text.strip() for flags, text in aux):
        reasons.append('AUX_COVERAGE_FLAGS')
    if 'PERF_RECORD_LOST' in packets or counts['OVF']:
        reasons.append('TRACE_LOSS')
    # The frozen helper's loop-back branch is distinct from its call/return.
    # The consumer must bind this symbol/offset to the supplied ELF bytes.
    branches = sum((' ' + loop_symbol + ' ') in line and '/host-trace-probe)' in line
                   for line in decoded.splitlines())
    returns = sum(' trace_loop+0x35 ' in line and '/host-trace-probe)' in line
                  for line in decoded.splitlines())
    if branches != expected_branches or returns != 1:
        reasons.append('HELPER_CONTROL_FLOW')
    return dict(status='PASS_HOST_PT_PREFLIGHT' if not reasons else 'BLOCKED_HOST_PT_PREFLIGHT',
                reasons=reasons, native_instruction_errors=errors,
                helper_taken_loop_branches=branches, helper_returns=returns,
                helper_iterations=branches + 1 if returns == 1 else None,
                packet_counts=counts, aux_records=len(aux),
                authority='OWNED_HOST_USERSPACE_ONLY', timing_acceptance=False,
                guest_causality=False, new_guest_boots=0,
                limits=['Native instruction replay and dependency closure only.',
                        'No proved CPU residency, VM clock bridge or guest cause.',
                        'Cycle packets do not timestamp every instruction.',
                        'No HobbyOS observer or timing criterion is changed.'])
