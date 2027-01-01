# Referências e decisões de NUMA para C13–C16

Em 28/12/2026, William pediu uma análise dos critérios de descoberta,
alocação e escalonamento. A preparação privada da C13 identifica o material
de referência externo pela revisão `v6.19-rc5`, URLs e hashes SHA-256.
O registro preserva as recusas HTTP 429 da primeira consulta. Uma nova
tentativa recuperou os três arquivos que faltavam.

| Fase | Questão estudada | Decisão no HobbyOS |
| --- | --- | --- |
| C13 | Como associar SRAT, SLIT, APIC e x2APIC? | Separar domínio do firmware, índice do nó, APIC e posição lógica. Descartar uma SLIT inválida sem perder uma SRAT válida. Consultar a matriz pelo domínio original e preservar a direção da distância. |
| C13 | Que memória pertence a cada nó? | Cruzar as faixas de proximidade com a memória já conhecida. Manter um nó de compatibilidade quando a descrição não for utilizável. Uma tabela NUMA não libera páginas. |
| C14 | O que ocorre quando falta memória local? | Preparar no boot as alternativas por distância. Exigir páginas elegíveis no nó escolhido. Usar o bitmap e a proveniência do PMM para confirmar a alocação. |
| C15 | Quando a proximidade pode mudar o destino de uma tarefa? | Aplicar os critérios de afinidade, carga e estabilidade antes de usar o nó da pilha como desempate. Limitar a busca e preservar o protocolo de transferência. |
| C16 | Como comprovar o conjunto? | Exercitar as tabelas das VMs, a pressão de memória, a inversão de distâncias, a afinidade e a regressão de nó único. Conferir o hardware disponível no i9. |

## Escolhas próprias e limites

Na preparação da C16, as três referências foram consultadas novamente
na mesma revisão para SRAT, alocação e escalonamento. O recibo da
preparação privada registra as respostas HTTP e os hashes. A matriz
verifica falta de memória local, escolha de alternativas por distância,
nós de tamanhos diferentes e estabilidade dos destinos elegíveis. As
contagens e respostas são conferidas por CPU.

A investigação do teste de alocação com 129 CPUs examinou a separação
entre registrar uma mensagem e transmiti-la pelo console. O ensaio do
HobbyOS limita essa separação a uma tarefa de laboratório e confere a
contagem e o CRC dos bytes exportados. A tentativa de guardar uma cópia
da referência sobre transmissão adiada recebeu HTTP 429. A preparação
preserva essa recusa separadamente da validação do código local.

O preparo dos leitores considerou o agrupamento de invalidações de TLB
e a espera com sinalização. O HobbyOS usa seu próprio serviço de
invalidação para novos mapeamentos privados. Cada retirada conserva a
confirmação individual antes do reúso. Uma experiência de E/S por cadeia
na porta do QEMU falhou. O caminho selecionado preserva a escrita por
byte e agrupa respostas observadas iguais em registros que identificam
cada CPU.

Os formatos vêm da [ACPI 6.5, SRAT e SLIT](https://uefi.org/sites/default/files/resources/ACPI_Spec_6_5_Aug29.pdf#page=221).
A implementação da C13 verifica os contratos das estruturas do HobbyOS.
Recusa qualquer APIC habilitado duplicado e qualquer sobreposição entre
faixas de memória habilitadas, mesmo quando os domínios coincidem. Uma
recusa opcional descarta toda a proposta SRAT. A falta de cobertura de
uma CPU admitida ou de uma página elegível também ativa a compatibilidade.

O nó de compatibilidade contém todas as CPUs admitidas e exatamente as
faixas elegíveis do PMM, inclusive páginas ocupadas. Dispensa alocação
de metadados. Buracos e reservas continuam excluídos. O total por nó
mede RAM gerenciável pelo PMM. A RAM instalada e a memória livre têm
contagens distintas.

Na C14, pedidos DMA, contíguos, alinhados ou limitados por endereço
continuam globais. Na C15 o HobbyOS ainda não observa o conjunto completo
de páginas de cada tarefa. A decisão usa a pilha privada, sem amostragem
de faltas de página ou migração de páginas. Núcleos P/E continuam sem
ponderação. Qualquer ganho de desempenho exige medições próprias.
