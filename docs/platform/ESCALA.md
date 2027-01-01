# O que muda quando o HobbyOS ganha CPUs?

William, esta medição separa três questões que ajudam a decidir onde mexer.

1. **Quanto custa a capacidade de crescer?** Há tabelas dimensionadas para
   a capacidade máxima do kernel e há estruturas criadas por CPU ativa.
   É possível pagar pelo espaço das primeiras mesmo com um único núcleo.
2. **O que uma tarefa espera depois de acordar?** A fila e os avisos entre
   CPUs entram nessa conta. No QEMU, o sistema hospedeiro precisa
   dar tempo de execução à CPU virtual.
3. **De onde veio a memória?** Podemos conferir se a página saiu do nó
   que a política escolheu. A diferença física entre núcleos P e E e o
   custo real da memória remota exigem equipamento adequado.

## 1. A mesma quantidade de trabalho

Em cada partida, o programa varre os mesmos 3 MiB, confere os dados, publica
768 resultados sob a mesma trava e pede 96 pausas de 1 ms. As tarefas começam
bloqueadas, são liberadas em ordem e têm CPUs fixas. A quantidade de tarefas
muda o quanto essas pausas podem se sobrepor. Uma execução por configuração
ajuda a localizar custos e limita as conclusões sobre desempenho.

A medição começa antes de liberar a primeira tarefa e termina quando o
coordenador observa a última conclusão. Preparação, leitura das filas e
liberação das pilhas são medidas à parte. Os avisos e trocas de tarefa são
totais do sistema entre dois retratos, incluindo serviços de fundo.
Cada CPU é lida separadamente.

| CPUs | Relógio | Tempo da carga | Disputas em 768 | p99 até adquirir | Avisos enviados | Trocas | RAM usada no boot¹ |
| ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | KVM | 120,96 ms | 0 | 0,53 µs | 0 | 247 | 228,26 MiB |
| 4 | KVM | 49,95 ms | 25 | 1,04 µs | 3 | 251 | 229,02 MiB |
| 24 | HPET | 66,40 ms | 500 | 174,82 µs | 5 | 338 | 234,09 MiB |
| 33 | HPET | 64,19 ms | 509 | 234,18 µs | 7 | 335 | 236,38 MiB |
| 65 | HPET | 774,19 ms | 551 | 21,54 ms | 27 | 503 | 244,49 MiB |
| 129 | HPET | 5.747,64 ms | 475 | 50,49 ms | 71 | 567 | 261,22 MiB |

¹ Quatro tarefas, 1 GiB de RAM. Uso físico informado por `mem` após o boot
da imagem instrumentada e antes de criar as tarefas. O aumento de 32,96 MiB
entre 1 e 129 CPUs inclui todas as diferenças de inicialização.
O p99 indica o tempo que cobriu 99% das aquisições. Na linha de 129 CPUs,
o sistema adquiriu cerca de 1,2 milhão de travas no intervalo observado.
As 768 da carga são uma pequena parte desse total. A duração maior também
dá mais tempo para que os serviços periódicos executem.

O notebook tem 12 CPUs lógicas. As configurações de 33, 65 e 129 usam
3 × 11, 5 × 13 e 3 × 43 núcleos virtuais, respectivamente, com lacunas na
numeração APIC. Há também mudança de relógio. O kernel só aceita o relógio
KVM se as referências das CPUs forem compatíveis. Uma referência acima de
100 µs é recusada. Quando a qualificação falha, a alternativa aqui é o HPET,
que exige leituras do dispositivo virtual. Isso afeta inclusive o custo de
observar uma trava. O período LAPIC ficou em 1 ms em todas as configurações.

