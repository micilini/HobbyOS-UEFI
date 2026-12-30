# C13 — PASS TOTAL do executor

Em 28/12/2026, C13 concluiu o escopo local de descoberta SRAT/SLIT e publicação
imutável da topologia NUMA. O ciclo anterior continua aceito em 13/13. Esta
extensão tem **1/4 implementada pelo executor**; aceite do mantenedor é separado.
C14, C15 e C16 permanecem etapas posteriores.

O runtime testado é `6f42772c0ca0dc5f4dcefde1e6c0d9bde9a9c92d`, na branch
`feat/smp-concurrency`. A revisão de ferramentas do pacote é
`8dabf1b72666ea27692e90035a102eb6c5ec2fad`. Commits posteriores de documentação
não representam novos kernels testados. Não houve push ou acesso ao i9/COM.

## Resultado e preservação de contratos

O mapa separa slot lógico, APIC, domínio do firmware e índice do nó. Descreve
CPU, faixas elegíveis do PMM e distâncias direcionais. A descoberta não altera
a política de alocação ou escalonamento. Preserva admissão de CPUs, classes,
quanta, locks, lifetime, clocks e o LAPIC de 1.000 µs. Produção continua TX-only.

Uma SRAT incompleta ou recusada produz um nó de compatibilidade e preserva a
população completa. SLIT inválida mantém a SRAT aceita. Falhas obrigatórias
do PMM/MADT continuam recusadas. Os detalhes, motivos numéricos e limites estão
em [numa-discovery.md](numa-discovery.md). A consulta ao código oficial do Linux
e as escolhas para todas as fases estão em [numa-linux-reference.md](numa-linux-reference.md).

## Validação executada

| Gate | Resultado |
| --- | --- |
| `make deps-check`, `make kernel-check`, `make stack-check`, `make image` | PASS; perfil SELFTEST com RX opt-in |
| Pilha | 200 arquivos; maior frame 2.000 bytes, limite 2.048; maior frame novo NUMA 640 bytes |
| `make production-image` | PASS; 13 comandos de produção, sem comandos de laboratório ou RX |
| C real de NUMA/PMM/boot/ACPI e regressão do alocador | 15 execuções positivas em normal/UBSan/ASan com leaks; oito mutantes compilados recusados |
| Regressão CPUID/topologia existente | Nove positivos e 42 mutantes recusados, incluindo threads hospedadas reais |
| Política de comandos | 33 execuções do registro real em diferentes perfis/sanitizadores |
| Leitor independente | 14 controles: dois positivos e 12 recusas; mutações semânticas têm CRC, sequência e FNV recalculados |
| Pacote | CRC do ZIP e replay em extração nova com o projeto original inacessível |

O planner hospedado inclui 215 verificações, 2.048 slots simulados, 512 domínios,
truncamento, entradas desabilitadas, duplicidade, sobreposição, overflow,
distâncias assimétricas/inacessíveis, orçamento e falhas de alocação. O leitor
do PMM foi exercitado com 15.373 verificações de faixas e imutabilidade das
reservas; a regressão de alocação existente manteve seus 176 casos por modo.

| Boot QEMU/KVM final | CPUs | RAM | Origem / nós | Distâncias |
| --- | ---: | ---: | --- | --- |
| `qemu05-c13-absent` | 1 | 512 MiB | Compatibilidade / 1 | Padrão |
| `qemu06-c13-single` | 2 | 1 GiB | SRAT real da VM / 1 | Padrão, SLIT ausente |
| `qemu07-c13-pair` | 4 | 2 GiB, 768+1.280 MiB | SRAT real da VM / 2 | Padrão, SLIT ausente |
| `qemu08-c13-asymmetric` | 4 | 2 GiB, 768+1.280 MiB | SRAT real da VM / 2 | SLIT 21/37 |
| `qemu09-production-asymmetric` | 4 | 2 GiB | Produção, SRAT / 2 | SLIT 21/37 |
| `qemu10-production-absent` | 1 | 512 MiB | Produção, compatibilidade / 1 | Padrão |

Cada inventário de laboratório foi confrontado com os bytes EFI, MADT, SRAT
e SLIT publicados pela VM e com sua configuração observada. Não houve perda
ou duplicação de CPU/RAM elegível. Na produção, o observador existente
confirmou entrada exata e retorno zero de `mem` e `cpu` nas duas VMs.
Os seis discos completos após boot estão preservados: os cinco payloads
permaneceram iguais; o único arquivo adicional foi `NvVars` do OVMF.

## Entrega reproduzível

Diretório: `backups/c12-i9-12900k/c13-001-20261228/`.

- [ZIP final](../../backups/c12-i9-12900k/c13-001-20261228/delivery02/HobbyOS-C13-evidencias.zip): **37.353.678 bytes**.
- SHA-256: `765f33ee7a95a2b4d7c25a774f5170d41c6443052bafc4dbf3f3377cad843250`.
- [Decisão do executor](../../backups/c12-i9-12900k/c13-001-20261228/delivery02/verification.json).
- [Resultado offline](../../backups/c12-i9-12900k/c13-001-20261228/delivery02/offline-replay.json) e [confinamento](../../backups/c12-i9-12900k/c13-001-20261228/delivery02/confinement.json).

`replay-isolated02` verificou o manifesto, fontes, payloads FAT e os seis boots;
reexecutou 23 casos C normal/UBSan/ASan/LSan, 33 casos de política de comandos
e os 14 controles do leitor. Reinterpretou os registros da suíte CPUID.
Não iniciou novas VMs nem recompilou o kernel. O bloqueio de leitura do
projeto original foi confirmado no pai e num filho, inclusive pelo caminho
`/proc/self/root`. É confinamento de filesystem, sem isolamento de rede ou
namespaces. A reprodução é funcional; não afirma rebuild binário idêntico.

As falhas anteriores estão preservadas: aviso de compilação no primeiro
fixture; permissões dos logs e lock; recusa indevida de intervalo EFI vazio
no primeiro leitor; e tentativa de abrir um caminho absoluto do produtor no
primeiro replay isolado. A correção deste último resolve o arquivo dentro
da extração e continua exigindo o hash original. Uma revisão do runtime
também corrigiu a distinção entre falha obrigatória e fallback opcional,
antes de todos os seis boots finais.

As três VMs exploratórias têm fonte/imagem de entrada preservadas, mas seus
discos após execução não foram retidos pelo coletor inicial; não fornecem
crédito ao fechamento final. Duplicatas grandes de staging foram removidas
com hashes, lock, inspeção de uso e journal, mantendo os ZIPs e a extração
final. Os fontes Linux consultados continuam locais; o pacote inclui URLs e
hashes, e não depende deles para replay.

## Limites e continuação

Esta fase prova descoberta funcional em VMs de até quatro CPUs; os grandes
índices hospedados são simulados. Não prova latência física, ganho de desempenho,
alocação local ou colocação NUMA de tarefas. O GDB da produção impede qualquer
interpretação daqueles boots como medição de tempo. O i9 permanece para C16.

Próxima etapa: **C14**, preferência local no PMM, proveniência e recuperação
sob pressão. Continuar no notebook e preservar os pedidos globais restritos,
DMA/contíguos e os contratos dos caches por CPU.
