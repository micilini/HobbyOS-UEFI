# Referências Linux para C13–C16

Consulta solicitada por William em 28/12/2026. A revisão usada é a tag
`v6.19-rc5` do repositório oficial `torvalds/linux`, escolhida no roadmap.
Não é uma afirmação de que essa seja a versão mais recente. Os arquivos
consultados, URLs e SHA-256 estão preservados na pasta `linux-reference` da
preparação C13. As recusas HTTP 429 da primeira consulta também estão retidas;
uma consulta posterior conseguiu os três arquivos que faltavam.

| Fase | Código consultado | Aplicação no HobbyOS |
| --- | --- | --- |
| C13 | [SRAT/SLIT](https://github.com/torvalds/linux/blob/v6.19-rc5/drivers/acpi/numa/srat.c), `acpi_map_pxm_to_node`, `slit_valid`, `acpi_parse_slit`; [APIC/x2APIC](https://github.com/torvalds/linux/blob/v6.19-rc5/arch/x86/mm/srat.c) | Separar domínio do firmware, índice do nó, APIC e slot lógico. Descartar uma SLIT inválida sem perder uma SRAT válida. Consultar a matriz pelo domínio original e conservar a direção. |
| C13 | [Intervalos](https://github.com/torvalds/linux/blob/v6.19-rc5/mm/numa_memblks.c), `numa_cleanup_meminfo`; [inicialização x86](https://github.com/torvalds/linux/blob/v6.19-rc5/arch/x86/mm/numa.c), `dummy_numa_init` | Cruzar a descrição de proximidade com a memória já conhecida; manter um nó de compatibilidade quando não houver proposta utilizável. A descrição NUMA não torna páginas livres. |
| C14 | [Alocador](https://github.com/torvalds/linux/blob/v6.19-rc5/mm/page_alloc.c), `find_next_best_node`, `build_zonelists` | Preparar no boot alternativas por distância; distinguir nó existente de nó com memória elegível e preservar progresso quando faltar memória local. Manter o bitmap e a proveniência do PMM como autoridades. |
| C15 | [Escalonador](https://github.com/torvalds/linux/blob/v6.19-rc5/kernel/sched/fair.c), `task_numa_compare`, `task_numa_find_cpu` | Respeitar afinidade e carga antes de mover; evitar oscilação por pequenas diferenças; limitar a procura. No HobbyOS, usar a pista explícita da pilha e os desempates do roadmap, preservando os limites atuais de inspeção e transferência. |
| C16 | Os mesmos caminhos, confrontados com o estado final | Verificar as invariantes com tabelas reais das VMs, pressão, inversão de distâncias, afinidade e regressão de nó único; depois validar o i9. |

## Escolhas próprias e limites

Na preparação C16, os três arquivos SRAT, alocador e escalonador foram
consultados novamente na mesma tag, com respostas HTTP e hashes em
`c16-001-20261229/linux-reference/receipt.json`. A matriz confronta memória
local sem espaço, alternativas por distância, nós com capacidades desiguais,
afinidade e estabilidade de colocação. As rotinas Linux citadas distinguem
memória disponível por nó e respeitam a elegibilidade de destinos. A C16
exercita os contratos próprios já implementados no HobbyOS, incluindo
contagens e respostas por CPU; não acrescenta migração de páginas nem
ponderação P/E.

Na investigação do teste de alocação com 129 CPUs, também foi consultado
[kernel/printk/printk.c](https://github.com/torvalds/linux/blob/v6.19-rc5/kernel/printk/printk.c),
em especial `vprintk_emit`, `defer_console_output` e `vprintk_deferred`.
A referência motivou separar o registro das mensagens de sua transmissão
pela console. O ensaio do HobbyOS usa um escopo explícito de laboratório,
limitado e vinculado à tarefa, com contagem e CRC dos bytes exportados.
Não foi copiado código Linux. A tentativa de baixar uma cópia para retenção
recebeu HTTP 429, preservado em `c16-001-20261229/linux-reference-printk01/`.
A consulta conceitual não fornece crédito de validação do novo caminho.

Para o preparo dos leitores foram consultados os limites de agrupamento em
[asm-generic/tlb.h](https://github.com/torvalds/linux/blob/v6.19-rc5/include/asm-generic/tlb.h)
e [mm/mmu_gather.c](https://github.com/torvalds/linux/blob/v6.19-rc5/mm/mmu_gather.c),
além da espera com sinalização em
[kernel/sched/completion.c](https://github.com/torvalds/linux/blob/v6.19-rc5/kernel/sched/completion.c).
O HobbyOS utiliza o próprio serviço de invalidação para novos mapeamentos
privados. Cada retirada conserva a confirmação individual antes do reúso.
A consulta de [I/O x86](https://github.com/torvalds/linux/blob/v6.19-rc5/arch/x86/include/asm/io.h)
orientou uma experiência com saída por cadeia na porta do QEMU. Esse ensaio
falhou. O caminho selecionado preserva a escrita por byte e agrupa respostas
observadas iguais em registros com identificação explícita de cada CPU.

Os formatos vêm da [ACPI 6.5, SRAT e SLIT](https://uefi.org/sites/default/files/resources/ACPI_Spec_6_5_Aug29.pdf#page=221).
A implementação C13 foi escrita para os contratos e as estruturas existentes
do HobbyOS. O Linux serve de referência conceitual, não de substituto para a
validação do nosso kernel.

O Linux aceita algumas normalizações que não adotamos: C13 recusa qualquer
APIC habilitado duplicado e qualquer sobreposição entre envelopes habilitados
de memória, mesmo quando os domínios coincidem. Uma recusa opcional descarta
toda a proposta SRAT. Cobertura incompleta de uma CPU admitida ou de qualquer
página elegível também exige compatibilidade, sem inventar a proximidade.

O fallback contém todas as CPUs admitidas e exatamente as faixas elegíveis do
PMM, inclusive páginas atualmente ocupadas. Não exige alocação de metadados.
Buracos e reservas continuam excluídos. O total por nó é RAM gerenciável pelo
PMM; não deve ser apresentado como RAM instalada ou como memória livre.

Na C14, pedidos DMA, contíguos, alinhados ou limitados por endereço continuam
globais. Não estamos transplantando zonas, reclaim ou as políticas completas
do alocador Linux. Na C15, não há amostragem de page faults nem migração de
páginas: o HobbyOS ainda não observa o conjunto completo de páginas de cada
tarefa. Núcleos P/E continuam sem ponderação. Ganhos de desempenho exigem
medições próprias; código consultado não fornece evidência de desempenho.
