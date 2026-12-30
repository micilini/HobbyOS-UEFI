# C14 — PASS TOTAL do executor

Em 28/12/2026, a C14 concluiu a alocação física com preferência por memória
local, alternativas por distância e preservação da origem das páginas.
O ciclo anterior permanece aceito em 13/13. A extensão tem **2/4 implementadas**;
William já aceitou a C13, e o aceite da C14 é separado deste resultado.
A próxima fase é C15, proximidade no escalonador. Linux do i9 e bare metal
continuam reservados à C16. Não houve acesso à COM, escrita de mídia ou push.

O runtime testado é `764b0a1f7a4aafc683f5bd84f01f5d0149aa71a2`, na branch
`feat/smp-concurrency`. A revisão de ferramentas e documentação do pacote é
`53d7b86bb104839f9c30121a0f3671813308e494`. Os commits posteriores de fechamento
não representam kernels novos. Consulte [numa-allocation.md](numa-allocation.md)
para os contratos e [a referência Linux](numa-linux-reference.md) para o contexto.

## Implementação

O PMM prepara no boot um índice imutável de CPUs, faixas e ordem dos nós.
Uma CPU elegível tenta seu cache e seu nó. Sob falta de memória local, drena
as páginas retidas antes de buscar outros nós alcançáveis por distância.
O endereço físico determina a origem; páginas remotas não abastecem as sobras
do cache local. A CPU é consultada novamente sob o lock IRQ-save do backend.

DMA, pedidos contíguos, alinhados e limitados por endereço preservam a busca
global. A falha de metadados opcionais mantém a política global sem reduzir
CPUs ou RAM. O censo por nó usa o mesmo corte de bitmap e caches do global,
com correção dos prefixos durante escrita concorrente. Classes, quanta,
escalonamento, lifetime, TLB, clocks e LAPIC de 1.000 µs foram preservados.

## Gates concluídos

| Gate | Resultado |
| --- | --- |
| Dependências, kernel, pilha e imagem | PASS pelos targets canônicos |
| Pilha | 206 arquivos; máximo 2.000 bytes, limite 2.048; código novo até 640 |
| C14 em C real | 84 execuções: 16 casos e 12 mutantes compilados, em normal/UBSan/ASan com leaks |
| Alocadores existentes | 123 execuções: 17 cenários e 24 mutantes nos três modos |
| Descoberta/PMM/boot/ACPI | 23 execuções, incluindo as oito recusas causais preservadas |
| Política de comandos | 33 execuções do registro real |
| Leitor das evidências | Um positivo e 16 recusas; alterações semânticas com CRC/FNV recalculados |
| Produção | Build canônico, comandos de laboratório excluídos, RX desligado |
| Entrega | ZIP com CRC e replay integral do escopo declarado em nova extração confinada |

Os testes hospedados incluem threads reais, devolução entre CPUs, censo durante
mutação, conservação, esgotamento completo, DMA, reservas, migração entre a
tentativa local e o backend, nós sem memória, distância 255, falta de metadados
e índice com 2.048 CPUs lógicas e 512 nós. Os 230 casos em C e os 33 de política
de comandos também foram executados novamente a partir da extração do pacote.

| Boot final QEMU/KVM | CPUs | RAM | Resultado |
| --- | ---: | ---: | --- |
| qemu07-pair | 4 | 512 MiB, dois nós | Esgotamento local, remoto no nó 1, recuperação local |
| qemu08-four | 4 | 768 MiB, quatro nós | Primeira alternativa no nó 1 |
| qemu09-inverted | 4 | 768 MiB, quatro nós | Distâncias invertidas: primeira alternativa no nó 2 |
| qemu10-absent | 1 | 512 MiB | Compatibilidade sem SRAT |
| qemu11-production-four | 4 | 768 MiB | Produção com quatro nós; `mem` e `cpu` retornaram zero |
| qemu12-production-absent | 1 | 512 MiB | Produção sem SRAT; `mem` e `cpu` retornaram zero |

Cada rodada focal manteve 2.807 páginas locais antes de obter uma remota,
escreveu e releu os dados, recebeu uma devolução por outra CPU e recuperou
a página local exata. As duas alternativas dos perfis de quatro nós tinham
a mesma oferta elegível. Os três boots focais executaram também o teste antigo
de cache, com 1.024 rodadas por CPU, hardening e IRQ. Os 24 comandos finais
tiveram retorno zero observado no dispatcher. GDB não fornece autoridade de
desempenho ou latência; nenhuma melhoria física é reivindicada.

OOM global foi exercitado no PMM em C hospedado. Na VM, o teste esgota o nó
local real e recusa um intervalo de uma página ainda pertencente ao cliente,
mantendo RAM disponível para os serviços do kernel. A C14 não reivindica
esgotamento global de RAM do guest ou validação física NUMA.

## Preservação e entrega

Os seis primeiros boots funcionais ficaram preservados, sem crédito na campanha
final: o coletor não registrava a admissão de armazenamento. O sucessor manteve
as mesmas imagens, cargas e prazos e usou a admissão canônica antes de cada boot.
O replay também manteve a provisão de quatro GiB. As falhas iniciais de build
e o controle de censo que inicialmente não detectava um mutante permanecem
registrados; a cobertura corrigida passou nos três modos. Não foi guardada uma
árvore completa dos dois primeiros builds recusados, que não recebem crédito.

A limpeza removeu 417 cópias de preparação da C12, após conferir cada membro
no ZIP final e na extração intacta, com inspeção de usuários, exclusão de novas
coletas, verificação de inode/hash e journal. A liberação observada foi
2.147.446.784 bytes. `040-lock-reconciliation-20261228/delivery-stage01` agora
é parcial. O ZIP aceito da C12, sua extração e os registros nativos continuam
intactos. O arquivo C12 é dependência local dessa limpeza, fora do replay C14.

A evidência atual fica em `backups/c12-i9-12900k/c14-001-20261228/`.
Todos os discos completos após boot, cinco payloads FAT, serial/debug/trace,
retornos e fontes vinculadas foram conferidos. Nenhum QEMU/GDB ou diretório
temporário da campanha permaneceu em execução.

- [ZIP da C14](../../backups/c12-i9-12900k/c14-001-20261228/delivery02/HobbyOS-C14-evidencias.zip): 70.558.499 bytes.
- SHA-256: `29bad700044417f243fcd1d8b20595e9a74d4c0cb10cde0594dfbfefcf68e9f7`.
- [Verificação final](../../backups/c12-i9-12900k/c14-001-20261228/delivery02/verification.json).
- [Replay independente](../../backups/c12-i9-12900k/c14-001-20261228/delivery02/offline-replay.json).
- [Confinamento](../../backups/c12-i9-12900k/c14-001-20261228/delivery02/confinement.json).

O replay bloqueou leituras do projeto original no pai e em um filho, inclusive
pelo alias de `/proc/self/root`. O confinamento é de filesystem; não é isolamento
de rede ou namespaces. Não houve novo boot, rebuild de kernel ou acesso físico
durante o replay. A fonte dentro do ZIP registra o estado anterior ao replay;
os companions acima registram o resultado posterior, sem alterar o ZIP.
