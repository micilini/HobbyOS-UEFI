"""Wait for complete production CPU output, not just its leading summary."""
import time
import cpu_topology_evidence as topology
from serial_workload_control import require


def cpu_query_complete(data, offset, cpus=24):
    require(type(offset) is int and 0 <= offset <= len(data) and cpus == 24,
            'PRODUCTION_CPU_INPUT_BOUNDARY')
    suffix = data[offset:]
    if not suffix.endswith(b'\n') or b'[CPU_TOPOLOGY][SUMMARY]' not in suffix:
        return False
    records = topology.records(suffix.decode('ascii'))
    require(set(records) <= {'SUMMARY', 'CPU'}, 'PRODUCTION_CPU_RECORD_KIND')
    summary, = records['SUMMARY']
    rows = records.get('CPU', [])
    require(summary['cpus'] == cpus and len(rows) <= cpus, 'PRODUCTION_CPU_POPULATION')
    slots = [r['slot'] for r in rows]
    require(len(set(slots)) == len(slots) and all(0 <= s < cpus for s in slots) and
            len({r['apic'] for r in rows}) == len(rows) and
            all(r['generation'] == summary['generation'] for r in rows),
            'PRODUCTION_CPU_IDENTITIES')
    return sorted(slots) == list(range(cpus))


def wait_cpu_query(read_bytes, alive, offset, timeout=15):
    """The finite export budget starts after the summary has been observed.

    The caller waits for human input separately. Full production semantics
    still belong to the unchanged source-bound verifier after capture closes.
    """
    deadline = time.monotonic()+timeout
    while True:
        data = read_bytes()
        if cpu_query_complete(data, offset):
            return data
        require(alive(), 'PRODUCTION_CPU_CAPTURE_STOPPED')
        require(time.monotonic() < deadline, 'PRODUCTION_CPU_EXPORT_DEADLINE')
        time.sleep(.05)
