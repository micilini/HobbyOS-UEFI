"""Stable short identifier for the serial lab kernel source, independent of Git."""
import hashlib
from pathlib import Path

digest = hashlib.sha256()
paths = [Path('makefile'), Path(__file__).relative_to(Path.cwd())]
for root in ('kernel', 'shared', 'bootloader'):
    paths.extend(p for p in Path(root).rglob('*') if p.suffix in ('.c','.h','.S','.ld'))
for path in sorted(paths):
    digest.update(path.as_posix().encode() + b'\0' + hashlib.sha256(path.read_bytes()).digest())
print(digest.hexdigest()[:16])
