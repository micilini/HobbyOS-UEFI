#!/usr/bin/env python3
"""Reject incomplete native PT evidence even when the tools exit successfully."""
import json
import intel_pt_preflight as P


def main():
    evlist = ('intel_pt/cyc/u: sample_type: IP|TID|TIME|CPU|IDENTIFIER,\n'
              'dummy:u: sample_type: IP|TID|TIME|CPU|IDENTIFIER,\n')
    decoded = (' trace_loop+0x33 (/fixture/host-trace-probe)\n' * 3 +
               ' trace_loop+0x35 (/fixture/host-trace-probe)\n')
    packets = ' CYC 2\n TSC 3\n MTC 4\nPERF_RECORD_AUX offset: 0 size: 20 flags: 0 []\n'
    def run(e=evlist, d=decoded, p=packets, capture_status=0, decoder_status=0, **kwargs):
        return P.inspect(e, d, p, capture_status=capture_status, decoder_status=decoder_status,
                         expected_branches=3, **kwargs)
    positive = run()
    assert positive['status'] == 'PASS_HOST_PT_PREFLIGHT'
    assert not positive['timing_acceptance'] and not positive['guest_causality']
    assert run(d=decoded+' trace_loop+0x0 (/fixture/host-trace-probe)\n')['status'] == 'PASS_HOST_PT_PREFLIGHT'
    assert run(d=decoded+' trace_loop+0x21 (/fixture/host-trace-probe)\n')['status'] == 'PASS_HOST_PT_PREFLIGHT'
    cases = [
        ('missing-time', run(e=evlist.replace('|TIME', '')), 'MISSING_TIME_CPU_SIDEBAND'),
        ('missing-cpu', run(e=evlist.replace('|CPU', '')), 'MISSING_TIME_CPU_SIDEBAND'),
        ('missing-dummy', run(e=evlist.splitlines()[0]), 'MISSING_TIME_CPU_SIDEBAND'),
        ('decoder-error-with-zero-exit', run(d=decoded+'instruction trace error code 6\n'), 'INSTRUCTION_DECODE_ERRORS'),
        ('missing-cycles', run(p=packets.replace(' CYC 2\n', '')), 'MISSING_TIMING_PACKETS'),
        ('missing-tsc', run(p=packets.replace(' TSC 3\n', '')), 'MISSING_TIMING_PACKETS'),
        ('missing-mtc', run(p=packets.replace(' MTC 4\n', '')), 'MISSING_TIMING_PACKETS'),
        ('capture-failure', run(capture_status=1), 'NATIVE_TOOL_FAILURE'),
        ('decoder-failure', run(decoder_status=1), 'NATIVE_TOOL_FAILURE'),
        ('truncated-aux', run(p=packets.replace('flags: 0 []', 'flags: 1 [TRUNCATED]')), 'AUX_COVERAGE_FLAGS'),
        ('missing-aux', run(p=packets.split('PERF_RECORD_AUX')[0]), 'AUX_COVERAGE_FLAGS'),
        ('lost-record', run(p=packets+'PERF_RECORD_LOST\n'), 'TRACE_LOSS'),
        ('overflow-packet', run(p=packets+' OVF 0\n'), 'TRACE_LOSS'),
        ('missing-branch', run(d=decoded.splitlines()[0]+'\n'), 'HELPER_CONTROL_FLOW'),
        ('duplicate-branch', run(d=decoded+decoded), 'HELPER_CONTROL_FLOW'),
        ('wrong-image', run(d=decoded.replace('host-trace-probe', 'another-image')), 'HELPER_CONTROL_FLOW'),
        ('wrong-instruction', run(d=decoded.replace('+0x33', '+0x32')), 'HELPER_CONTROL_FLOW'),
        ('missing-return', run(d=decoded.replace(' trace_loop+0x35 (/fixture/host-trace-probe)\n', '')), 'HELPER_CONTROL_FLOW'),
        ('timing-promotion', run(timing_acceptance=True), 'DIAGNOSTIC_PROMOTION'),
    ]
    negatives = []
    for name, result, reason in cases:
        assert result['status'] == 'BLOCKED_HOST_PT_PREFLIGHT' and reason in result['reasons'], name
        assert not result['timing_acceptance'] and not result['guest_causality'], name
        negatives.append(dict(name=name, reason=reason))
    print(json.dumps(dict(status='PASS_SYNTHETIC_PT_PREFLIGHT_CONTROLS', positives=3,
                          negatives=negatives, timing_acceptance=False, new_guest_boots=0)))


if __name__ == '__main__':
    main()
