# Quanto demora para uma tecla aparecer no HobbyOS?

**A seleção do TASKMAN esperava pela próxima coleta de CPU e memória.**
Com a coleta a cada 50 ms, quem apertava uma seta logo depois da atualização
podia esperar quase o período inteiro. Agora a tecla acorda o monitor.
Ele mostra a seleção usando a última amostra e mantém o horário da seguinte.
Dentro da mesma página, preserva as linhas de tarefas que continuam iguais.
Na troca de página ou mudança de tamanho, refaz a região necessária.

## 1. O que mudou ao navegar

Em QEMU/KVM com 4 CPUs, 1 GiB, teclado USB e carga de alocações, enviamos
100 setas em cada sessão. A medição começa no roteamento da tecla já
traduzida e termina quando o comando trata a mudança. Com o monitor aberto,
inclui o término do desenho. **O p99 é o tempo dentro do qual 99 das 100
setas terminaram.** Cada linha descreve uma execução independente.

| Sessão | Mediana | p99 | Pior | CPU do monitor | Trabalho de fundo por segundo |
| --- | ---: | ---: | ---: | ---: | ---: |
| Antes, terminal | 0,084 ms | 0,277 ms | 0,482 ms | — | 945,46 |
| Antes, monitor | 25,779 ms | 50,740 ms | 50,907 ms | 97,50 ms | 897,93 |
| Depois, terminal A | 0,059 ms | 0,232 ms | 0,256 ms | — | 972,22 |
| Depois, monitor A | 0,261 ms | 0,428 ms | 0,431 ms | 91,67 ms | 974,09 |
| Depois, terminal B | 0,088 ms | 0,350 ms | 0,362 ms | — | 814,82 |
| Depois, monitor B | 0,345 ms | 0,493 ms | 0,505 ms | 126,42 ms | 916,22 |

1. **O resultado que se repetiu** foi a resposta às setas no monitor. O p99
   caiu mais de cem vezes nas duas sessões. A referência foi o laboratório
   da etapa 12, em `c987b82`. A e B usaram o mesmo kernel e carregador de
   laboratório, conferidos byte a byte, em imagens FAT identificadas à parte.
2. **O custo variou.** A CPU do monitor aumentou 29,7% em B. O p99 da coleta
   foi de 54,5 para 63,0 e 67,6 µs. O pior quadro periódico levou 16,44 ms
   antes, 9,77 ms em A e 18,17 ms em B. O maior intervalo entre sinais de
   progresso de fundo com o monitor aberto foi de 14,00, 2,61 e 11,00 ms.
   Com o terminal em B, o p99 e a vazão pioraram. Parte das compilações de
   teste coincidiu com a sessão fechada B. A variação entre partidas impede
   atribuir esses custos exclusivamente ao redesenho.
3. **A memória ficou estável.** As três sessões abertas usaram 127.540 bytes
   de heap para o monitor. Foram 264, 265 e 266 coletas, sem períodos perdidos
   ou novas alocações depois do aquecimento. Cada sessão nova teve ainda
   100 apresentações de seleção. Essas apresentações preservam os pontos
   usados para calcular o uso de CPU e a variação de memória.
4. **A prova visual** comparou o desenho completo e o incremental em 126
   quadros por perfil, incluindo mudança de página, rolagem, tamanho e falhas.
   As 31.375 células e os 251.000 pixels de cada quadro coincidiram. Em 109
   atualizações incrementais, 11.566 apresentações de linhas foram poupadas.

## 2. Da origem da tecla à escrita no vídeo

Também medimos o caminho anterior ao roteamento. Para USB registramos a
primeira notificação pendente do atendimento, por interrupção ou consulta
periódica. Um atendimento pode consumir várias conclusões do controlador.
A marca identifica a notificação associada ao atendimento. Não determina
qual transferência física gerou a interrupção. Para PS/2 usamos a entrada
do tratador. Uma repetição USB começa na verificação do temporizador.

