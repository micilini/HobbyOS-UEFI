# C13: mapa descritivo de proximidade

Estado: **PASS_TOTAL_EXECUTOR_C13**, com campanha QEMU, produção e reprodução
do pacote concluídas. Ver [fechamento e evidências](c13-executor-closure.md).
C13 não altera a política do
PMM nem a colocação de tarefas. Ver [integração](numa-integration.md) e
[referências Linux consultadas](numa-linux-reference.md).

## Construção e publicação

`numa_plan.c` interpreta bytes de tabelas sem casts desalinhados. Recebe a
população admitida da MADT, o APIC de cada slot, a enumeração imutável da RAM
elegível do PMM e um alocador explícito. Não consulta nem altera listas de
páginas livres. Todos os cálculos de tamanho precedem a alocação e a indexação.

`numa_topology_prepare_boot` roda após a preparação dos slots SMP e a coleta
CPUID do BSP, antes de iniciar os APs. Usa apenas os mapeamentos de firmware
retidos pelo ACPI e confronta cada faixa elegível com os descritores EFI
convencionais. A contagem final deve coincidir com `pmm_get_reachability`.
Após a barreira SMP e a publicação da topologia CPUID, confere novamente a
população online e publica com release/acquire, antes de iniciar o runtime.
Não há hotplug nem escritores após a publicação. Os provedores de entrada
permanecem vivos e imutáveis; não são ponteiros para estruturas automáticas.

O enumerador `pmm_topology_next` lê o bitmap de reservas, que fica imutável
quando o direct map está pronto. O bitmap de alocações pode mudar sem alterar
o mapa de proximidade. A memória elegível inclui páginas já ocupadas por
clientes e exclui reservas, buracos e endereços fora do alcance do PMM.
O máximo de faixas da entrada é limitado pelos 1.024 descritores EFI mais os
cortes de três reservas; uma asserção de compilação protege a representação.

Falhas de entradas obrigatórias continuam recusadas. Uma falha opcional da
SRAT ou de alocação de metadados resulta em um nó de compatibilidade sem
alocação adicional, preservando todas as CPUs e faixas elegíveis. Esse nó não
é inferido do pacote da CPU. Uma SLIT recusada preserva uma SRAT válida.

## Identidades, intervalos e custos

SRAT aceita revisões 1–3, afinidade Local APIC e x2APIC; campos da revisão 1
respeitam a largura original do domínio. Entradas desabilitadas não contribuem
recursos. Entradas desconhecidas com comprimento válido são ignoradas. As
habilitadas não podem duplicar um APIC nem sobrepor envelopes de memória,
inclusive no mesmo domínio. Envelopes são verificados antes de arredondar
para páginas completas. Toda CPU admitida e toda página elegível precisam
ter cobertura, ou a proposta inteira é recusada.

Domínios esparsos de 32 bits tornam-se índices compactos ordenados por ID.
Essa ordenação não significa distância. Nós sem CPU ou sem RAM elegível
continuam representados. A SLIT é lida pelos domínios originais, conserva
distâncias direcionais, exige 10 na diagonal e valores maiores fora dela;
255 significa inalcançável. Sem matriz válida, as consultas retornam 10 para
o mesmo nó e 20 para outros nós. A futura C14 deverá tratar 255 explicitamente.

Limites opcionais: 1 MiB por tabela, 4.096 entradas SRAT e 2 MiB de pico de
metadados. O pico inclui preparação temporária e representação final
simultâneas; a matriz só entra se couber. O tamanho depende da população
observada, não do maior número de domínio. A falta de orçamento para a SLIT
descarta somente a matriz. Não se reduz a população admitida nem a RAM.

## Inventário versão 1

`mem` e `cpu` emitem `[NUMA][SUMMARY]` e um resumo no console. O total por nó
é RAM gerenciável, não RAM instalada ou livre. Em SELFTEST, `cpu topology`
acrescenta o inventário completo. A produção não exporta tabelas brutas e
mantém RX serial desativado.

O fluxo tem `BEGIN`, `LIMITS`, mapa `EFI`, tabelas `APIC/SRAT/SLIT`, registros
`CPU`, `NODE`, `RANGE`, matriz compacta opcional e `END`. Blocos `DATA` contêm
até 64 bytes em hexadecimal com offset explícito. As tabelas exportadas são
os bytes efetivamente retidos pelo firmware mapper; o leitor confere seus
próprios comprimentos e checksums. Ausência de mapeamento utilizável é
distinta de um mapa SRAT aceito. Nenhum resultado de compatibilidade prova
que o firmware físico tinha uma SRAT válida.

Cada linha contém schema, sequência e CRC32 do corpo iniciado por `[NUMA]`,
sem o sufixo `crc=` e sem terminadores. O `END` vincula os registros anteriores
por contagem de corpos e FNV64 com um LF normalizado após cada corpo. O limite
de exportação é 8 MiB desses corpos; delimitadores e CRCs são adicionais.
O SHA-256 externo identifica o arquivo serial bruto, inclusive CR/LF e outras
mensagens. A coleta exige a linha END completa antes de encerrar a VM.

`numa_verify.py` é independente do algoritmo C: reconstrói EFI, MADT, SRAT e
SLIT a partir dos blocos, cruza fronteiras de intervalos, subtrai reservas e
confere a população online. Uma configuração QEMU válida de dois nós que
resulta em compatibilidade é uma falha. O leitor também compara a geometria
solicitada com a linha de comando observada do processo e as tabelas que a
VM realmente publicou.

| Motivo numérico | Significado |
| --- | --- |
| 0 | Aceito |
| 1 | Tabela ausente ou não retida |
| 2–5 | Cabeçalho, revisão, checksum ou entrada inválida |
| 6–8 | APIC duplicado, memória sobreposta ou intervalo inválido |
| 9–10 | Cobertura incompleta de CPU ou memória |
| 11–12 | Orçamento ou alocação de metadados |
| 13 | Entrada obrigatória inconsistente; construção recusada |
| 14 | Mais de uma tabela retida da mesma assinatura |
| 15–16 | Distância inválida ou domínio fora da matriz |

## Validação local

`test-numa-host.py` executa o C real do planner, enumerador PMM, integração
de boot e observador ACPI em normal/UBSan/ASan com detecção de leaks. Inclui
recusas de tabelas truncadas, conflitos, overflow, falhas de alocação, perda
de entrada obrigatória, 2.048 slots simulados e 512 domínios. Controles com
mutações compiladas devem falhar por asserções. CPUs simuladas não provam
execução simultânea de hardware.

`test-numa-qemu.py` usa somente HMP e um processo por vez. Os perfis explícitos
são ausência de SRAT (1 CPU/512 MiB), um nó (2 CPUs/1 GiB), dois nós com RAM
desigual (4 CPUs/2 GiB) e dois nós com distâncias 21/37. O binário SELFTEST
usa recepção opt-in. Cada execução final preserva imagem de entrada, hash do
ELF, fontes, firmware, argumentos vivos, serial/debugcon/trace, encerramento
e cópia comprimida sem perda do disco após a execução.

As capturas exploratórias anteriores à correção da recusa obrigatória têm
identidade própria. A primeira tentativa de lançamento foi recusada pela
permissão do arquivo de lock; a primeira análise do caso sem SRAT recusou um
intervalo vazio incorretamente. Ambos os resultados estão preservados.
Os discos finais dessas três capturas exploratórias não foram retidos e elas
não substituem a campanha final. Nenhum acesso físico faz parte de C13.
