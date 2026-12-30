# C16-A · Evidência da integração local SRAT e NUMA

Em 29/12/2026 a etapa local C16-A passou pelo executor. A reprodução
integral terminou com `PASS_C16_A_OFFLINE_REPLAY`. A C16-B e a decisão
do mantenedor continuam separadas. Progresso aceito da extensão em 3/4.
O ciclo anterior permanece fechado em 13/13.

## Revisões e binários

1. O runtime conferido nos 503 caminhos congelados é
   `1f4691b2051b21583c7cdec045986dc2445a1030`.
2. A ferramenta e a árvore da entrega estão em
   `cf3439745eef31fd22c8b1a6fb8d4e3c2901d1f3`. A documentação posterior não altera os binários.
3. O diretório local das coletas é
   `backups/c12-i9-12900k/c16-001-20261229/`. A seleção de candidatos
   está em `candidate-selection.json` e cada papel tem identificação própria.
   A tabela registra o SHA-256 integral.

| Diretório | Arquivo | SHA-256 |
|---|---|---|
| candidate-lab04 | kernel.elf | <code>dc8ee3fd1a15e27df4a67805158fd58754ccf3f53d8c05a9bcfc4210057dfc8c</code> |
| candidate-lab04 | hobbyos.img | <code>788b049f64a267c25754fa576c2c4675721c1efe95149099bccdaa560d85d890</code> |
| candidate-lab04 | BOOTX64.EFI | <code>0f3352c44100c5df772998232a56cb65b0955f512e137d2df49b1a9292798fcd</code> |
| candidate-production03 | kernel.elf | <code>9bf5054375a64e91ffd98766c8dcd572d871efb6f1e18bb4e8c4a4e48a528c52</code> |
| candidate-production03 | hobbyos.img | <code>bf1294a31df4a9fbf1698500ccf5b071d255a7c935184777e42413e971617a25</code> |
| candidate-production03 | BOOTX64.EFI | <code>0f3352c44100c5df772998232a56cb65b0955f512e137d2df49b1a9292798fcd</code> |

Foram aprovados `make deps-check`, `make kernel-check`, `make image`,
`make stack-check` e `make production-image` conforme `final-gates.json`.
O relatório de pilha registra 203 arquivos e o maior quadro indicado tem
2.000 bytes para o limite de 2.048. O laboratório usa SELFTEST, DEBUG_ASSERT
e SERIAL_CONSOLE. Produção conserva saída serial sem recepção de comandos.

## Matriz local

O plano `qemu-current-plan06.json` e a seleção `final-runs.json` identificam
19 execuções KVM. As 253 chamadas de comando tiveram retorno zero.
Cada diretório `qemuNN` registra a invocação, geometria, origem do firmware,
fontes, identidade da imagem e resultado. O número de nós abaixo inclui
o nó de compatibilidade nos casos em que o firmware não descreveu SRAT.
As distribuições de memória e distâncias constam das invocações e dos
registros da descoberta. Os três últimos perfis usam produção.

| QEMU | Perfil | Papel | CPUs | MiB | Nós | Retornos zero |
|---:|---|---|---:|---:|---:|---:|
| 45 | c16-up-512 | laboratório | 1 | 512 | 1 | 15 |
| 46 | c16-wide-129 | laboratório | 129 | 12288 | 1 | 14 |
| 47 | c16-pair-default | laboratório | 4 | 512 | 2 | 17 |
| 48 | c16-single-4 | laboratório | 4 | 4096 | 1 | 17 |
| 49 | c16-up-1024 | laboratório | 1 | 1024 | 1 | 15 |
| 50 | c16-single-2 | laboratório | 2 | 2048 | 1 | 13 |
| 51 | c16-pair-slit | laboratório | 4 | 512 | 2 | 19 |
| 52 | c16-four-default | laboratório | 4 | 1024 | 4 | 17 |
| 53 | c16-four-slit | laboratório | 4 | 1024 | 4 | 17 |
| 54 | c16-four-inverted | laboratório | 4 | 1024 | 4 | 17 |
| 55 | c16-single-24 | laboratório | 24 | 16384 | 1 | 16 |
| 56 | c16-wide-33 | laboratório | 33 | 4096 | 1 | 14 |
| 57 | c16-wide-65 | laboratório | 65 | 8192 | 1 | 14 |
| 58 | c16-ram-32 | laboratório | 2 | 32768 | 1 | 14 |
| 59 | c16-ram-64 | laboratório | 2 | 65536 | 1 | 14 |
| 60 | c16-ram-128 | laboratório | 2 | 131072 | 1 | 14 |
| 61 | c16-up-512 | produção | 1 | 512 | 1 | 2 |
| 62 | c16-four-slit | produção | 4 | 1024 | 4 | 2 |
| 63 | c16-wide-129 | produção | 129 | 12288 | 1 | 2 |

1. Em `qemu46`, os 129 trabalhadores completaram 1.024 rodadas. A preparação
   durou 16.409.060.870 ns, as barreiras 8.835.670.290 ns e a coleta
   17.044.043.570 ns para os limites de 30, 10 e 30 s. Mantidos os pedidos
   de CPU de 1 s, o observador de 180 s e as regras da exportação.
   O encontro de leitores levou 11.034.048.840 ns dentro dos 15 s, com
   129 retiradas. O teste de TLB confirmou 45 operações e 5.805 respostas.
2. Nos perfis de quatro nós `qemu53` e `qemu54` a inversão declarada das
   distâncias mudou o nó remoto de 1 para 2 na prova de alocação. A
   verificação do escalonador continua separada, com 11 sujeitos retirados
   em cada um dos dois perfis. Os ensaios virtuais medem funcionamento
   nas regiões exercitadas. Não qualificam cadência sob excesso de vCPUs
   nem ganho de acesso numa máquina física multinó.
