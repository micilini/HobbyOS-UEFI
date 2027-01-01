#!/usr/bin/env python3
"""Package C13 source and evidence under this repository's backups directory."""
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
    (stage/'README.md').write_text('''# C13: descoberta SRAT/NUMA

Este pacote contém fontes, imagens de laboratório e produção, seis capturas
QEMU finais, discos completos após cada boot, provas hospedadas e tentativas
anteriores preservadas. C14/C15 e validação física C16 não estão concluídas.

Reprodução offline, a partir desta pasta:

```sh
python3 -B source/scripts/numa_replay.py --output /caminho/novo/resultado
```

Requer Python 3.12, GCC, mtools e runtime de sanitizers locais. O replay
confere o manifesto, ELF e payloads FAT, reinterpreta as seis capturas, confere
as provas hospedadas e executa novamente os controles de registros, C real
normal/UBSan/ASan com leaks e política de comandos. Não inicia VMs, não recompila
o kernel e não acessa hardware físico. A suíte CPUID concorrente tem replay de
seus registros e fontes; suas 51 execuções originais ficam preservadas.

Para bloquear o acesso ao projeto original, use `numa-isolate-replay.py` com
`--bundle`, `--output-root` novo e `--original-file` apontando para um arquivo
real do projeto original. O runner confirma a recusa no pai e num filho.
Ele restringe o filesystem; não estabelece isolamento de rede ou namespaces.

O runtime testado é o commit 6f42772c0ca0dc5f4dcefde1e6c0d9bde9a9c92d.
A revisão de ferramentas consta no manifesto. Alterações posteriores do leitor
foram reaplicadas às capturas sem substituir os bytes ou os resultados nativos.
Os fontes externos consultados são referências locais opcionais: URLs e hashes
estão incluídos; esses arquivos não são dependências do replay.

Os resultados de produção têm observação GDB do retorno dos comandos e não
fornecem autoridade de tempo. O i9 e a COM não participaram desta fase.
Aceite do mantenedor é separado do PASS do executor e da reprodução offline.
''')
    manifest=dict(schema=1,runtime_commit='6f42772c0ca0dc5f4dcefde1e6c0d9bde9a9c92d',
                  tool_commit=subprocess.check_output(['git','rev-parse','HEAD'],cwd=root,text=True).strip(),
                  omissions=omitted,files={})
    for f in sorted(stage.rglob('*')):
        assert not f.is_symlink()
        if f.is_file():
            manifest['files'][str(f.relative_to(stage))]=dict(bytes=f.stat().st_size,sha256=sha(f))
    (stage/'manifest.json').write_text(json.dumps(manifest,indent=2)+'\n')
    zip_path=output/'HobbyOS-C13-evidencias.zip'
    with zipfile.ZipFile(zip_path,'x',compression=zipfile.ZIP_DEFLATED,compresslevel=6) as z:
        for f in sorted(stage.rglob('*')):
            if f.is_file():z.write(f,str(f.relative_to(stage)))
    with zipfile.ZipFile(zip_path) as z:
        assert z.testzip() is None
        z.extractall(output/'extracted')
    digest=sha(zip_path)
    (output/'HobbyOS-C13-evidencias.zip.sha256').write_text(digest+'  '+zip_path.name+'\n')
    (output/'package.json').write_text(json.dumps(dict(status='PACKAGED_CRC_OK_REPLAY_PENDING',sha256=digest,
        bytes=zip_path.stat().st_size,files=len(manifest['files']),runtime_commit=manifest['runtime_commit'],
        tool_commit=manifest['tool_commit']),indent=2)+'\n')
    print(json.dumps(dict(archive=str(zip_path),sha256=digest,bytes=zip_path.stat().st_size),sort_keys=True))


if __name__=='__main__':
    main()
