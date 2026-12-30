"""Persist a host observation before any rejecting annotation or validation."""
from copy import deepcopy
import hashlib
import os
from pathlib import Path
import time
import memory_evidence as E


class CaptureError(ValueError):
    def __init__(self, reason, phase, details=None):
        super().__init__(reason)
        self.phase = phase
        self.details = details or {}


def durable(path, data):
    """Exclusive receipt; write and directory errors are collection failures."""
    with Path(path).open('xb') as stream:
        stream.write(data)
        stream.flush()
        os.fsync(stream.fileno())
    fd = os.open(Path(path).parent, os.O_RDONLY | os.O_DIRECTORY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def capture(path, sample, validate, binding):
    path = Path(path)
    raw_path = path.with_suffix('.raw.json')
    receipt_path = path.with_suffix('.capture.json')
    receipt = dict(schema=1, binding=deepcopy(binding), begin_ns=time.monotonic_ns(),
                   status='CAPTURING', raw=raw_path.name, accepted=path.name)
    phase = 'sample'
    try:
        row = sample()
        data = E.canonical(row)
        phase = 'raw-write'
        durable(raw_path, data)
        receipt.update(raw_sha256=hashlib.sha256(data).hexdigest(), raw_bytes=len(data),
                       sampled_ns=time.monotonic_ns())
        phase = 'validation'
        accepted = deepcopy(row)
        validate(accepted)
        phase = 'accepted-write'
        durable(path, E.canonical(accepted))
        receipt.update(status='ACCEPTED', accepted_sha256=E.sha(path))
    except Exception as error:
        receipt.update(status='REJECTED', phase=phase, reason=str(error),
                       error_type=type(error).__name__, details=getattr(error, 'details', {}),
                       end_ns=time.monotonic_ns())
        try:
            durable(receipt_path, E.canonical(receipt))
        except Exception as write_error:
            raise CaptureError('HOST_CAPTURE_RECEIPT_WRITE_FAILED: ' + str(write_error),
                               'receipt-write', {'original_reason':str(error), 'original_phase':phase}) from write_error
        raise CaptureError(str(error), phase, receipt['details']) from error
    receipt['end_ns'] = time.monotonic_ns()
    try:
        durable(receipt_path, E.canonical(receipt))
    except Exception as error:
        raise CaptureError('HOST_CAPTURE_RECEIPT_WRITE_FAILED: ' + str(error), 'receipt-write') from error
    return accepted