| CPUs | Tarefas | RAM | Tempo da carga | Disputas em 768 |
| ---: | ---: | ---: | ---: | ---: |
| 4 | 1 | 1 GiB | 97,11 ms | 0 |
| 4 | 4 | 1 GiB | 49,95 ms | 25 |
| 4 | 24 | 1 GiB | 29,97 ms | 68 |
| 4 | 48 | 1 GiB | 27,93 ms | 134 |
| 24 | 4 | 1 GiB | 66,40 ms | 500 |
| 24 | 24 | 1 GiB | 189,01 ms | 767 |
| 4 | 4 | 512 MiB | 49,02 ms | 1 |
| 4 | 4 | 2 GiB | 46,88 ms | 60 |

Com 4 CPUs, mais tarefas puderam sobrepor as pausas. Com 24 CPUs virtuais
sobre 12 lógicas, houve disputa em 767 das 768 aquisições com 24 tarefas.
Uma candidata a teste futuro é acumular resultados por CPU e juntá-los ao
fim. A série de RAM manteve o conjunto de dados em 3 MiB e não representa
um ensaio de esgotamento.

O tempo até adquirir a trava inclui a chamada e a validação. O trecho
interno termina antes da liberação. Os dois incluem o custo de ler o relógio.
A contagem de disputas vem do validador. O leitor confere as 768 ordens de
entrada, os intervalos entre elas, o resumo de cada tarefa e o resultado
final calculado de forma independente.

## 2. Memória reservada e custo de uma consulta vazia

A área de dados zerados do kernel de produção, a `.bss`, mede 75.714.560
bytes. Dentro dela, os estoques de páginas e objetos ocupam 1.835.264 bytes.
São 896 bytes por posição mais 256 compartilhados. O kernel continua
compilado para 2.048 CPUs. O espaço para as tabelas já está reservado
mesmo quando poucas CPUs estão ligadas. Essa medição do ELF deixa de fora
as alocações feitas durante o boot.

**O custo da consulta depende da pergunta.** Para procurar uma página
no estoque local vazio, o alocador examina oito posições. Para informar
ao vivo o saldo de páginas, examina oito posições e um proprietário por
CPU ativa. Para o heap, lê quatro contadores por CPU e mais quatro globais.
Já um censo completo percorre 16.384 posições de página ou 65.536 de objeto
mesmo com uma única CPU ativa.

| Posições ativas simuladas em C | Busca local vazia | Saldo de páginas ao vivo | Saldo do heap ao vivo |
| ---: | ---: | ---: | ---: |
| 1 | 6,1 ns | 30,8 ns | 7,3 ns |
| 4 | 6,5 ns | 41,2 ns | 11,7 ns |
| 24 | 6,4 ns | 133,1 ns | 33,4 ns |
| 129 | 6,6 ns | 592,9 ns | 140,8 ns |
| 2.048 | 6,9 ns | 10.234,5 ns | 2.157,6 ns |

São medianas de tempo de CPU por operação em lotes, no código C real com
ambiente simulado e uma thread fixa do hospedeiro. Os tamanhos foram percorridos
em ordem crescente e decrescente. O exercício cobre índices, contadores e
trabalho por consulta. Ele não simula a disputa entre 2.048 núcleos reais.

**Decisão para o TASKMAN.** Manter a leitura leve para atualizar o monitor.
Reservar o censo completo para verificar integridade. Se uma máquina maior
mostrar custo relevante de atualização, medir primeiro quanto se ganha
evitando visitas a estoques vazios sem perder a contagem de memória.

## 3. Escolha do nó de memória

O teste de alocação esgota a oferta local e observa de onde veio a próxima
página. O teste de leitura pede áreas específicas. Separar as duas operações
permite distinguir a política do alocador do custo de ler dados já mapeados.

| Nós | Distâncias a partir do nó 0 | Escolha após esgotar o nó 0 |
| ---: | --- | --- |
| 2 | 10, 21 | Nó 1 |
| 2 | 10, 37 | Nó 1 |
| 4 | 10, 21, 37, 50 | Nó 1 |
| 4 | 10, 37, 21, 50 | Nó 2 |

