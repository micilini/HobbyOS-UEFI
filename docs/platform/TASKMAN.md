# Como ler o TASKMAN V2

William, para investigar uma tarefa, abra `taskman 250` e selecione a linha com
as setas. A tela pede uma atualização a cada 250 ms. O intervalo real pode ser
maior sob carga. Sem argumento, o pedido é de um segundo. A faixa aceita vai de
50 a 2.000 ms. Use `Page Up` e `Page Down` para trocar de página, `Home` e
`End` para ir às extremidades e `Esc` para devolver o teclado ao shell.

A seta acorda o monitor assim que chega à fila. Você pode mudar de seleção
sem esperar os 250 ms. As tarefas que continuam iguais na mesma página
mantêm suas linhas. O monitor usa a última amostra até a coleta seguinte.
Mexer nas setas preserva o intervalo de cálculo de CPU e memória.
Veja as [medições de resposta sob carga](RESPOSTA.md).

## 1. Onde ela está rodando?

```text
CPU 3 | Last 2 | Allowed all 0-3 | Wait none
Last run active | Sample 1ms old | Gen 16
```

Neste exemplo, a tarefa estava na CPU 3 quando o kernel fez a leitura.
O último intervalo concluído foi na CPU 2. Ela pode usar as quatro CPUs.
Os números identificam posições lógicas do HobbyOS. O firmware pode usar
outros números de APIC para os mesmos processadores.

| Campo na tabela | Como interpretar |
| --- | --- |
| `CPU` | Onde estava executando. Um traço indica que estava fora das CPUs. |
| `LCPU` | Onde terminou o último intervalo de execução. Um traço indica que ainda não terminou nenhum. |
| `AFF` | `All` permite todas as CPUs admitidas. Um número fixa a tarefa naquela CPU. `Pin` indica que o número completo está nos detalhes. `Set` indica um conjunto restrito. |
| `KIND` | Papel registrado na criação. `Idle` para a tarefa ociosa, `Sys` para serviço do sistema, `User` para a marca de tarefa do usuário, traço para tarefa sem marca. A coluna substitui o antigo `Root` fixo. Não informa conta, permissões ou anel de execução. |

Na tela compacta, `A`, `P` e `S` abreviam as políticas de afinidade.
Quando aparecer `<>`, use esquerda e direita para consultar as outras CPUs
permitidas. Um `~` dentro de um campo avisa que o valor não coube ali. Os
detalhes da tarefa selecionada mostram os números completos das CPUs.

## 2. Ela está trabalhando ou esperando?

```text
CPU - | Last 2 | Allowed 2,3 | Wait semaphore
Last run 310ms ago | Sample 1ms old | Gen 16
```

Aqui a tarefa saiu da CPU 2 e esperava um semáforo. No instante da amostra,
o último intervalo de execução tinha terminado havia 310 ms. Esse tempo
mede a ausência de execução. A tarefa pode ter passado parte dele na fila
de prontas antes de chegar ao estado observado.

1. `STATE` traz a situação observada. `Wait` distingue semáforo, temporizador,
   fila de entrada, espera genérica e fila de prontas. `waking`, `exiting` e
   `exited` indicam transições ou término. `unknown` significa que o kernel
   carece de dados para afirmar o motivo.
2. `Last run` mostra se havia execução, se ainda faltava o primeiro intervalo
   concluído ou quanto tempo passou desde a última saída. Uma tarefa em laço
   infinito pode consumir CPU sem concluir trabalho útil. O escalonador só
   comprova que ela executou.
3. `TIME+` é o tempo acumulado em CPU. `%CPU` é a fração do intervalo real
   entre leituras que a tarefa executou. Uma tarefa pode estar bloqueada
   agora e ainda mostrar uso de CPU na janela que acabou. Uma tarefa viva
   precisa de duas leituras com o mesmo identificador e a mesma geração.
   Até lá aparece `--`. Um `!` sinaliza uma anomalia de medição.
4. `CLASS` mostra a classe de escalonamento. `Q` mostra a fatia restante e,
   na tela larga, a fatia padrão. `KILL` informa a condição de encerramento.
   Esses dados são lidos novamente em cada atualização válida. A identidade,
   o nome ou a política de afinidade podem continuar iguais por toda a vida
   da tarefa.

## 3. Posso confiar nesta leitura?

1. `Sample` mede a idade da fotografia ao preparar os detalhes. O tempo de
   enviar os últimos pixels à tela vem depois. A idade só se atualiza com
   o redesenho. `Gen` distingue duas vidas de um mesmo identificador e pode
   ser omitido quando a linha precisa de espaço para os tempos e alertas.
2. `CHANGED` sinaliza nova tentativa, mudança entre a contagem e a coleta,
   troca involuntária da seleção ou afinidade que já não pôde ser confirmada.
   A seleção acompanha a identidade completa quando a lista muda de ordem.