O registro completo acompanha o trabalho adiado quando aplicável, tradução,
entrada nas duas filas, tentativa de despertar, retirada pela tarefa certa,
desenho e fim do lote de escritas no framebuffer após `sfence`. A luz do
pixel e o tempo entre apertar a tecla física e o início do tratamento
exigem medição externa. Os números a seguir têm um ponto inicial diferente
dos tempos de navegação da seção 1. Com menos de 100 amostras por linha,
o p99 pelo posto superior coincide com o pior caso.

| Ensaio completo | Eventos | Mediana | p99 e máximo |
| --- | ---: | ---: | ---: |
| Letras no terminal, USB | 48 | 147,715 µs | 281,935 µs |
| Letras no terminal, PS/2 | 48 | 100,415 µs | 366,747 µs |
| USB só por consulta periódica | 48 | 132,358 µs | 278,564 µs |
| USB durante manutenção de memória | 48 | 186,353 µs | 387,037 µs |
| Setas no TASKMAN, USB | 48 | 347,325 µs | 658,292 µs |
| Repetições USB após o primeiro toque | 12 | 51,778 µs | 63,764 µs |
| Repetições PS/2 após o primeiro toque | 11 | 111,576 µs | 176,865 µs |

1. **Um exemplo individual.** Na seta 40, a mais demorada, foram 38,2 µs
   até o trabalho adiado, 156,4 µs do fim do primeiro pedido de despertar
   à retirada da fila, 195,8 µs na segunda espera e 241,7 µs do início do
   desenho ao vídeo. O restante inclui tradução, roteamento e publicação
   nas filas. Medianas de partes diferentes não devem ser somadas.
2. **Controle do teclado.** Seguramos uma tecla USB por pelo menos 850 ms.
   A primeira repetição chegou após 500,517 ms e as seguintes ficaram entre
   29,94 e 30,92 ms. No PS/2, injetamos 12 pressões do mesmo código antes de
   soltar, com intervalos de pelo menos 35 ms. Os toques iniciais duraram
   227,193 e 104,001 µs. Uma seta estendida produz quatro relatórios por
   ciclo de pressionar e soltar neste teclado emulado. Uma letra produz dois.
   Somadas a soltura que abre a janela e a pressão que a fecha, as contagens
   exigidas são 194 e 98. São 48 ações em cada cenário.
3. **Quanto custa medir.** No USB do terminal, o p99 com as duas extremidades
   marcadas foi 337,410 µs. Com marcas internas foi 258,486 µs. Acrescentar
   os intervalos de interrupção, travas, TLB e cache levou a 281,935 µs,
   diferença de +23,449 µs sobre as marcas internas. No monitor, de 631,782
   para 658,292 µs, diferença de +26,510 µs. O controle de terminal incluiu
   uma consulta periódica em 48 eventos. Cada nível usou uma partida.
   A diferença inclui ruído do hospedeiro e variação de caminho. A série
   completa fez 128 pares de leituras de calibração por partida. As medianas
   da distância entre marcas ficaram entre 62 e 125 ns.
4. **Integridade.** Dez partidas válidas somaram 409 eventos, incluindo os
   três controles de instrumentação e os dois toques iniciais. Não houve
   perda nem duplicação. Os controles de extremidades omitem as marcas
   intermediárias. Em cada perfil completo foram verificados os números de
   sequência, destinatários e gerações, tempos das duas filas, escritas de
   caracteres pela tarefa esperada e entrega final. O leitor rejeitou 415
   alterações deliberadas.

## 3. Quanto tempo as interrupções ficaram desabilitadas?

**A referência de 50 µs da C16 foi excedida.** Nas sete janelas completas,
615 dos 277.095 intervalos medidos atingiram ou ultrapassaram 50 µs.
O número diz respeito ao tempo com interrupções desabilitadas dentro dos
trechos instrumentados, sem o prólogo e o retorno completos da arquitetura.
Uma tecla percorre várias etapas e tem uma duração própria.

