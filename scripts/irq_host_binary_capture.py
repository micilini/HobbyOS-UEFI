"""Bounded binary transport for an already owned tracefs instance."""
import gzip
import hashlib
import json
import os
from pathlib import Path
import select
import signal
import subprocess
import tempfile
import time


class RawCapture:
    def __init__(self, instance, output, helper, limit, uid):
        self.output = output
        self.output.mkdir()
        self.scratch = Path(tempfile.mkdtemp(prefix="hobbyos-observer-", dir="/dev/shm"))
        self.closed = False
        self.archived = False
        self.stderr = (output / "reader.stderr").open("xb")
        self.process = subprocess.Popen([str(helper), instance.name, str(self.scratch), str(limit), str(uid)],
            stdout=subprocess.PIPE, stderr=self.stderr)
        if not select.select([self.process.stdout], [], [], 10)[0] or self.process.stdout.readline() != b"READY\n":
            self.process.terminate()
            self.process.wait(timeout=10)
            raise ValueError("BINARY_READER_NOT_READY")
        (output / "start.json").write_text(json.dumps({"instance":str(instance),"scratch":str(self.scratch),
            "helper_sha256":hashlib.sha256(helper.read_bytes()).hexdigest(),"limit":limit,
            "pid":self.process.pid,"uid_after_open":uid,"ready_monotonic_ns":time.monotonic_ns()})+'\n')

    def positions(self):
        return {p.stem:p.stat().st_size for p in sorted(self.scratch.glob("cpu*.raw"))}

    @property
    def raw_bytes(self):
        return sum(self.positions().values())

    def check(self):
        if not self.closed and self.process.poll() is not None:
            raise ValueError("BINARY_READER_EARLY_EXIT")

    def close(self):
        if self.closed:
            return
        # The owner must disable this instance before asking the reader to
        # finish. It then drains partial pages through libtracefs, without a
        # textual printer or compression competing with the guest workload.
        if self.process.poll() is None:
            self.process.send_signal(signal.SIGTERM)
        data, _ = self.process.communicate(timeout=15)
        self.stderr.close()
        self.closed = True
        (self.output / "reader.stdout").write_bytes(data)
        (self.output / "reader-exit.json").write_text(json.dumps({"status":self.process.returncode,
            "positions":self.positions(),"stopped_monotonic_ns":time.monotonic_ns()})+'\n')
        if self.process.returncode:
            raise ValueError("BINARY_READER_FAILED")

    def archive(self):
        if self.archived:
            return
        if not self.closed:
            raise ValueError("BINARY_READER_STILL_ACTIVE")
        rows=[]
        for source in sorted(self.scratch.glob("cpu*.raw")):
            target=self.output/(source.name+'.gz')
            digest=hashlib.sha256()
            with source.open('rb') as src, gzip.open(target,'xb',compresslevel=1) as dst:
                while chunk:=src.read(1024*1024):
                    digest.update(chunk);dst.write(chunk)
            verify=hashlib.sha256()
            with gzip.open(target,'rb') as stream:
                while chunk:=stream.read(1024*1024):verify.update(chunk)
            if verify.digest()!=digest.digest():raise ValueError('BINARY_ARCHIVE_READBACK')
            rows.append({'file':target.name,'raw_bytes':source.stat().st_size,'raw_sha256':digest.hexdigest(),
                         'gzip_sha256':hashlib.sha256(target.read_bytes()).hexdigest()})
            source.unlink()
        self.scratch.rmdir()
        (self.output/'manifest.json').write_text(json.dumps({'files':rows,'scratch_removed':True,
            'timing_acceptance':False},indent=2)+'\n')
        self.archived=True