3. `STALE` mantém a última fotografia válida se a coleta falhar. A leitura
   recusada não alimenta o histórico de CPU. Sem fotografia anterior, o
   monitor informa que a leitura está indisponível e tenta novamente.
4. `TRUNCATED` avisa que só parte das tarefas foi coletada. `ALLOC FALLBACK`
   indica que o monitor precisou manter a capacidade anterior.

## 4. De onde vem a memória da tarefa?

Abra `taskman 250` e olhe a coluna **LIVE**. Ela mostra os bytes pedidos ao
heap que continuam em uso por conta daquela tarefa. Selecione a tarefa para
ver o que mudou. O exemplo vem do teste de memória em um único monitor aberto.

```text
Fixed 16.9KiB | Live 192KiB | Delta +128KiB | Peak 192KiB
```

1. **Fixed** é a estimativa para manter a tarefa, incluindo a estrutura de
   controle, a pilha reservada e a estimativa de contexto. O campo `MEM~` do
   comando `ps` continua mostrando essa estimativa.
2. **Live** é o consumo adicional atual. A tarefa continua responsável por
   um bloco mesmo ao migrar para outra CPU. Se outra tarefa liberar o bloco,
   o desconto cai na conta de quem o pediu.
3. **Delta** é a diferença entre duas leituras válidas consecutivas da mesma
   tarefa e geração. Um traço indica que falta uma referência. Zero indica
   um saldo estável. Pode ter havido alocações e liberações entre as leituras.
4. **Peak** é o maior consumo adicional simultâneo desde a criação da tarefa.
   Mesmo uma alocação liberada antes da próxima atualização pode elevar o pico.
5. **Interval** é o tempo entre as duas amostras do escalonador. O título
   informa o intervalo pedido. `Sample` mostra a idade da amostra quando os
   detalhes foram compostos. O texto fica na tela até o próximo desenho.

| O que aconteceu | Live | Delta na primeira leitura | Peak |
| --- | ---: | ---: | ---: |
| Começou | 0 B | — | 0 B |
| Pediu 64 KiB | 64 KiB | +64 KiB | 64 KiB |
| Pediu mais 128 KiB | 192 KiB | +128 KiB | 192 KiB |
| Outra tarefa devolveu os 64 KiB | 128 KiB | −64 KiB | 192 KiB |
| Devolveu o restante | 0 B | −128 KiB | 192 KiB |

No segundo quadro de cada patamar, o saldo é zero. Os cálculos usam bytes
inteiros. A tela abrevia valores em unidades binárias, com até uma casa
decimal. Em espaços estreitos, `K`, `M` e `G` abreviam KiB, MiB e GiB.
O painel compacto usa `d` para a diferença e `t` para o intervalo medido.

**O que fica fora da linha individual.** Objetos de serviço compartilhados,
temporizadores, trabalho adiado, memória de interrupções e buffers DMA têm
contas do sistema. As páginas físicas obtidas diretamente também aparecem
na visão global. Se um bloco sobreviver à tarefa, continua no heap até a
liberação. A próxima geração do mesmo identificador começa com a conta limpa.

## 5. Por que a RAM livre pode continuar igual depois de um `free`?

O heap recebe páginas de RAM em lotes e divide o espaço entre pedidos.
Ao liberar um bloco, esse espaço pode atender outro pedido dentro do heap.
A quantidade de páginas entregues ao heap pode permanecer igual.

| Campo | Como ler |
| --- | --- |
| `RAM used` e `Free` | A soma corresponde à RAM reconhecida. A memória livre inclui páginas reutilizáveis nos caches. |
| `Reserved` | Parte da RAM em uso fora da área gerenciada pelo alocador físico. |
| `Cached` e `DMA` | Páginas livres em cache e páginas em uso pelos buffers DMA, respectivamente. Aparecem quando há largura suficiente. |
| `Heap live/reserved` | Bytes pedidos ainda vivos e capacidade total entregue ao heap. A capacidade já faz parte de `RAM used`. |
| `Reap pending` | Custo fixo de estruturas de tarefas encerradas e suas pilhas até a confirmação da retirada. Esse valor já está incluído no uso da máquina. |

Os contadores são lidos em sequência. Uma tarefa, o heap e a RAM podem
mudar entre as leituras. O monitor evita parar o sistema para somar todos
os blocos. `?` indica dado indisponível e `PARTIAL` avisa que falta parte da
leitura. `STALE` conserva a última observação útil. Na tela muito baixa, as
linhas de memória ocupam o lugar do resumo secundário e do nome no rodapé.

**Como repetir no laboratório.** Use `taskmantest live` ou `taskmantest live load`
numa imagem SELFTEST com o teclado disponível. Aguarde os dez quadros e
o aviso serial `LIVE_READY`, depois pressione `Esc`. A imagem de produção
oferece `taskman`. Os resultados e as condições da prova ficam no
[registro de validação](VALIDACAO.md).