3. Os cinco papéis de `serial-qemu04` usaram `serial-candidates03`.
   O leitor revalidou os cinco e o controle de ordem do prompt. A captura
   original incompleta em `serial-qemu03` foi preservada. Os 28 conjuntos
   hospedados estão identificados em `host-selection.json`. O grafo de
   travas tem prova adicional. A política de comandos teve 33 execuções.
4. `permanent-interrupts02` passou nas 17 etapas e fechou 17 lançamentos,
   com teste prolongado de 605.533 ms. `permanent-clockevent03` passou nas
   39 etapas e fechou 30 lançamentos. As três medições de controle de
   quatro CPUs atingiram 1.000 na escala do teste, para o mínimo de 700.
   O teste de 24 CPUs registrou 887.700 ms, 24/24 prontas, sem abortos,
   variação no saldo do heap, temporizadores residuais ou falhas. As duas
   campanhas voltaram a passar nos leitores nativos antes do pacote e
   depois da extração.

## Ocorrências preservadas

O [histórico da integração](numa-integration.md) explica o observador
compartilhado, as adaptações dos leitores, os limites de preparação,
a exportação de TLB e o diagnóstico de vídeo. Os perfis anteriores e as
reproduções focais permanecem associados às suas próprias revisões.

1. A primeira campanha permanente de interrupções foi recusada pela
   comparação de tela. O controle corrigido captura os 4.194.304 pixels
   pretos antes da repintura e verifica separadamente o avanço visível.
   Foram conservados o ensaio original, os controles de tela e as 128
   recusas de perturbações da geometria.
2. Em `permanent-clockevent01` o GCC 13.3.0 apresentou erro interno durante
   a compilação de `pmem.c`, antes do primeiro convidado. As cinco
   repetições em `gate-compiler-recheck01.log` geraram o mesmo objeto sem
   repetir o erro. A causa inicial não foi estabelecida.
3. Em `permanent-clockevent02` o supervisor saiu com código 143 após 36
   etapas, durante o último convidado. A origem do sinal não foi estabelecida.
   A identidade do processo, a parada controlada e a preservação das
   capturas parciais constam de `supervisor-interruption.json`,
   `supervisor-cleanup.json` e `interrupted-runtime/`. A seleção usa
   uma repetição integral em `03`. Nenhuma etapa parcial completou o sucessor.

## Transporte e reprodução

1. A entrega `delivery01/HobbyOS-C16-A-evidencias.zip` tem 1133642837
   bytes, 31801 arquivos declarados mais o manifesto e SHA-256
   `b7df32f4c4495f30d66d72e19a4c0b50ed006a5391c3d89d48d7cdabff28b7dd`. O CRC passou. O recibo `package.json` descreve o instante
   anterior à reprodução, que tem recibos próprios em `delivery01/isolated/`.
2. O ZIP contém a árvore congelada, os candidatos e os dados usados na
   reprodução. Para caber no armazenamento admitido, 33 imagens anteriores
   fora da seleção ficaram compactadas em `evidence/historical-disks.zip`.
   Tamanho, conteúdo, modo e CRC foram reconferidos na extração. Nenhum
   binário selecionado depende dessa compactação. As três cópias de
   referência do Linux listadas no manifesto são `LOCAL_ONLY` e não
   alimentam a reprodução. Os dados originais permanecem preservados.
3. `FULL_REPLAY` em extração nova, com restauração dos modos do ZIP.
   O Landlock ABI 8 negou a leitura do arquivo de controle do projeto
   original por nome direto e via `/proc/self/root`, no pai e no filho.
   O controle se aplica ao sistema de arquivos. Rede e namespaces não
   foram isolados. Os recibos são `confinement.json`, `exit.json`,
   `replay/commands.json` e `replay/result.json`. Este último tem SHA-256
   `e4525b4ab8456cd163b23f7092e8d4cc141da962b87613fd6d34ef35ccc60380`. As 65 invocações conferidas retornaram zero, incluindo
   28 suítes hospedadas novas e nova execução do grafo de travas.
   A reprodução inclui recusas de registros adulterados e lê novamente os
   19 convidados e discos. Ela não recompila o kernel nem inicia nova VM.
4. Para reproduzir, usar uma pasta nova em `backups/` com espaço admitido,
   descompactar com os modos Unix registrados e executar a partir da raiz
   do projeto original. Usar `BUNDLE` para o caminho absoluto da extração
   e `OUT` para uma nova pasta de saída fora dela.

```bash
python3 -B "$BUNDLE/evidence/transport-negative-images.py" verify
python3 -B "$BUNDLE/source/scripts/numa-integration-isolate-replay.py" \
  --bundle "$BUNDLE" --output-root "$OUT" --original-file "$PWD/makefile"
```

## Limite da decisão

A próxima etapa começa no Linux do i9. Antes da execução física, identificar
os binários de cada perfil e exigir sua validação em software com a mesma
carga e o mesmo caminho de boot. Uma variação de EFI para o menu ou uma
instrumentação de medição precisa de identidade e validação próprias.
Conferir firmware, 24 CPUs lógicas e 16 núcleos, mapa de RAM e origem dos nós,
TSC, LAPIC de 1 ms, afinidade, pressão, RCU, TLB e IRQ. Preservar três pares
intercalados por carga, teclado local no retorno à produção e a dispensa
anterior do alvo de 50 µs com os valores reais registrados. Distinguir
compatibilidade física em nó único de ganho físico multinó. A entrega local
não encerra C16 nem implica aceite de William.
