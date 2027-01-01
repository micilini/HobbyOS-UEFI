#!/usr/bin/env python3
"""Package C16-A source and evidence under this repository's backups directory."""
import argparse
import contextlib
import fcntl
import hashlib
import io
import json
import os
from pathlib import Path
import shutil
import stat
import subprocess
import tarfile
import zipfile
from validation_resources import admit
import validation_retention as retention


def sha(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream,'sha256').hexdigest()


def retire_staging(root,stage,archive_path,output):
    """Reconstruct every archive member before retiring this disposable copy."""
    receipt=output/'staging-retirement';receipt.mkdir()
    selected=[];proof=[]
    with zipfile.ZipFile(archive_path) as archive:
        members=archive.infolist()
        assert len({i.filename for i in members})==len(members)
        assert {str(p.relative_to(stage)) for p in stage.rglob('*') if p.is_file()}=={i.filename for i in members}
        for info in members:
            path=stage/info.filename
            assert path.resolve().is_relative_to(stage) and path.is_file() and not path.is_symlink()
            temporary=receipt/'reconstruction.tmp'
            with archive.open(info) as src,temporary.open('xb') as dst:shutil.copyfileobj(src,dst)
            digest=sha(temporary)
            assert temporary.stat().st_size==path.stat().st_size==info.file_size and digest==sha(path)
            temporary.unlink()
            proof.append(dict(member=info.filename,bytes=info.file_size,sha256=digest))
            selected.append(dict(path=str(path.relative_to(root)),category='disposable-materialization',
                reason='Packaging stage reconstructed exactly from the preserved final ZIP before fresh extraction.',consumers=[]))
    kept=retention.kept_manifest(root,[dict(path=str(archive_path.relative_to(root)),
        consumers=['Complete C16-A source/evidence transport and fresh extraction'])])
    @contextlib.contextmanager
    def existing_lock(root,exclusive=True):
        descriptor=os.open(Path(root)/'backups/.artifact-maintenance.lock',os.O_RDONLY|os.O_NOFOLLOW)
        try:
            assert stat.S_ISREG(os.fstat(descriptor).st_mode)
            fcntl.flock(descriptor,(fcntl.LOCK_EX if exclusive else fcntl.LOCK_SH)|fcntl.LOCK_NB)
            yield
        finally:os.close(descriptor)
    original_lock=retention.exclusion
    try:
        retention.exclusion=existing_lock
        plan=retention.plan(root,selected,kept)
        for name,value in [('kept',kept),('plan',plan),('reconstruction',proof)]:
            (receipt/(name+'.json')).write_text(json.dumps(value,indent=2)+'\n')
        result=retention.apply(root,plan,kept,receipt/'journal.jsonl')
        (receipt/'result.json').write_text(json.dumps(result,indent=2)+'\n')
    finally:retention.exclusion=original_lock
    for directory in sorted(stage.rglob('*'),key=lambda p:len(p.parts),reverse=True):
        assert directory.is_dir() and not directory.is_symlink();directory.rmdir()
    stage.rmdir()
    return {k:result[k] for k in ('status','removed_files','observed_free_delta','kept_recheck')}


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--evidence',type=Path,required=True)
    p.add_argument('--output',type=Path,required=True)
    a=p.parse_args();root=Path(__file__).resolve().parents[1]
    evidence=a.evidence.resolve();output=a.output.resolve()
    assert output.is_relative_to(root/'backups') and evidence.is_relative_to(root/'backups')
    assert evidence.is_dir() and not output.exists() and not evidence.is_relative_to(output)
    assert not subprocess.check_output(['git','diff','HEAD','--name-only'],cwd=root).strip(), 'Commit the selected source first'
    output.mkdir()
    archive=subprocess.check_output(['git','archive','--format=tar','HEAD'],cwd=root)
    # At most one expanded packaging copy exists at a time. Use an uncompressed
    # ZIP bound, not an assumed compression ratio; keep the existing floor.
    input_bytes=len(archive);input_files=0;largest=0
    for child in evidence.iterdir():
        if child==output or (child.is_dir() and child.name.startswith('delivery') and (child/'package.json').is_file()):continue
        for item in ([child] if child.is_file() else child.rglob('*')):
            if item.is_file():
                size=item.stat().st_size;input_bytes+=size;input_files+=1;largest=max(largest,size)
    upper_bound=input_bytes+(input_bytes+99)//100+4096*(input_files+2000)
    admit(output,stages={'package':{'state':'MISSING'}},durable={'package':2*upper_bound},
          temporary=max(128*1024**2,largest),minimum=4*1024**3,purpose='before-c16-packaging')
    stage=output/'bundle';stage.mkdir();source=stage/'source';source.mkdir()
    with tarfile.open(fileobj=io.BytesIO(archive)) as tar:
        tar.extractall(source,filter='data')
    target=stage/'evidence';target.mkdir()
    omitted=[]
    for child in sorted(evidence.iterdir()):
        if child==output:
            continue
        assert not child.is_symlink()
        if child.is_dir() and child.name.startswith('delivery') and (child/'package.json').is_file():
            dest=target/'prior-deliveries'/child.name;dest.mkdir(parents=True)
            shutil.copyfile(child/'package.json',dest/'package.json')
            for f in child.glob('*.zip'):
                omitted.append(dict(path=str(f.relative_to(evidence)),sha256=sha(f),
                    status='LOCAL_ONLY_SUPERSEDED_DELIVERY_STAGE_NOT_NATIVE_INPUT'))
        elif child.name=='linux-reference':
            dest=target/child.name;dest.mkdir()
            for f in sorted(child.rglob('*')):
                if f.is_file():
                    if f.suffix=='.json':
                        d=dest/f.relative_to(child);d.parent.mkdir(parents=True,exist_ok=True);shutil.copyfile(f,d)
                    else:
                        omitted.append(dict(path=str(f.relative_to(evidence)),sha256=sha(f),status='LOCAL_ONLY_REFERENCE_NOT_REPLAY_INPUT'))
        elif child.is_dir():
            shutil.copytree(child,target/child.name)
        else:
            shutil.copyfile(child,target/child.name)
    (stage/'README.md').write_text('# C16-A: integração local SRAT/NUMA\n\nFontes congeladas, imagens exatas e capturas locais de capacidade, firmware,\nalocação, escalonador, RCU, TLB, relógio, IRQ e serial. As tentativas anteriores\npermanecem identificadas, inclusive recusas e falhas de preparação.\n\nReprodução offline: `python3 -B source/scripts/numa_integration_replay.py\n--bundle /esta/pasta --output /saida/nova`.\nRequer Python 3.12, GCC, binutils, mtools e sanitizadores. Confere o manifesto,\nELF/FAT, populações completas, registros brutos e retornos dos comandos.\nExecuta novamente a população hospedada, inclusive as mutações causais.\nNão inicia máquinas virtuais nem executa testes físicos.\n\nUse `source/scripts/numa-integration-isolate-replay.py --bundle /esta/pasta\n--output-root /saida/nova --original-file /projeto/original/makefile`\npara negar leituras do projeto original ao pai e aos filhos. O isolamento\né de filesystem; não isola rede nem namespaces. Os modos Unix do ZIP devem\nser restaurados antes do replay; a extração feita pelo empacotador os preserva.\n\nO runtime e a seleção final de tentativas estão em evidence/. A aprovação\nlocal C16-A antecede a validação no host do i9 e bare metal C16-B; não encerra a C16.\nGeometrias NUMA no QEMU não são medições de ganho em hardware multinó.\nProdução mantém a UART TX-only. O aceite permanece com o mantenedor.\n')
    manifest=dict(schema=1,runtime_commit=(evidence/'final-runtime-commit.txt').read_text().strip(),
                  tool_commit=subprocess.check_output(['git','rev-parse','HEAD'],cwd=root,text=True).strip(),
                  omissions=omitted,files={})
    for f in sorted(stage.rglob('*')):
        assert not f.is_symlink()
        if f.is_file():
            manifest['files'][str(f.relative_to(stage))]=dict(bytes=f.stat().st_size,sha256=sha(f))
    (stage/'manifest.json').write_text(json.dumps(manifest,indent=2)+'\n')
    zip_path=output/'HobbyOS-C16-A-evidencias.zip'
    with zipfile.ZipFile(zip_path,'x',compression=zipfile.ZIP_DEFLATED,compresslevel=6) as z:
        for f in sorted(stage.rglob('*')):
            if f.is_file():z.write(f,str(f.relative_to(stage)))
    with zipfile.ZipFile(zip_path) as z:
        assert z.testzip() is None
    retirement=retire_staging(root,stage,zip_path,output)
    with zipfile.ZipFile(zip_path) as z:
        z.extractall(output/'extracted')
        # zipfile restores bytes but drops executable bits. Preserve the
        # recorded source modes so conservative hosted provenance still matches.
        for info in z.infolist():
            mode=(info.external_attr>>16)&0o777
            target=output/'extracted'/info.filename
            assert target.resolve().is_relative_to((output/'extracted').resolve())
            assert mode and target.is_file() and not target.is_symlink()
            target.chmod(mode)
    digest=sha(zip_path)
    (output/'HobbyOS-C16-A-evidencias.zip.sha256').write_text(digest+'  '+zip_path.name+'\n')
    (output/'package.json').write_text(json.dumps(dict(status='PACKAGED_CRC_OK_REPLAY_PENDING',sha256=digest,
        bytes=zip_path.stat().st_size,files=len(manifest['files']),runtime_commit=manifest['runtime_commit'],
        tool_commit=manifest['tool_commit'],staging_retirement=retirement),indent=2)+'\n')
    print(json.dumps(dict(archive=str(zip_path),sha256=digest,bytes=zip_path.stat().st_size),sort_keys=True))


if __name__=='__main__':
    main()
