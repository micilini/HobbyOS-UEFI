#!/usr/bin/env python3
"""Package C15 source and evidence under this repository's backups directory."""
import argparse
import hashlib
import io
import json
from pathlib import Path
import shutil
import subprocess
import tarfile
import zipfile


def sha(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream,'sha256').hexdigest()


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--evidence',type=Path,required=True)
    p.add_argument('--output',type=Path,required=True)
    a=p.parse_args();root=Path(__file__).resolve().parents[1]
    evidence=a.evidence.resolve();output=a.output.resolve()
    assert output.is_relative_to(root/'backups') and evidence.is_relative_to(root/'backups')
    assert evidence.is_dir() and not output.exists() and not evidence.is_relative_to(output)
    assert not subprocess.check_output(['git','diff','HEAD','--name-only'],cwd=root).strip(), 'Commit the selected source first'
    output.mkdir();stage=output/'bundle';stage.mkdir();source=stage/'source';source.mkdir()
    archive=subprocess.check_output(['git','archive','--format=tar','HEAD'],cwd=root)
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
    (stage/'README.md').write_text('# C15: proximidade NUMA no escalonador\n\nFontes, imagens de laboratório/produção, seis capturas QEMU e seus discos\napós o boot, controles em C real e tentativas anteriores preservadas.\n\nReprodução offline: `python3 -B source/scripts/numa_scheduler_replay.py\n--bundle /esta/pasta --output /saida/nova`.\nRequer Python 3.12, GCC, mtools e sanitizers. Confere o manifesto,\nELF, FAT, registros, fonte de cada captura e retornos observados por GDB.\nExecuta novamente os controles hospedados e a política de comandos.\nNão inicia VM, não recompila kernel e não acessa hardware.\n\nUse `source/scripts/numa-scheduler-isolate-replay.py --bundle /esta/pasta\n--output-root /saida/nova --original-file /projeto/original/makefile`\npara negar leituras do projeto original ao pai e aos filhos. O isolamento\né de filesystem; não isola rede ou namespaces.\n\nA pista de memória vem da pilha real e está vinculada à geração da tarefa.\nO desempate preserva afinidade, classes, prioridade do criador/última CPU,\nníveis de cache e progresso remoto. Idle pull e periodic mantêm a política\nanterior, sem migração por proximidade isolada. Não mede desempenho físico.\nA validação no Linux do i9 e no bare metal fica para C16. Produção mantém TX-only.\n\nO runtime exato está em evidence/final-runtime-commit.txt e no manifesto.\nPASS do executor e replay são separados do aceite do mantenedor.\n')
    manifest=dict(schema=1,runtime_commit=(evidence/'final-runtime-commit.txt').read_text().strip(),
                  tool_commit=subprocess.check_output(['git','rev-parse','HEAD'],cwd=root,text=True).strip(),
                  omissions=omitted,files={})
    for f in sorted(stage.rglob('*')):
        assert not f.is_symlink()
        if f.is_file():
            manifest['files'][str(f.relative_to(stage))]=dict(bytes=f.stat().st_size,sha256=sha(f))
    (stage/'manifest.json').write_text(json.dumps(manifest,indent=2)+'\n')
    zip_path=output/'HobbyOS-C15-evidencias.zip'
    with zipfile.ZipFile(zip_path,'x',compression=zipfile.ZIP_DEFLATED,compresslevel=6) as z:
        for f in sorted(stage.rglob('*')):
            if f.is_file():z.write(f,str(f.relative_to(stage)))
    with zipfile.ZipFile(zip_path) as z:
        assert z.testzip() is None
        z.extractall(output/'extracted')
        # zipfile restores bytes but drops Unix executable bits. Preserve the
        # recorded source modes so conservative hosted provenance still matches.
        for info in z.infolist():
            mode=(info.external_attr>>16)&0o777
            target=output/'extracted'/info.filename
            assert target.resolve().is_relative_to((output/'extracted').resolve())
            assert mode and target.is_file() and not target.is_symlink()
            target.chmod(mode)
    digest=sha(zip_path)
    (output/'HobbyOS-C15-evidencias.zip.sha256').write_text(digest+'  '+zip_path.name+'\n')
    (output/'package.json').write_text(json.dumps(dict(status='PACKAGED_CRC_OK_REPLAY_PENDING',sha256=digest,
        bytes=zip_path.stat().st_size,files=len(manifest['files']),runtime_commit=manifest['runtime_commit'],
        tool_commit=manifest['tool_commit']),indent=2)+'\n')
    print(json.dumps(dict(archive=str(zip_path),sha256=digest,bytes=zip_path.stat().st_size),sort_keys=True))


if __name__=='__main__':
    main()