Com dois nós há apenas uma alternativa. **A prova da preferência está nas
duas últimas linhas.** A oferta de páginas foi mantida e as distâncias
para os nós 1 e 2 foram invertidas. A página saiu do nó mais próximo nos
dois sentidos. As distâncias da tabela ACPI são valores relativos. O QEMU
não impõe uma latência física proporcional a esses números.

Quatro tarefas fixas nas respectivas CPUs examinam uma região de 256 KiB
por nó. Cada varredura lê oito bytes de cada uma das 4.096 linhas de cache,
com a mesma ordem e conteúdo. São oito rodadas por combinação. Primeiro há
manutenção de cache e uma medição. Depois vêm duas passagens de aquecimento
e outra medição. O leitor confere a origem, a devolução das páginas, a CPU
antes e depois, os dados e a recuperação dos saldos. A presença de cada
linha no cache físico fica desconhecida.

## 4. Acordar e mudar de CPU

Em uma prova, a tarefa está bloqueada e a CPU de destino está ociosa em
dois retratos sem troca entre eles. Medimos a retomada da tarefa após o
sinal e uma carga curta ou longa, com o vizinho livre ou ocupado. Essa
ociosidade é a observada pelo escalonador. O estado elétrico do núcleo
precisa de outra medição.

Na outra prova, duas tarefas fixas alternam a ocupação das CPUs. A mesma
tarefa, autorizada a usar o par, precisa trocar de CPU oito vezes. O tempo
desde o pedido inclui o auxiliar, que consulta o estado em intervalos de
1 ms. A medição desde a liberação começa quando o destino pode ser usado.
A espera pela recuperação das pilhas fica fora das amostras.

| De → para | Relação no QEMU | Mediana desde o pedido | Mediana desde a liberação | Máximo desde a liberação |
| --- | --- | ---: | ---: | ---: |
| 2 → 3 | Irmãos SMT | 974,50 µs | 7,93 µs | 8,09 µs |
| 3 → 2 | Irmãos SMT | 975,50 µs | 11,82 µs | 16,15 µs |
| 1 → 2 | Núcleos distintos | 974,70 µs | 17,78 µs | 21,40 µs |
| 2 → 1 | Núcleos distintos | 941,27 µs | 17,57 µs | 23,13 µs |

Cada direção teve quatro transferências. Nas 80 retomadas após ociosidade,
os maiores intervalos foram 194,55 µs entre irmãos e 229,10 µs entre
núcleos. Houve avanço do vizinho em todas as 40 janelas com carga concorrente.
Por exemplo, a carga longa na CPU virtual 2 do par de irmãos levou 423 µs
com o vizinho livre e 834 µs com ele ocupado, pelas medianas de cinco
execuções. A disposição virtual e as decisões do escalonador hospedeiro entram
nesses tempos.

As descrições Intel incluíram as folhas 0xB e 0x1F, tipos P/E e tipo
desconhecido. As descrições AMD exercitaram o caminho conservador do
decodificador atual. Esses testes em C verificam como interpretar os dados.
As amostras em QEMU usaram o processador do notebook.

## 5. O que levar ao hardware

1. Registrar a topologia e a identificação de cada CPU no sistema de referência do i9.
   Selecionar pares de irmãos reais, núcleos distintos do mesmo tipo e P/E
   nos dois sentidos. Repetir os pares em condições comparáveis.
2. Separar tempo de retomada, execução da carga e custo da migração.
   Anotar frequência, temperatura, vizinho e atividade da máquina.
   Preservar o instante da liberação e o primeiro trabalho concluído.
3. Em máquina com pelo menos dois nós físicos, controlar onde o código
   executa e de onde vieram as páginas. Inverter a direção. Um único nó
   deixa esta parte pendente.
4. Usar os dados antes de propor alterações de pesos ou frequência do timer.
   O código desta revisão mantém as políticas anteriores.

As comparações consideram a preferência por uma zona de memória permitida,
o compartilhamento de cache, a ociosidade e a capacidade das CPUs.
As medições e o código do HobbyOS são autorais.
