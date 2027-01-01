"""Decode x86-64 loader and kernel BootInfo records using an explicit capture schema."""
import struct

PREFIX = struct.pack('<4sHHII', b'HOBI', 2, 16, 656, 0)
PREFIX_CSM = struct.pack('<4sHHII', b'HOBI', 2, 16, 656, 2)
PREFIX_V1 = struct.pack('<4sHHII', b'HOBI', 1, 16, 320, 0)


def decode_pair(original, retained, schema):
    if schema == 3:
        header = PREFIX_CSM if original.startswith(PREFIX_CSM) else PREFIX
        if original[320:] != retained[320:]:
            raise ValueError('BootInfo platform identity or runtime table changed')
    elif schema == 2:
        header = PREFIX_V1
    elif schema == 1:
        header = b''  # Historical, unversioned captures only.
    else:
        raise ValueError('unknown physical readback schema')
    for record in (original, retained):
        if len(record) != 304 + len(header) + (336 if schema == 3 else 0) or not record.startswith(header):
            raise ValueError('BootInfo size or version differs')
    start = len(header)
    serial = start + 40
    if (original[serial:serial+260] != retained[serial:serial+260] or
            struct.unpack_from('<I', original, serial)[0] > 32):
        raise ValueError('BootInfo serial inventory differs')
    return tuple(struct.unpack_from('<5Q', record, start) for record in (original, retained))
