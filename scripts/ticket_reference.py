"""Verify the executable test-only ticket source against the accepted tree."""
import hashlib
import json
from pathlib import Path

BASE = '282b4487c8e9dff793be4c7dcf152211bfe56dc7'
EXPECTED = {
    'spinlock.c': '9b11bfabeb0de50b363a3b7ef373fefb4d3c5bc93a5ab50e24db73e3416da00f',
    'spinlock.h': '637f72b8b5324dde400fa270e65b412e64bf7cb263a0729deb34fbcb2afbe359',
}


def identity():
    directory = Path(__file__).resolve().parent/'lock-reference'
    for name, digest in EXPECTED.items():
        path = directory/name
        if path.is_symlink() or hashlib.sha256(path.read_bytes()).hexdigest() != digest:
            raise ValueError('TICKET_SOURCE_'+name)
    return dict(commit=BASE, files=EXPECTED, origin='kernel/src/core', role='ticket-reference')


if __name__ == '__main__':
    print(json.dumps(identity(), sort_keys=True))
