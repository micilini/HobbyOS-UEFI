#!/usr/bin/env python3
"""Check local socket path capacity before starting an owned QEMU process."""
import json
import os
import sys

MAX_PATH_BYTES = 107  # The host sun_path field has 108 bytes including the terminating NUL.
ROLES = frozenset(('hmp', 'qmp', 'gdb', 'serial'))


def validate(paths):
    for role, path in paths:
        if role not in ROLES or not path or '\0' in path:
            raise ValueError(dict(reason='INVALID_SOCKET_PATH', role=role))
        # Preserve the exact syscall pathname: making a relative path absolute
        # would reject a valid short socket under a long working directory.
        length = len(os.fsencode(path))
        if length > MAX_PATH_BYTES:
            raise ValueError(dict(reason='AF_UNIX_PATH_CAPACITY', role=role,
                                  bytes=length, maximum=MAX_PATH_BYTES))


def main(argv):
    if not argv or len(argv) % 2:
        print('Expected socket role/path pairs', file=sys.stderr)
        return 2
    try:
        validate(zip(argv[::2], argv[1::2]))
    except ValueError as error:
        print('[QEMU][SOCKET_PATH] ' + json.dumps(error.args[0], sort_keys=True),
              file=sys.stderr)
        return 2
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
