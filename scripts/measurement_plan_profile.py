"""Produce the explicitly identified TX-only derivative in a fresh source tree."""
import argparse
import json
from pathlib import Path
import subprocess

from numa_integration_current import contract, sha
from numa_verify import require

ROOT = Path(__file__).resolve().parents[1]
DRIVER = 'kernel/src/drivers/serial.c'
PATCH = Path(__file__).with_name('measurement-plan-deferred.patch')
PATCH_SHA = '11997e04caab89aacd4235a3dc8b0820d92d6d38d8aaa01c072072d7f6f62d34'
RESULT_SHA = '6b0d77b5193c680deb6c7936ab77f66f7976dd899e23180d73d8824976968837'
BASE_ID = '387cb14e4a2e01c6'
SOURCE_ID = '58c054ad194b7da4'
PROFILE = 'measurement-deferred-v1'


def source_id(source):
    return subprocess.check_output(['python3', '-B', 'scripts/serial-build-id.py'],
                                   cwd=source, text=True).strip()


def verify(source, baseline):
    source = Path(source).resolve(strict=True)
    require(sha(PATCH) == PATCH_SHA, 'TX_PLAN_PATCH')
    paths = [Path('makefile')]
    for parent in ('kernel', 'bootloader', 'shared'):
        paths += [p.relative_to(source) for p in (source / parent).rglob('*')
                  if p.suffix in ('.c', '.h', '.S', '.ld')]
    expected = baseline['files'] | {DRIVER: RESULT_SHA}
    require({str(p): sha(source / p) for p in paths} == expected and
            source_id(source) == SOURCE_ID, 'TX_PLAN_DERIVATIVE')
    return dict(profile=PROFILE, base_commit=baseline['runtime_commit'], original=BASE_ID,
                source_id=SOURCE_ID, patch_sha256=PATCH_SHA, path=DRIVER,
                before=baseline['files'][DRIVER], after=RESULT_SHA)


def prepare(source):
    source = Path(source).resolve(strict=True)
    require(source != ROOT and not (source / '.git').exists() and
            not any((source / name).exists() for name in ('kernel.elf', 'hobbyos.img', 'BOOTX64.EFI')),
            'TX_PLAN_CLEAN_ARCHIVE_REQUIRED')
    require(sha(PATCH) == PATCH_SHA and (source / DRIVER).resolve() == source / DRIVER,
            'TX_PLAN_PATCH_OR_DESTINATION')
    baseline = contract(source)
    require(source_id(source) == BASE_ID, 'TX_PLAN_ORIGINAL')
    subprocess.run(['patch', '-p1', '--batch', '--forward', '--fuzz=0', '--no-backup-if-mismatch',
                    '--silent', '-i', str(PATCH.resolve())], cwd=source, check=True)
    return verify(source, baseline)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source', type=Path)
    print(json.dumps(prepare(parser.parse_args().source), indent=2))
