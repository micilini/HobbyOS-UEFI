#!/usr/bin/env python3
"""Check the actual reference binding against retained, identified source trees."""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import shutil
from types import SimpleNamespace


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source', type=Path, required=True)
    parser.add_argument('--reference-source', type=Path, required=True)
    parser.add_argument('--reference', required=True)
    parser.add_argument('--source-id', required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    spec = importlib.util.spec_from_file_location('reference_binding',
        Path(__file__).with_name('verify-serial-workload-reference.py'))
    reader = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(reader)
    original = args.reference_source.resolve()
    derived = args.source.resolve()

    def ignore(_folder, names):
        return [n for n in names if n in ('artifacts', '__pycache__') or
                n.endswith(('.o', '.d', '.su', '.pyc'))]

    # Hard links avoid duplicating the image. Every mutation replaces its own
    # directory entry; no linked inode is ever opened for writing.
    for name, source in (('original', original), ('derived', derived)):
        shutil.copytree(source, out / name / 'source', copy_function=os.link,
                        ignore=ignore if name == 'derived' else None)
    os.link(original.parent / 'manifest.json', out / 'original/manifest.json')
    for name in ('receipt.json', 'adaptation.json'):
        os.link(derived.parent / name, out / 'derived' / name)
    bound = SimpleNamespace(reference=args.reference, source_id=args.source_id,
        source=out / 'derived/source', reference_source=out / 'original/source')
    positive = reader.source_binding(bound)
    results = []

    def reject(label, reason, file=None, content=None, source_id=None, symlink=False):
        saved_id = bound.source_id
        saved = out / 'saved-entry'
        existed = file is not None and file.exists()
        if existed:
            file.rename(saved)
        try:
            if source_id is not None:
                bound.source_id = source_id
            if file is not None:
                if symlink:
                    file.symlink_to(saved)
                else:
                    with file.open('xb') as stream:
                        stream.write(content)
                (out / (label + '.input')).write_bytes(content or b'SYMLINK')
            try:
                reader.source_binding(bound)
            except ValueError as error:
                assert str(error) == reason, (label, reason, str(error))
                results.append(dict(case=label, rejected_by=str(error)))
            else:
                raise AssertionError('Incorrectly accepted: ' + label)
        finally:
            bound.source_id = saved_id
            if file is not None:
                file.unlink()
            if existed:
                saved.rename(file)

    reject('unknown-derivative', 'REFERENCE_UNREGISTERED_DERIVATIVE', source_id='0000000000000000')
    reject('original-manifest', 'REFERENCE_ORIGINAL_MANIFEST',
           out / 'original/manifest.json', b'{}\n')
    reject('original-reader', 'REFERENCE_ORIGINAL_SOURCE_DRIFT',
           bound.reference_source / 'scripts/verify-concurrency-baseline.py', b'# changed\n')
    reject('undeclared-runtime', 'REFERENCE_UNDECLARED_DERIVATIVE_CHANGE',
           bound.source / 'kernel/kernel.c', b'/* changed */\n')
    reject('undeclared-extra', 'REFERENCE_UNDECLARED_DERIVATIVE_CHANGE',
           bound.source / 'undeclared-input.txt', b'unregistered\n')
    reject('build-receipt', 'REFERENCE_BUILD_RECEIPT', out / 'derived/receipt.json', b'{}\n')
    reject('adaptation-receipt', 'REFERENCE_ADAPTATION_RECEIPT',
           out / 'derived/adaptation.json', b'{}\n')
    reject('kernel-artifact', 'REFERENCE_DERIVATIVE_ARTIFACT kernel.elf',
           bound.source / 'kernel.elf', b'changed binary\n')
    reject('source-symlink', 'REFERENCE_SOURCE_SYMLINK',
           bound.source / 'kernel/kernel.c', symlink=True)
    assert reader.source_binding(bound) == positive
    receipt = dict(status='PASS_REFERENCE_SOURCE_BINDING', positive=positive,
                   negative_cases=results, originals_preserved=True,
                   reader_sha256=hashlib.sha256(Path(spec.origin).read_bytes()).hexdigest())
    (out / 'result.json').write_text(json.dumps(receipt, indent=2) + '\n')
    print(json.dumps(dict(status=receipt['status'], negative_cases=len(results))))


if __name__ == '__main__':
    main()
