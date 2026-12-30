#!/usr/bin/env python3
"""Original production bytes at a bounded UART rate, plus partial refusals."""
import argparse
import hashlib
import json
from pathlib import Path
import tempfile
import threading
import time
from physical_production_input import cpu_query_complete, wait_cpu_query


def run(raw_path, output):
    output.mkdir(parents=True, exist_ok=False)
    raw = raw_path.read_bytes()
    offset = raw.index(b'[CPU_TOPOLOGY][SUMMARY]')
    query = raw[offset:]
    assert cpu_query_complete(raw, offset)
    cpu_rows = [line for line in query.splitlines(keepends=True) if line.startswith(b'[CPU_TOPOLOGY][CPU]')]
    assert len(cpu_rows) == 24
    header_end = query.index(b'\n')+1
    prefixes = []
    for count in range(24):
        end = query.index(cpu_rows[count])
        assert not cpu_query_complete(query[:end], 0)
        prefixes.append(dict(complete_cpu_rows=count,bytes=end,accepted=False))
    assert not cpu_query_complete(query[:-1], 0)
    assert not cpu_query_complete(query[:header_end+5760], 0)
    damaged = {
        'duplicate-slot':query.replace(b' slot=23 ',b' slot=22 '),
        'wrong-slot':query.replace(b' slot=23 ',b' slot=24 '),
        'wrong-population':query.replace(b' cpus=24 ',b' cpus=23 '),
        'wrong-generation':query.replace(b'generation=1 slot=23 ',b'generation=2 slot=23 '),
        'extra-row':query+cpu_rows[-1],
        'duplicate-summary':query+query[:header_end],
        'missing-field':query.replace(b' l2_index=',b' unknown_index='),
    }
    refused=[]
    for name,data in damaged.items():
        assert data!=query,name
        try: cpu_query_complete(data,0)
        except ValueError as e: refused.append(dict(name=name,reason=str(e)))
        else: raise AssertionError('accepted '+name)
    with tempfile.TemporaryDirectory(prefix='hobbyos-production-export-') as temporary:
        path=Path(temporary)/'wire';path.write_bytes(query[:header_end])
        def producer():
            with path.open('ab',buffering=0) as f:
                for start in range(header_end,len(query),576):
                    time.sleep(.05);f.write(query[start:start+576])
        writer=threading.Thread(target=producer);started=time.monotonic();writer.start()
        time.sleep(.5)
        short=path.read_bytes();assert not cpu_query_complete(short,0)
        result=wait_cpu_query(path.read_bytes,lambda:True,0)
        writer.join();assert result==query
        elapsed=time.monotonic()-started
    try:wait_cpu_query(lambda:query[:header_end],lambda:True,0,timeout=.01)
    except ValueError as e:assert 'EXPORT_DEADLINE' in str(e)
    else:raise AssertionError('accepted stalled output')
    report=dict(status='PASS_COMPLETE_PRODUCTION_CPU_OUTPUT',original_sha256=hashlib.sha256(raw).hexdigest(),
        query_bytes=len(query),minimum_wire_seconds_after_header=(len(query)-header_end)/11520,
        old_half_second_prefix_bytes=len(short),old_prefix_accepted=False,complete_rows=24,
        paced_complete_seconds=elapsed,partial_prefix_refusals=prefixes,malformed_refusals=refused,
        missing_last_newline_refused=True,stalled_output_refused=True,new_physical_execution=False)
    (output/'receipt.json').write_text(json.dumps(report,indent=2)+'\n')
    print(json.dumps(report,indent=2))


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--raw',type=Path,required=True);parser.add_argument('--output',type=Path,required=True)
    args=parser.parse_args();run(args.raw.resolve(),args.output.resolve())