| Cenário | Intervalos | Mediana | p99 | Máximo | ≥ 50 µs | Eventos que coincidiram com intervalo longo¹ |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| USB | 24.244 | 2,167 µs | 30,830 µs | 505,196 µs | 105 | 36 de 48 |
| PS/2 | 22.991 | 4,888 µs | 30,339 µs | 982,566 µs | 61 | 32 de 48 |
| Consulta USB | 23.957 | 2,046 µs | 35,293 µs | 342,735 µs | 80 | 4 de 48 |
| Manutenção | 151.755 | 0,177 µs | 21,363 µs | 2.681,166 µs | 118 | 39 de 48 |
| Tecla mantida, USB | 11.777 | 5,057 µs | 25,806 µs | 345,004 µs | 13 | 1 de 13 |
| Tecla mantida, PS/2 | 7.579 | 2,203 µs | 29,435 µs | 327,514 µs | 26 | 8 de 12 |
| TASKMAN | 34.792 | 1,563 µs | 39,065 µs | 830,470 µs | 212 | 46 de 48 |

¹ Conta a tecla uma vez se qualquer parte do seu atendimento coincidiu com
um intervalo longo em alguma CPU. O limite vale para o intervalo inteiro.
A sobreposição pode ser menor. A coincidência sozinha não comprova bloqueio.

1. **A pausa mais longa veio antes da primeira letra.** A CPU 2 passou
   2,681 ms com interrupções desabilitadas no ensaio de manutenção.
   Nesse intervalo manteve a trava da serial por 2,680 ms. A primeira tecla
   começou cerca de 246 ms depois do início da pausa. A serial merece uma
   medição própria no i9. Aumentar os limites ou omitir a emissão de diagnóstico
   esconderia o custo.
2. **Memória entre CPUs.** Executamos 507 ciclos sobre uma página de teste.
   A janela inteira registrou 508 pedidos de invalidação de traduções de
   endereço (TLB) e 507 de manutenção de cache. Foram confirmados 1.524 e
   1.521 atendimentos remotos, respectivamente. Duas letras coincidiram com
   pedidos de TLB e três com pedidos de cache. A maior coincidência foi de
   16,895 e 103,672 µs. Não somamos períodos que se sobrepõem.
3. **Travas.** Durante a manutenção, a espera para adquirir uma trava teve
   mediana de 82 ns, p99 de 1,030 µs e máximo de 16,028 µs em 84.151 aquisições.
   O tempo segurando uma trava teve mediana de 407 ns e p99 de 7,357 µs.
   As 589 tentativas sem sucesso têm contagem separada. Há registros
   individuais para intervalos a partir de 8.192 ns e para todas as operações
   remotas. Os intervalos menores entram na distribuição por nanossegundo.

## 4. O sistema continua limpando o que terminou?

Sim, nas duas condições medidas. O laboratório fixou o teclado e o terminal
na CPU 0. A CPU 1 recebeu a manutenção, as tarefas curtas e a coleta de tarefas
encerradas. Em cada partida houve 12 rajadas com 48 tarefas curtas no total,
288 temporizadores entregues uma vez e 12 comandos `diag` completos pelo
teclado USB. Todos conseguiram ler a memória. O espaço de trabalho estático
de diagnóstico tinha 656 bytes.

| Observação por partida | Espaço livre junto | Espaço livre alternado |
| --- | ---: | ---: |
| RAM livre no início da carga | 836.009.984 B | 836.009.984 B |
| Heap livre no início da carga | 20.108.848 B | 20.108.848 B |
| Maior bloco livre do heap | 13.402.336 B | 6.701.968 B |
| Maior trecho físico dentro da área de teste | 128 páginas | 1 página |
| Pilhas que usaram alguma página dessa área | 45 | 0 |
| Espera mediana até a tarefa curta começar | 2,821 ms | 2,268 ms |
| Pior espera inicial de uma tarefa curta | 13,193 ms | 12,604 ms |
| Maior número observado de pilhas pendentes | 28 | 28 |
| Tempo após a rajada até recolher as 48 tarefas | 3,187 s | 3,019 s |
| Tempo até recuperar os saldos iniciais | 7,174 s | 7,003 s |

