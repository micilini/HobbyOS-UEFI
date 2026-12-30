"""Read the explicit lossless diagnostic-export scope from raw UART bytes."""
import hashlib
import re
import zlib

from numa_verify import require

PROFILE = 'diagnostic-deferred-tx-v1'
CAPACITY = 2048 * 1024
NUMBER = rb'(0|[1-9][0-9]*)'
BEGIN = re.compile(rb'\r\n\[DEFERRED_TX\]\[BEGIN\] session=' + NUMBER +
                   rb' capacity=' + NUMBER + rb'\r\n')
END = re.compile(rb'\r\n\[DEFERRED_TX\]\[END\] session=' + NUMBER +
                 rb' bytes=' + NUMBER + rb' exported=' + NUMBER +
                 rb' pending=' + NUMBER + rb' crc=([0-9a-f]{8}) status=' + NUMBER + rb'\r\n')


def validate_scope(raw, *, session, capacity=CAPACITY):
    """Validate one caller-selected session; preserve surrounding command bytes.

    The CRC is independent of the C implementation and includes exactly the
    emitted body, including UART CR expansion. Neither envelope is included.
    A handler return and its workload records remain separate requirements.
    """
    require(type(raw) is bytes and type(session) is int and 0 < session < 2**64 and
            type(capacity) is int and capacity == CAPACITY, 'DEFER_PROFILE')
    starts, ends = list(BEGIN.finditer(raw)), list(END.finditer(raw))
    require(len(starts) == len(ends) == 1 and raw.count(b'[DEFERRED_TX]') == 2,
            'DEFER_ENVELOPE_POPULATION')
    start, end = starts[0], ends[0]
    require(int(start[1]) == int(end[1]) == session and int(start[2]) == capacity,
            'DEFER_ENVELOPE_IDENTITY')
    require(start.end() <= end.start(), 'DEFER_ENVELOPE_ORDER')
    body = raw[start.end():end.start()]
    require(int(end[2]) == int(end[3]) == len(body) < 4 * capacity and
            int(end[4]) == 0 and int(end[6]) == 1, 'DEFER_EXPORT_COMPLETION')
    require(int(end[5], 16) == zlib.crc32(body), 'DEFER_EXPORT_CRC')
    return dict(profile=PROFILE, status='PASS', session=session, capacity=capacity,
                bytes=len(body), crc32=end[5].decode('ascii'),
                body_sha256=hashlib.sha256(body).hexdigest(),
                begin=start.start(), body_start=start.end(), body_end=end.start(), end=end.end())
