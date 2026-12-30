# C15 — proximidade de memória na escolha da CPU

William aceitou a C14 e autorizou esta fase na branch `feat/smp-concurrency`.
Aceite da extensão: 2/4. C15 alcançou PASS_TOTAL_EXECUTOR_C15 (3/4 do executor).
Veja [o fechamento e seus limites](c15-executor-closure.md).
Linux do i9, COM e bare metal ficam para C16. Não fazer push.

## Pista e autoridade

Depois da publicação da topologia NUMA e antes de publicar tarefas, o boot
fornece ao escalonador a vista imutável aceita na C13. A criação resolve toda
a região útil da pilha privada em um intervalo físico, fora dos locks do
escalonador. Todas as páginas devem pertencer a um único nó confirmado.
Buraco, mistura de nós, overflow, mapa ausente ou nó único não fornecem pista.
O índice do nó é vinculado à geração da tarefa antes de sua publicação.
Não há consulta de ACPI, alocação ou callback durante a escolha de CPU.

A pilha não representa todo o conjunto de memória acessada pela tarefa.
Não há amostragem de faults, migração de páginas, hotplug ou peso P/E.
A consulta ao Linux `v6.19-rc5`, `kernel/sched/fair.c`, funções
`task_numa_compare` e `task_numa_find_cpu`, orienta o respeito às restrições,
à carga e à estabilidade. Não se transplantam as políticas do Linux.

## Decisões

- Criação: preservar a CPU criadora quando permitida. Entre os destinos
  restantes, só trocar o desempate da primeira opção anterior por uma CPU
  do mesmo nível topológico cuja distância até a memória seja menor.
- Despertar: preservar a última CPU oferecida e os níveis SMT, L2, LLC e
  pacote. Comparar ofertas elegíveis do mesmo nível; sem oferta, manter
  prioridade da última CPU/criador e desempatar apenas alternativas equivalentes.
  A direção da distância é CPU candidata para memória. Distância 255 jamais
  proíbe execução em uma CPU permitida.
- Busca ociosa: há um único destino, a CPU que procura trabalho. Preservar
  a busca, FIFO por classe, orçamento 3N+1 e transferência existentes.
  Uma pista remota não impede progresso nesse destino.
- Balanceamento periódico: também há um único destinatário por oportunidade.
  Preservar carga, ordem dos doadores, diferença mínima de duas unidades,
  intervalos e no máximo uma transferência. Proximidade isolada não dispara
  migração nem desvia trabalho do destinatário que precisa dele.

Sem pista, com geração diferente, empate de distância ou um só nó, a escolha
é a anterior. O limite de inspeções permanece o da população existente;
o desempate não inicia outra busca de filas. Publicação, wake intent, pin,
inbox, ACK, aquisição T/Q/S/R e transferência física continuam responsáveis
pela execução, independentemente da preferência.

## Validação concluída

Testes hospedados usam o escalonador C real, locks e threads. Provedores
controlados fornecem firmware e backing físico, sem alegar execução de guest.
A cobertura inclui direção da distância, duas escolhas de nó, geração obsoleta, empates,
afinidade, CPU indisponível, oferta ocupada, ausência de pista, compatibilidade,
preferência desativada, transferência e progresso remoto. Preservar as suítes
anteriores de placement, lifecycle, wake, pilhas e alocadores afetados.

O perfil SELFTEST pode preparar uma pilha real em uma faixa PMM do nó pedido,
usando o alocador limitado já existente. Não altera o bitmap nem forja a pista.
Mapping, confirmação TLB, ownership, guards e retirement usam os mesmos
caminhos. Uma opção privada permite desativar a preferência ou omitir a pista
para controles; produção não expõe essas opções ou o comando de laboratório.

QEMU local: dois e quatro nós, preferência habilitada/desabilitada, nó único
ou ausência de SRAT e produção. Unir tarefa/geração, backing, decisão e execução
física por slot/APIC; reproduzir a configuração real publicada pelo firmware.
Registrar retornos exatos do dispatcher, hashes, falhas, limites e limpeza.
Imagem e kernel devem usar o mesmo papel; concluir stack-check e produção
pelos targets canônicos. Entrega sob `backups/`, replay em nova extração com
leituras do projeto original recusadas. Estes resultados não medem desempenho
físico NUMA e não substituem a C16.