1. **A quantidade de memória livre sozinha engana.** Reservamos uma janela
   de 256 páginas de 4 KiB e liberamos metade, juntas ou alternadas. A pilha
   de 16 KiB precisa de quatro páginas seguidas. Quando os espaços estavam
   alternados, as pilhas foram obtidas fora da janela. Ao final havia 256
   páginas consecutivas livres nela. O tamanho medido vale só para essa
   região física. A medição do heap é independente.
2. **A limpeza avançou durante a carga.** A última rajada já encontrou 28
   tarefas recolhidas. A rotina de produção espera 3 s antes de admitir a
   coleta, examina as pendências a cada 2 s e trata até 16 por lote.
   Registramos nove varreduras por partida, com intervalo mediano observado
   de 2,003 e 2,001 s. O pico de tarefas encerradas chegou a 28. As amostras,
   separadas por pausas solicitadas de 20 ms, captaram até 448 KiB de pilhas
   pendentes. Um pico entre amostras pode ser maior.
3. **A última tarefa também conta.** Depois de liberar os recursos e esperar
   as 48 saídas, a própria tarefa de manutenção terminou. Aguardamos sua
   coleta normal. Conferimos 49 criações e 49 devoluções, os saldos de RAM,
   de heap e de pilhas, a quarentena e a integridade dos alocadores e dos
   temporizadores. A espera inicial vai do primeiro enfileiramento até entrar
   na função da tarefa. Outras retomadas ficam fora dessa estatística.
4. **Limite da conclusão.** O par demonstra que o sistema encontrou memória
   e recuperou os recursos nos dois arranjos. A pequena diferença nos tempos
   não demonstra que fragmentar a memória torne o escalonamento mais rápido.

## 5. Como interpretar e repetir

1. As seções 1 e 4 usam a média dos dois valores centrais para a mediana de
   uma população par. Nas seções 2 e 3, os leitores de eventos e intervalos
   usam o primeiro valor que cobre pelo menos metade das observações.
2. Em `80d9747`, construa cada perfil em uma árvore limpa pelo Makefile raiz.
   A revisão `5a9c4be` mantém todos os arquivos de compilação e corrige somente
   o leitor dos eventos. Cada saída precisa de um diretório novo. A série de
   tempos usa KVM, OVMF, q35, quatro CPUs, 1 GiB de RAM e relógio aceito em
   todas as CPUs. Cada janela temporizada usa uma partida própria.

   ```sh
   make image SELFTEST=1 SELFTEST_AUTORUN=0
   python3 -IB scripts/test-taskman-cost.py --image hobbyos.img --output /tmp/hobby-cost

   make image SELFTEST=1 SELFTEST_AUTORUN=0 INPUT_TIMING=1 LOCK_VALIDATOR=0 IRQ_LATENCY=0
   python3 -IB scripts/test-input-timing.py --image hobbyos.img --output /tmp/hobby-keys
   python3 -IB scripts/test-input-timing.py --replay /tmp/hobby-keys

   make image SELFTEST=1 SELFTEST_AUTORUN=0 BACKGROUND_PROBE=1
   python3 -IB scripts/test-background-probe.py --image hobbyos.img --output /tmp/hobby-bursts
   python3 -IB scripts/test-background-probe.py --replay /tmp/hobby-bursts
   ```

3. As tarefas, os registros de tempo e a página reservada para a prova de
   TLB e cache são de laboratório. Em produção, `make production-image`
   mantém o evento de 16 bytes e a serial só para transmissão. A versão de
   laboratório com marcas de tempo usa um evento de 24 bytes. O mecanismo
   de acordar o monitor e o redesenho parcial também funcionam em produção.
4. Consulte o [registro da etapa 13](VALIDACAO.md) para ver falhas anteriores,
   escopo, revisões, artefatos e reprodução. A validação física continua na
   [etapa 16](ROADMAP.md).
