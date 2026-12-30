# C15 — fechamento do executor

Estado: **PASS_TOTAL_EXECUTOR_C15**. Progresso do executor: 3/4.
Aceite do mantenedor registrado separadamente: C13 e C14, 2/4.

## Implementação

Branch `feat/smp-concurrency`, sem push. Implementação do escalonador em
`1262825f2b250febc8bb897ac304bf5afcdfbfc5`; candidato final com correção da
preparação SELFTEST em `6ee06d08320a8dabad84998e806783bb706de67d`.

Uma pista imutável identifica o nó de toda a pilha privada, vinculada à geração
da tarefa. A distância CPU → memória desempata apenas destinos equivalentes.
Mantêm-se criador/última CPU, afinidade, prontidão, classes, níveis topológicos,
quanta, orçamento de inspeções, entrega e transferência física. Busca ociosa e
balanceamento periódico preservam sua política e progresso remoto. A pista
não representa todo o conjunto de memória da tarefa e não provoca migração
isoladamente. Produção continua com serial TX-only.

A consulta ao [Linux, kernel/sched/fair.c em v6.19-rc5](https://github.com/torvalds/linux/blob/v6.19-rc5/kernel/sched/fair.c)
orientou restrições, carga e estabilidade. O arquivo e sua identidade congelada
ficam em `linux-reference/`; o pacote leva o recibo e declara a omissão da cópia
de referência, que não é entrada do replay.

## Evidência nativa

Raiz: `backups/c12-i9-12900k/c15-001-20261228/`.

| Gate | Resultado |
| --- | --- |
| Escalonador NUMA C real | 105 execuções: 69 positivas e 36 mutantes compilados |
| Regressão de placement | 177 execuções: 87 positivas e 90 mutantes compilados |
| Ciclo de vida | 63 execuções: 51 positivas e 12 guardas terminais |
| Pilhas existentes | 21 execuções, sete assuntos em normal/UBSan/ASan |
| Preparação de pilha por nó | 3 execuções com mapping, TLB, retirement e rollback |
| Alocadores | 123 execuções |
| Descoberta NUMA | 23 execuções |
| Política de comandos | 33 casos com o registro real |
| Canonical builds | deps-check, kernel-check via stack-check, image e production-image |
| Stack frames | stack-check PASS, nenhuma violação de 2048 bytes |
| QEMU final | seis boots; 28 retornos exatos de dispatcher iguais a zero |
| Leitor de registros | 20 adulterações recusadas em cada captura multinó |

Total hospedado: **515 execuções C**, além dos 33 casos de política. Normal,
UBSan e ASan mantêm suas opções, incluindo leak checking. Limites e populações
originais são preservados. A suíte selecionada de ciclo de vida inclui todos
os positivos e guardas terminais; os demais mutantes e a matriz integrada de
RCU/timers/TLB/capacidade pertencem à C16.

As capturas finais são qemu02-pair, qemu03-four, qemu04-single, qemu05-absent,
qemu06-production-four e qemu07-production-absent. Os dois guests multinó
executam onze cenários cada, com pilha física alocada no nó pedido, tarefa e
geração, decisão, publicação, célula de wake, CPU/APIC de execução e descarte
confirmado por todas as CPUs. Nó único e SRAT ausente repetem a carga anterior
de balanceamento. Todos os guests de laboratório repetem o cache de alocação,
`taskdiag check` e `irq check`. A produção responde a `mem` e `cpu`.

A admissão de recursos antecede cada boot. Os discos completos após a execução
ficam compactados sem perdas; os runtimes, sockets, PIDs e processos pertencentes
à campanha foram encerrados. Os candidatos finais são candidate-lab02 e
candidate-production02, descritos por hashes, flags e cinco payloads FAT.

## Falhas preservadas

`attempt-chronology.json` lista o escape inicial do mutante de intervalo parcial,
nomes duplicados no relatório hospedado, adaptações antigas de pilhas/CPU e os
builds recusados. As falhas não recebem crédito da execução sucessora.

qemu01-pair retornou falha no cenário de índice 6, o segundo despertar. O teste interpretava
CPU de publicação como contador e deixava a CPU acordadora ficar ociosa antes
da observação. A correção mantém essa CPU ocupada por uma espera limitada, com
IRQs habilitadas e sem alocação/bloqueio no pin; corrige o campo e preserva os
onze cenários e prazo de 120 s. O escalonador de produção não foi alterado.

qemu02-pair completou as cargas, mas o leitor indexou a lista validada de
retirements como dicionário. `reader-correction.json` identifica leitores,
entradas e replay dos bytes originais. Não se apresenta essa correção como
novo boot. O leitor corrigido recusou as vinte adulterações sem enfraquecer
a relação entre backing, tarefa, geração, CPU e descarte.

Os adaptadores hospedados de pilhas foram atualizados para a capacidade de
2.048 slots. O caso de serviço retém as estruturas atuais e projeta explicitamente
suas duas CPUs simuladas no formato histórico para testar o leitor legado;
não fornece prova do layout de guest atual nem de hardware físico.

## Entrega e limites

Entrega: `delivery01/HobbyOS-C15-evidencias.zip`, 221,685,098 bytes.
SHA-256: `19e47b807125965e5010d0f26d2ae2602666892324c43d9423fb1fdec4f499b2`.

O replay completo em `replay-isolated02/` passou, revalidando seis capturas e
os cinco payloads de cada disco, executando novamente os 515 casos C, os 33
casos de política e os 20 controles de registros. O processo principal e um
filho recusaram leitura do projeto original, inclusive via `/proc/self/root`.
É confinamento de filesystem, não de rede ou namespaces. Não houve novos
boots nem nova compilação do kernel durante o replay.

A primeira tentativa isolada recusou a perda de bits de execução causada
por `zipfile.extractall`. Os bytes e metadados Unix corretos já estavam no ZIP.
`extraction-permissions.json` registra sua restauração sem mudar conteúdo,
e `EXTRACTION.md` orienta extrair preservando permissões. A recusa original
permanece em `replay-isolated01/`. O empacotador foi corrigido para próximas
entregas em `a149ce865286be2f9fe2925719c7f8da7db96da2`; o arquivo atual mantém
o produtor `ef45b0e128e85d74d0d6b70d3beb867b48ab55b9`.

`delivery01/verification.json` é o recibo final. O ZIP conserva o estado de
pré-replay do relatório, sem ser reescrito depois da verificação. A cópia de
preparação `delivery01/bundle` foi parcialmente retirada após conferir ZIP
e extração; os registros nativos, ZIP e extração de replay continuam íntegros.
O journal está em `delivery-stage-retirement01/`.

A limpeza documentada em staging-retirement/ retirou 2.368.946.176 bytes
alocados de uma extração descartável da C12 após reconstrução exata a partir
do ZIP aceito. O ZIP, sua identidade e os registros nativos permanecem. A
extração parcial deve ser reconstruída antes de ser usada como entrada completa.

Não houve acesso ao i9, COM, USB ou hardware físico. A C16 é a fase final:
regressão integrada local, validação no Linux do i9 e depois bare metal via
GRUB/serial. Nenhum ganho de desempenho físico NUMA é inferido desta fase.
