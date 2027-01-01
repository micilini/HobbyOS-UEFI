# O que o i9 mostrou sobre a plataforma

**Etapa 16 · Bateria reduzida do i9 aprovada em 31/12/2026**

**Situação no i9.** A revisão `af92b05` passou na
[prova conjunta de USB, teclado e TASKMAN](#27-três-entradas-físicas-e-retorno-ao-grub).
A [série reduzida](#29-três-reinícios-automáticos-e-duas-medições-no-i9)
completou três retornos ao GRUB e mediu dois pares de CPUs.
A [partida de produção](#30-produção-com-teclado-local) passou com a
serial só de saída. A série reduzida não permite concluir a comparação
de desempenho entre todos os tipos de par. A prova multinó exige outro
equipamento.

William autorizou a etapa física. A primeira coleta no sistema de referência mostrou dois
pontos que mudaram o candidato. O firmware descreve a mesma região PCI duas
vezes, com limites diferentes. O teclado já passa por um hub, e a controladora
oferece mais portas do que o limite antigo do driver permitia percorrer.
A [integração anterior](INTEGRACAO.md) vale para as imagens identificadas ali.

## 1. Inventário do sistema de referência

| Item | Observação no i9 | Como usar na comparação |
|---|---|---|
| Processador | Core i9-12900K, 24 CPUs lógicas, 16 núcleos físicos | Associar os identificadores APIC aos núcleos e aos irmãos de cada núcleo. Os números de CPU do hospedeiro e os do HobbyOS podem diferir. |
| Placa e firmware | PRIME Z690-A, BIOS 2204 | Confrontar as tabelas ACPI lidas pelo kernel com as cópias brutas preservadas. |
| PCI | 27 funções e duas tabelas MCFG | Conferir se o boot e o comando `pci` descrevem o mesmo conjunto e comparar cada função com o inventário de referência. |
| USB | Uma controladora xHCI em `00:14.0`, com 16 portas lógicas USB 2 e 9 USB 3 | Mapear cada ramo por fabricante, produto e parentesco. Um mesmo conector físico pode servir a dois protocolos. |
| Serial | UART PCI em `06:00.0`, porta de E/S `0x40c0` | Preservar a configuração da placa ao preparar o menu. A porta `0x3f8` usada na máquina virtual pertence ao ensaio virtual. |
| Memória | Um nó visível | Testar memória remota em uma máquina com dois ou mais nós físicos. |

## 2. Por que o PCI mudou

1. A MCFG indica onde acessar a configuração dos dispositivos PCI Express.
   As duas tabelas do i9 têm 60 bytes e indicam o segmento zero a partir
   de `0xc0000000`. Uma cobre os barramentos 0 a 255 e a outra, 0 a 224.
   Para cada barramento em comum, as duas apontam para o mesmo endereço.
2. O código anterior recusava ambas. Reproduzimos essa decisão com os bytes
   reais do firmware. Isso podia deixar a controladora do teclado fora do
   inventário. O hospedeiro reserva a janela inteira de `0xc0000000` até
   `0xcfffffff`.
3. Em `3efe943`, o HobbyOS conserva o intervalo maior quando as entradas
   vieram de tabelas físicas distintas, partilham a mesma origem e a tradução
   é idêntica em todo o prefixo. A tabela menor continua visível no diagnóstico.
   Um conflito verdadeiro ainda impede o uso da janela. A regra independe de
   modelo de placa e ordem das tabelas.
4. O teste em C com os dados da máquina passou nas duas ordens. A janela
   cobre os endereços das 27 funções observadas na coleta de referência. No primeiro boot
   físico, o HobbyOS confirmou as 27 também no comando `pci`.

## 3. O teclado, os hubs e o limite de portas

1. O teclado `0e6a:02c0` e a webcam C920 `046d:0892` estão nas portas 3 e 2
   do hub ASMedia `174c:2074`. No outro ramo, o hub externo `1a86:8095`
   tem o Bluetooth TP-Link UB500 e o Twist de 16 GB nas portas 1 e 2.
   O hospedeiro registrou uma tentativa com erro de protocolo e, depois, a
   retirada e o retorno dos dois acessórios com novos endereços USB.
   A causa elétrica do erro inicial permanece indeterminada.
2. Em `bda1fb2`, a descoberta aceita identificadores de porta raiz de 1 a
   255. O limite de aparelhos simultâneos continua separado, com até 63
   posições por controladora, conforme a capacidade anunciada. Cada hub
   também ocupa uma posição. O driver admite até cinco níveis de hubs,
   até 31 portas em um hub USB 2 e até 15 em um SuperSpeed. Preserva o
   número real da porta mesmo quando o campo de rota precisa ser limitado.
3. Agora a controladora recebe o contexto do hub, incluindo quantidade de
   portas e informações de tradução para aparelhos mais lentos. O diagnóstico
   `usbdiag` do laboratório mostra a porta raiz, o pai, a porta no pai, a
   geração da conexão, fabricante, produto, driver e relatórios de teclado.
   Uma função sem driver pode aparecer ali antes de ter suporte operacional.
4. Em QEMU, duas controladoras, dois teclados e cinco hubs em sequência
   permitem retirar um ramo sem perder o outro. Os ensaios de produção
   e laboratório conferem o caminho até a última porta USB 2 e o retorno
   do teclado. O ensaio de laboratório também compara identificadores com
   descritores capturados no barramento.
5. No i9, a retirada do hub externo com o teclado no ASMedia testa perda
   e retorno de um ramo. Para testar a falha inteira de uma controladora
   e a sobrevivência do teclado em outra, precisamos de uma segunda
   controladora independente. Evitar desligar a única via de entrada.

## 4. O que medir em cada partida

1. **Laboratório.** Usar `cpu` e `pci`. Conferir a COM, o teclado e o diagnóstico
   `diag`. Comparar `usbdiag` antes, durante e depois da retirada do hub.
   Durante `taskmantest live load`, acompanhar a tarefa que passa por
   0, 64, 192, 128 e 0 KiB. Acompanhar também o pico, a tarefa de controle
   e o avanço do trabalho em segundo plano. Após dez quadros, sair com
   `Esc` e confirmar o retorno ao terminal e a liberação das quatro tarefas.
2. **Migração.** Em `cdc50ca`, o laboratório registra temperatura e contadores
   de atividade antes e depois dos grupos de carga e das oito transferências.
   A frequência estimada é a média da CPU quando ativa. Cada leitura informa
   sua validade. Distinguir dados indisponíveis de leituras iguais a zero.
   O formato original das amostras e a política do escalonador continuam
   iguais. A produção não inclui a sonda.
3. **Comparação.** Confirmar os números das CPUs no boot do HobbyOS e usar
   uma CPU observadora fora do par. Digitar `cpu` uma vez antes da sonda em cada partida. Intercalar três blocos com irmãos de
   um núcleo P, dois núcleos P distintos, um P e um E, e dois núcleos E
   distintos. Rodar `taskmantest migration A B` uma vez por partida. Para
   cada par, conferir os dois sentidos, as cargas curtas e longas, a
   latência de despertar, o tempo de migração, a vazão e a condição térmica.
   O leitor `scripts/test-migration-probe.py --serial LOG --pair A B
   --require-environment` exige o canal adicional. Conferir também se as
   leituras estão disponíveis antes de interpretar os tempos.
4. **Produção.** Encerrar com o teclado local, `mem`, `cpu` e `pci`.
   A COM do kernel permanece apenas em transmissão. Combinar cada
   reinício com William e interromper a sequência se uma etapa falhar.

## 5. Nova integração em software · PASS TOTAL no escopo local

1. A revisão `cdc50caf34b0a8dbba16b9542ed964dd2be5ec1a` passou em
   seis construções com 1.615 entradas por árvore, duas verificações
   de pilha e 80 suítes hospedadas, divididas em 34 de plataforma,
   19 de dispositivos e 27 de monitoramento. O resultado anterior
   continua registrado com suas próprias imagens.
2. Foram **111 sessões virtuais válidas**, incluindo três seleções no GRUB
   e nove diagnósticos UEFI. As 12 configurações de escala chegaram a
   129 CPUs, com 3.848 confirmações e 804 recusas de controle. Houve
   quatro configurações NUMA e dois cenários de migração. A prova em C
   incluiu 45 testes de capacidade. Nenhum desses números representa
   um teste multinó físico.
3. A primeira coleta de trabalho de fundo terminou com código 143 durante
   o cenário fragmentado. A causa não foi determinada. Os dados incompletos
   foram preservados, sem crédito. Os dois cenários passaram em nova coleta.
   Também se preservou a partida NUMA adicional `pair-inverted-clock-refusal-1`,
   recusada antes de medir por uma janela de referência HPET de 130.917 ns.
   O mesmo leitor validou a nova tentativa e a recusa original.
4. O TASKMAN acompanhou 0, 64, 192, 128 e 0 KiB sob carga. As quatro tarefas
   de teste terminaram e o contador de liberações pendentes voltou a zero.
   Na prova de custo com o monitor aberto, 99 de 100 eventos chegaram ao
   fim do desenho em até 446.243 ns. Nas dez sessões de rastreamento,
   os 409 eventos conferidos tiveram zero perda e zero duplicação.
5. A referência histórica de 50 µs permaneceu **EXCEEDED** em 766 de
   639.994 intervalos com interrupções desabilitadas. O maior durou
   2.598.457 ns. A retenção de `g_serial_lock` ocorreu dentro dele, antes
   da primeira tecla medida. Esses valores são do QEMU e não estabelecem
   a latência da máquina física.
6. Uma extração nova validou os 55.995 arquivos do manifesto antes e
   depois da releitura. Landlock recusou leituras do projeto original
   no processo principal e no filho. Os dois relatórios coincidiram
   byte a byte. O pacote privado fica em
   `~/.local/state/hobbyos/platform-7d23c02/physical16/requal/phase15.tar.zst`.
   SHA-256 do pacote
   `eddf5edd43b73afcc20dc30414a7886d4def18f3fd8112d5f85b44a7cbbea8c1`.

## 6. Ensaios com KVM e mídia

| Seleção do GRUB | SHA-256 do kernel |
|---|---|
| `laboratory` | `f36f793380644c9ee5792185e620a0113a18a51ce7c1865313dfe71560a63931` |
| `migration` | `bd8b73016491a00b19a997ad5f2234ef0f7c290489ada1d0e3bcf947bd641a84` |
| `production` | `b2d772ddcc2fce3dc4214054027ac89d82e937eab3eea45050704b0c438cd029` |

1. No i9, o QEMU 10.2.1 com KVM iniciou as três seleções do menu
   `8076efeb01b4cb44`. Foram 24 CPUs virtuais e 1.024 MiB por partida.
   A leitura do segmento executável confirmou cada imagem. O teclado USB
   operou com a interface PS/2 desativada. A topologia virtual não representa
   a diferença física entre os núcleos P e E.
2. A comparação textual inicial encontrou três avisos de início presentes
   apenas na captura. A leitura no i9 e a leitura local dos arquivos recebidos
   coincidiram. A comparação final reconstruiu cada aviso a partir de seu
   registro de lançamento e conferiu todos os bytes da captura. O recibo
   KVM tem SHA-256
   `e0acade6b70e65985de137a934209bff51e96271ebdd03fcabd87ddaeca8e41e`.
3. A instalação no SanDisk preservou 57 arquivos, incluindo o perfil da
   UART PCI. Substituiu seis e acrescentou seis. O carregador do GRUB foi
   substituído por último. Não se alterou a tabela de partições ou a ordem
   de boot. O segundo pen drive permaneceu fora da instalação.
4. A remontagem remota foi recusada. William autenticou a leitura direta
   da partição desmontada. Duas leituras coincidiram e o manifesto confirmou
   os 69 arquivos. O setor de boot ficou idêntico ao preservado antes da
   instalação. O `fsck.fat -n` detectou a mesma marca de volume sujo no byte
   65 e retornou 1. Uma cópia descartável com apenas esse byte normalizado
   passou sem alerta. Não houve reparo no dispositivo. SHA-256 da partição
   final `2140a95b93bdf47745a7ad953f8c36cef93441c6ac9083f8d4bf40d2cafda80a`.

## 7. Primeiro boot direto no i9 · Laboratório

1. **Partida pelo SanDisk.** O GRUB identificou o menu e o perfil
   `laboratory` da seção 6. Antes da partida, as três leituras foram
   53, 52 e 52 °C. A UART PCI em `0x40c0` esteve ativa no carregador e
   no kernel. William executou os comandos pelo teclado local. O diagnóstico
   informou modo normal, vídeo e USB disponíveis, PS/2 ausente e RX desligado.
2. **Processador.** O kernel iniciou as 24 CPUs lógicas. O comando `cpu`
   confirmou os 16 núcleos, os grupos de irmãos e a classificação híbrida
   dos 24 processadores lógicos. O relógio TSC nativo passou na reconstrução
   com 96 pontos e 184 trocas. Os 3.187.200.000 Hz são a frequência de
   referência do contador. A frequência de trabalho dos núcleos será medida
   separadamente. Houve um nó de compatibilidade.
3. **PCI.** O boot e o comando apresentaram as mesmas 27 funções, com uma
   janela varrida, zero omissões e zero erros. O primeiro leitor recusou
   o início de algumas linhas do boot porque havia fragmentos de mensagens
   USB antes do marcador PCI. A conferência por posição verificou os 59
   registros completos de cada inventário e contabilizou em separado os
   584 bytes intercalados. Os registros PCI permaneceram inteiros. A captura
   bruta foi preservada.
4. **USB.** A controladora anunciou 16 portas USB 2 e 9 USB 3. Durante a
   partida, a primeira tentativa de endereçar o aparelho na porta 1 do hub
   externo terminou em `CC=4`. O driver desativou a posição 8. Na tentativa
   seguinte, a mesma porta apresentou o UB500 na posição 12. A primeira
   tentativa terminou antes da leitura do identificador. A causa segue em
   investigação.
5. **Retirada e retorno.** Com os dois acessórios no hub, a contagem passou
   de 11 para 8 e voltou a 11. Saíram apenas o hub, o adaptador Bluetooth e o
   Twist. Os oito aparelhos restantes mantiveram sua identidade e o teclado
   na porta 3 do ASMedia continuou entregando relatórios. O hub reapareceu
   com geração 23, antes 1. Uma consulta coincidiu com a enumeração do Twist.
   Preservamos essa saída intercalada e a leitura posterior já estável.
   O leitor estrito recusou a intercalação. Seis raízes atendidas pelo
   caminho de eventos registraram porta e velocidade sem imprimir a etiqueta
   de protocolo. A comparação de três amostras estáveis ficou em
   `MATCH_WITH_GAPS`. O reconhecimento dos acessórios não comprova operação
   de Bluetooth ou de armazenamento.

## 8. Energia e aceite físico pendente

1. **Reinício.** A FADT forneceu porta `0xcf9` e valor `0x06`. A prova
   exige registrar a parada do USB, as outras 23 CPUs paradas e a volta
   efetiva ao GRUB.
2. **Desligamento.** O plano do kernel registrou `s5=incomplete`. A análise
   das tabelas do i9 encontrou o pacote de raiz `\_S5_` com os valores
   7, 0, 0 e 0 e o método de preparação `\_PTS`. O interpretador estático
   recusou a DSDT e sete das 12 SSDT. A primeira recusa da DSDT ocorreu
   na região `DEB0`, cujo endereço depende do nome `DEPM`. O teste em C
   com os dados da placa, em modo normal, UBSan e ASan, confirmou a recusa
   antes de acessar portas, parar dispositivos ou estacionar CPUs. Esse
   teste usa operações simuladas. Ainda precisamos resolver as dependências
   e validar a preparação prevista na [especificação ACPI](https://uefi.org/sites/default/files/resources/ACPI_Spec_6_4_Jan22.pdf#page=504)
   antes de tentar o desligamento físico.
3. A etapa 16 continua aberta. A perda de uma controladora com teclado em
   outra e a comparação de memória local e remota exigem equipamento adicional.

## 9. A perda do teclado na primeira partida

**Resultado da partida de laboratório do menu `8076efeb01b4cb44` — FAIL.**
A captura bruta de 185.000 bytes tem SHA-256
`42b841c9a0fe51fd78b995d3bcbde2b2d3c7c934848f62d38d7e2cbe138645f9`.
O operador confirmou que o teclado deixou de escrever sem tocar nos cabos.

1. O TASKMAN sob carga mostrou 17 quadros e 8.748 trabalhos. A memória
   acompanhou 0, 64, 192, 128 e 0 KiB. As quatro tarefas terminaram,
   sem liberações pendentes. O comando `mem` informou integridade do heap
   e do alocador físico. O total de 17.014.837.248 bytes confere com a
   soma de 16.594.821.120 livres e 420.016.128 usados.
2. O primeiro registro do erro de controle chegou **17,09 s** depois do
   resumo de memória, pelo relógio do coletor. A captura termina sem o
   início da carga de 512 tarefas. A leitura da porta 1 do hub externo
   falhou com código 4. O driver reteve a via de controle compartilhada.
   O teste de presença interpretou cada recusa seguinte como remoção.
   Desativou os filhos do hub externo e depois o teclado e a câmera
   conectados ao ASMedia. O teclado ocupava o slot 4, no hub do slot 2.
3. O teste em C do código anterior reproduziu a sequência inteira sem
   executar `mem`. A injeção do erro em cada um dos três estágios da
   transferência repetiu o defeito nos modos normal, UBSan e ASan.
   Isso explica a remoção indevida. Falta determinar o gatilho da primeira
   falha de comunicação. Um erro anterior ao atribuir endereço durante
   a partida atingiu outra transferência e se recuperou.
4. O hospedeiro registrou erros de protocolo `-71` na mesma porta 1-10 durante
   a manipulação anterior do hub. No retorno ao sistema de referência, os 11 dispositivos
   voltaram com os mesmos descritores, portas e interfaces. Os contadores
   de sobrecorrente estavam zerados nesse boot. Nenhuma dessas leituras
   identifica uma causa elétrica para o erro no HobbyOS.
   Quatro inventários do mesmo boot do hospedeiro, separados por 85 minutos
   entre o primeiro e o último, coincidiram inclusive após os testes KVM.
   O registro de reset em `1-2.2` aos 27,8 segundos é da câmera C920.
   O teclado ocupa `1-2.3` e o hub externo ocupa `1-10`.
5. A correção separa a falha de leitura de uma retirada real. Em caso de
   erro de transação confirmado nessa consulta, bloqueia o controle do
   slot atingido, preserva a página de DMA e permite consultar os outros
   hubs. A consulta fica suspensa até a retirada e nova enumeração desse
   hub. Um prazo vencido sem confirmação continua exigindo isolamento
   da controladora. Uma nova partida física precisa demonstrar a correção
   e a continuidade da entrada. O resultado original permanece registrado.
6. A regressão em `scripts/test-usb-hub-control.py` exercitou 17 cenários
   em cada uma das três compilações, incluindo erro nos três estágios,
   resposta curta, troca de ciclo do anel, falta de memória, retirada real,
   reutilização de slot e conflito com desativação. Foram 51 execuções e
   20 alterações defeituosas recusadas. As interrupções e o hardware são
   simulados nesse teste. No QEMU, a árvore de cinco hubs e o segundo
   teclado passaram na imagem de laboratório local, com 35 controles
   negativos e releitura idêntica. Os novos registros de falha identificam
   a porta, o estágio, a posição inicial, o ciclo do anel e o campo de
   tamanho do evento. A captura antiga não continha esses dados.

## 10. Controle pela COM e nova validação local

1. No primeiro piloto com 512 tarefas, a UART parou de transmitir no
   registro de uma alocação. Uma segunda captura em QEMU mostrou a fila
   de 4 KiB cheia, a porta desativada e as 512 tarefas terminadas.
   O perfil de laboratório passou a guardar e transmitir os registros
   completos de cada lote de até 16 tarefas. A produção conserva a serial
   somente para transmissão.
2. Em quatro CPUs virtuais com três UARTs, a revisão `4d1fd7c` completou
   o ensaio do monitor, a entrada pelo teclado de outro hub e o ciclo de
   reinício. Os 512 pares de alocação e liberação somaram 192.036 bytes
   idênticos nas três portas. O comando `mem` encontrou 16 tarefas
   concluídas na entrada e na saída. A consulta respondeu durante a carga.
   Nenhum lote terminou dentro da consulta. Outra partida verificou a
   migração entre os slots 1 e 2 e a volta ao GRUB.
3. Na integração dessa revisão, uma mensagem do coletor de tarefas
   interrompeu o texto da terceira listagem ACPI, entre o colchete e o
   índice da tabela APIC. O leitor encontrou 26 das 27 linhas e recusou o
   cenário de MCFG duplicada. A captura original foi mantida com SHA-256
   `2f5030c6a6f12fb012271c7c17d547907972a9f5d83924532eef52373c8f40b9`.
   A listagem agora prepara cada linha antes de enviá-la em uma única
   chamada, com um único prefixo hexadecimal tanto no terminal quanto
   na serial. A descoberta de tabelas e a decisão sobre S5 continuam
   inalteradas.
4. A prova de regressão em C recusa uma linha partida mesmo quando os
   fragmentos juntos formam o texto esperado. Os cinco casos de ACPI
   passaram no novo piloto QEMU, incluindo duas MCFG. A integração
   completa e os testes do i9 estão registrados a seguir.

## 11. Nova integração e teste com 24 CPUs virtuais no i9

**O que passou.** A revisão `157023a` passou nos testes locais e no KVM
do i9. O código de identificação das três imagens é `7e120f7b55e27a75`.
O menu começa com `abc525dce2cb873f`. A primeira falha física continua
registrada na seção 9.

1. O ensaio em C injetou o erro 4 na leitura da porta 1 do hub do slot 13.
   Cobriu 255 posições iniciais da fila, dois ciclos e três estágios.
   Foram 1.530 injeções e 510 controles saudáveis por compilação. Os modos
   normal, UBSan e ASan produziram os mesmos resultados em 6.120 execuções.
   O teclado continuou entregando relatórios e a página retida só foi
   liberada após parada e drenagem. A simulação não determina a causa do
   erro inicial no cabo, no hub ou na controladora.
2. As 81 suítes hospedadas e 111 partidas virtuais passaram. A primeira
   coleta do monitor parou em dois testes. Faltavam três arquivos auxiliares
   de carga e o teste de espera encontrava a mesma comparação em dois locais
   depois da inclusão do Esc pela serial. A repetição das 27 suítes usou os
   três arquivos originais conferidos por hash e um seletor específico
   para a espera. A única diferença de código nessa coleta foi o seletor em
   `scripts/test-taskman-deadline.py`. As seis provas positivas passaram
   e os 15 programas com defeitos introduzidos foram recusados.
3. A comparação inicial do pacote recusou a diferença na ferramenta.
   A releitura exige os dois hashes exatos desse teste e igualdade dos
   demais arquivos. O manifesto cobriu 56.763 arquivos. Uma extração nova
   reproduziu os relatórios, com leitura do projeto original bloqueada no
   processo principal e no filho. O SHA-256 de `phase15.tar.zst` é
   `46481bc3a77bf6fe96ad3f24ad2c78d60051a37dad2910bf6214e4715239543b`.
4. No teste extra em QEMU com quatro CPUs, uma seta enviada pelo teclado
   USB durante o terceiro quadro do TASKMAN gerou uma entrada. O Esc
   enviado pela COM gerou outra. O monitor recebeu e consumiu os dois
   eventos sem perdas. Na execução de controle, recebeu apenas o Esc.
   Uma leitura inicial recusou a quebra de linha do GRUB entregue na
   leitura seguinte. A verificação corrigida exige a identificação inteira
   antes da seleção e a quebra imediatamente depois. Os registros brutos
   foram preservados e sete entradas inválidas foram recusadas.
5. No i9, três partidas KVM executaram `mem`, `cpu` e `pci` pelo
   teclado USB virtual. Duas partidas adicionais usaram a COM virtual para
   15 comandos de laboratório e dois de migração. Ambas voltaram ao GRUB
   e passaram na releitura local. A consulta de memória começou e terminou
   com 32 das 512 tarefas concluídas. Não houve avanço de lote dentro
   da consulta. A produção continua com a serial apenas para transmissão.

| Perfil | SHA-256 do kernel |
| --- | --- |
| Laboratório | `da7d963e7b1f563e39a82deca8253fad574484bdd46ea1f5994698ab20eb75ea` |
| Migração | `f57fb258c2294642026bcf29bcd38cf8c00546f46a112c9f1f3863eff509e317` |
| Produção | `6dd2c271cf6a2b7efb0c80155f51d5b0f61f588b000d635d65967b4bc1464c3d` |

## 12. Repetição com espera depois de `mem`

1. **Por que esperar.** Na captura física, a primeira falha do hub apareceu
   17,09 segundos depois do resumo de memória. Nas primeiras sessões virtuais,
   a carga de 512 tarefas começava em menos de um segundo. Para observar
   o mesmo intervalo, o coletor passou a esperar 30 segundos entre a resposta
   completa do primeiro `mem` e o envio do primeiro byte da carga. A coleta
   da serial continua ativa durante a espera. O limite de 90 segundos para
   a próxima solicitação permanece o mesmo.
2. **Ensaio virtual.** Em QEMU com quatro CPUs, o teclado USB enviou uma
   seta com o segundo hub removido, outra no terceiro quadro do TASKMAN e
   uma terceira 22 segundos depois de `mem`. O terminal consumiu as duas
   entradas externas ao monitor. O monitor consumiu uma seta e o Esc da
   COM. Nenhum contador de perda aumentou. As três saídas seriais
   coincidiram. As 512 tarefas terminaram e as 512 pilhas foram liberadas.
   A segunda consulta de memória ocorreu com 32 tarefas concluídas tanto
   na entrada quanto na saída.
3. **Conferência.** A quebra de linha do GRUB chegou na leitura seguinte,
   como no ensaio da seção 11. O leitor original recusou a captura. A
   releitura corrigida aprovou os 15 comandos e recusou 28 controles
   negativos. O verificador do intervalo recusou as três capturas curtas
   anteriores e as três combinações erradas de eventos de teclado na nova
   captura. O horário da tecla vem do comando ao teclado virtual. No i9
   físico os contadores informam a entrega e a rota, sem registrar o
   momento exato do toque.
4. **SanDisk.** A inspeção confirmou os 69 arquivos originais. Após autorização
   de William, foram atualizados os três kernels, o menu e o inicializador
   EFI. Foi acrescentado o marcador do menu `abc525dce2cb873f`. Os 64
   demais arquivos, incluindo `HobbyOS/serial.cfg`, mantiveram o conteúdo.
   A releitura dos 70 arquivos e a desmontagem da partição passaram. O Twist
   e os discos internos ficaram fora da gravação.

## 13. Duas operações USB diferentes no i9

1. **Partida com o novo menu.** O GRUB leu 53, 54 e 53 °C e selecionou
   o laboratório. As 24 CPUs entraram em operação. As 27 funções PCI
   coincidiram entre a partida e a consulta. O primeiro inventário USB
   mostrou 11 dispositivos, incluindo o teclado no slot 4.
2. **Atribuição de endereço.** Nas duas partidas físicas, a primeira
   tentativa na porta 1 do hub externo falhou com código 4 no slot 8.
   O kernel liberou esse slot. Na mesma porta, o serviço de conexão
   detectou o adaptador Bluetooth `2357:0604` no slot 12 antes de o
   terminal ficar pronto. A primeira tentativa terminou antes de ler
   o identificador. Esta recuperação não demonstra funcionamento do
   Bluetooth além da identificação USB.
3. **Consulta ao hub.** A perda anterior do teclado ocorreu em outra
   operação. A consulta `GET_STATUS` ao hub do slot 13 falhou depois
   da reconexão. A repetição do código 4 no endereçamento, antes de
   qualquer comando, não estabelece uma causa comum para os dois erros.
4. **Hipótese a testar.** Em `usb_hub.c`, a sondagem inicial aguarda a
   alimentação das portas. A conexão posterior também espera 100 ms e
   confere a presença novamente antes do reset. Uma hipótese é verificar
   a conexão a cada 25 ms e exigir que permaneça estável durante 100 ms.
   Para verificar a hipótese, comparar partidas registrando tempos,
   estado e mudanças da porta antes e depois do reset. Manter os mesmos
   aparelhos e variar apenas a confirmação de estabilidade. A imagem
   desta bateria conserva a temporização original.

## 14. Interrupção no sexto comando do laboratório

**Resultado da segunda partida física — interrompida em `BUSY`.**
A captura de 194.998 bytes tem SHA-256
`193336e534f411a009eb6284b298959d4c2a16191e46c1c7b2f343686fd7dd77`.

1. A COM concluiu `cpu`, `pci`, `diag`, `usbdiag` e `taskdiag input`.
   Antes de retirar o hub, o teclado estava conectado, com zero eventos
   USB, zero perdas e filas vazias. O operador informou que retirou o
   hub e tocou uma vez na seta esquerda. A captura confirmou a liberação
   dos slots 9, 12 e 7, correspondentes ao Twist, Bluetooth e hub.
2. Após aproximadamente 13 segundos, o kernel recusou o segundo
   `usbdiag` antes do despacho. O número da sessão, a sequência 6,
   o identificador e o CRC da solicitação conferem. A pausa do operador
   durou 633 segundos, dentro do limite de 900. A coleta parou sem
   iniciar o monitor, consultar `mem` nem solicitar reinício.
3. Uma leitura separada dos contadores confirmou a mesma sessão e a
   sequência 6 ainda disponível. Foram 686 bytes recebidos incluindo
   as consultas, cinco comandos concluídos, uma recusa e zero erros,
   descartes ou perdas. O protocolo exige uma sessão sem recusas para
   habilitar o reinício pela COM. Esta partida fica fora da série aceita.
4. **O que significa `BUSY`.** O terminal protege a edição local. Uma
   linha com texto, posição de edição ativa, navegação no histórico,
   outra rota de entrada, pausa ou comando em andamento pode impedir a
   reserva. A resposta não identifica qual condição ocorreu. A captura
   termina antes da segunda leitura dos contadores de teclado.
5. **Controle em QEMU.** Cinco partidas curtas reproduziram a primeira
   retirada do hub. Com a seta esquerda, a direita ou Backspace em linha
   vazia, o sistema aceitou os comandos 6 e 7 e registrou um evento.
   Com a letra `a` ou um espaço, recusou o comando 6 com `BUSY`. A
   releitura das cinco capturas confirmou a diferença. Isso não revela
   a tecla que o i9 recebeu. A origem da recusa física permanece em aberto.
6. **Consulta de diagnóstico após a interrupção.** O terminal aceitou
   `taskdiag input` em uma coleta separada. Desde a leitura inicial, houve
   18 relatórios USB, 10 eventos encaminhados e 10 consumidos, sem repetição
   automática nem perdas. O teclado manteve uma conexão e zero remoções.
   Não há marcação individual de tempo ou tecla nesses contadores. Portanto
   não é possível atribuir os dez eventos ao toque informado nem situar
   todos eles antes da recusa. A coleta permaneceu separada da rodada.
7. Na leitura seguinte apareceram mais 10 eventos de início de tecla e
   13 repetições, todos entregues. William confirmou que também testou
   outras teclas nesse intervalo. Duas consultas em repouso encontraram
   os mesmos contadores. O ensaio não isolou uma seta. Os dados não
   permitem concluir que uma tecla foi duplicada pelo driver.

## 15. Reinício local e conexão com o sistema em funcionamento

1. O comando local `restart` drenou as operações USB, liberou todos os
   buffers do controlador, estacionou os outros 23 processadores e acionou
   o reset ACPI pela porta `0xcf9`. O novo menu foi identificado pela COM.
   Trata-se de recuperação manual, fora dos 13 reinícios da série.
2. A nova partida começou com o hub externo desconectado. O primeiro
   `usbdiag` registrou oito dispositivos, exatamente os oito que permaneceriam
   após a retirada do hub. O teclado continuava no slot 4, na porta 3 do
   ASMedia. O adaptador, o pen drive Twist e o hub eram os três ausentes.
3. Com a conexão física, o kernel identificou o hub de quatro portas
   `1a86:8095` na raiz 10 e o Bluetooth `2357:0604` na porta 1.
   A porta 2 estava vazia na primeira sondagem. O serviço de conexão
   detectou o Twist `346d:5678` nessa porta em seguida. A captura não
   contém erro de endereçamento nessa conexão.
4. O coletor foi interrompido antes da retirada. A primeira leitura de
   oito dispositivos não satisfaz a sequência exigida de 11, 8 e 11 na
   mesma partida. A captura separada de 193.206 bytes tem SHA-256
   `35b36fda0288252ee8846e3b5f25173d67ac0e398432fec312589fcc3aaa5f0d`.

## 16. O hub não voltou na porta 10

**Resultado no i9.** A retirada passou. A volta falhou. A partida da
revisão `157023a` ficou fora da série aceita. Não houve reinício pela COM.

1. O reinício local anterior registrou a parada dos 23 processadores
   auxiliares. Na nova partida o GRUB mediu 54 °C três vezes. O HobbyOS
   iniciou as 24 CPUs e encontrou os 11 dispositivos. Com a retirada do
   hub de quatro portas saíram o hub, o Bluetooth e o Twist. No teclado
   ligado ao outro hub, William tocou a seta esquerda uma vez. A entrada
   registrou dois relatórios USB, um evento consumido e nenhuma perda.
2. Na reconexão à porta 10, a primeira tentativa desativou o slot 12
   antes de registrar o envio de `ADDRESS_DEVICE`. Na segunda, o
   controlador devolveu o código 4 ao atribuir o endereço. A desativação
   do slot 13 foi confirmada. A captura não identifica a causa elétrica
   nem traz um descritor novo do hub nessa tentativa.
3. A série parou antes de abrir o TASKMAN, executar `mem` ou iniciar
   a carga. Uma consulta separada na mesma sessão ainda mostrou oito
   aparelhos. O teclado continuava no slot 4, sem registro de desconexão.
   Não houve outro toque após o erro para demonstrar resposta nessa janela.
   A passagem entre as capturas não tem gravação contínua.
4. A releitura verificou 125 quadros H2, 13 identificadores de solicitação
   e nove comandos concluídos. A serial registrou zero erros, recusas,
   descartes e perdas. As 19 alterações deliberadamente inválidas foram
   recusadas. O registro principal tem 202.840 bytes e SHA-256
   `96123bf38f4ed4422fd14dc796b31f5d3c4b9b953fba15388d2c179ad62b1f2b`.
5. O leitor PCI original recusou duas mensagens entre linhas da consulta.
   Eram a liberação da tarefa de ativação USB e a devolução da pilha. Um
   leitor separado conferiu a posição, os dados e o CRC da devolução.
   Os dois inventários de 59 linhas coincidiram e as 27 funções estavam
   de acordo com o inventário de referência. Essa conferência preserva a recusa original e
   a falha de reconexão. A próxima consulta `pci` deve aguardar a devolução
   confirmada da pilha, mantendo o prazo original do comando.

## 17. O mesmo hub no sistema de referência

**O que ficou demonstrado.** A dificuldade para atribuir o endereço também
ocorreu no sistema de referência. A falha pôde ser observada com o hub vazio e sem qualquer
execução de `mem` do HobbyOS. Continua em aberto qual componente provocou
a falha. O problema anterior de perda do teclado durante a consulta de
estado do hub permanece um caso separado.

1. Na primeira leitura após o retorno ao sistema de referência, a porta 10 já tinha
   falhado na leitura do descritor e no endereçamento. O kernel registrou
   `-71`, tentou reciclar a alimentação da porta e encerrou as tentativas.
   Havia oito aparelhos. Na mesma porta houve também uma conexão completa
   de 11. A falha é intermitente.
2. William retirou os dois acessórios e conectou o hub vazio. A porta 10
   voltou a falhar. Ao passar o mesmo hub vazio à porta 5, o hospedeiro
   reconheceu as quatro entradas na primeira tentativa observada. O
   Bluetooth voltou à primeira e o Twist à segunda. O teclado permaneceu
   em `1-2.3` e o SanDisk em `1-8`. Três leituras com os 11 aparelhos
   coincidiram ao longo de 402,5 segundos, sem nova desconexão no registro
   consultado. Isso não determina se o problema está no conector, no cabo,
   no próprio hub ou na alimentação.
3. No sistema de referência, uma falha de transação no endereçamento
   xHCI pode resultar em `-EPROTO`. O código de erro não distingue
   todas as causas possíveis. O controlador pode receber um pedido para
   desligar e religar a porta. Essa intervenção na alimentação continua
   fora do HobbyOS.
4. O novo comparador fixa a referência na raiz 5 antes dos testes físicos.
   A mudança vale apenas para a árvore do hub removível. Permanecem as
   verificações dos descritores, portas dos filhos, classes, gerações,
   vida dos slots, DMA e progresso do teclado. A medição anterior na
   raiz 10 mantém seu resultado e sua referência. O SHA-256 da nova
   referência é `21f9a5fda5f386790ff8c493028dc9ea1839d123df3d7e5437ee155871b9e5bb`.
5. A coleta confirmou novamente 24 CPUs lógicas, 16 núcleos, um nó NUMA,
   27 funções PCI e os nomes das duas MCFG. Os 24 APIC IDs atuais conferem
   com a MADT da coleta original. Esta leitura não substituiu as tabelas
   brutas anteriores. A prova física de memória remota ainda exige outra
   máquina com dois ou mais nós reais.

## 18. Recuperação limitada na porta raiz

A revisão `af92b05` permite até duas novas tentativas de endereçamento
quando um aparelho é conectado com o sistema em funcionamento. A mesma
regra vale para qualquer porta raiz admitida.

1. Só o erro de transação 4 da solicitação e do slot correspondentes
   permite repetir. O controlador precisa confirmar a desativação do
   slot da mesma geração, antes da publicação do aparelho. Se a resposta
   for incerta ou a desativação falhar, a tentativa para.
2. O driver confere se a conexão continua presente e aguarda 150 ms
   antes de pedir um novo reset da porta. A primeira verificação do
   reset vem 50 ms depois. Filas e sondagens têm limites próprios.
   A perda da conexão interrompe a operação. A próxima conexão recebe
   sua própria contagem de tentativas.
3. Uma leitura atrasada da conexão anterior não pode cancelar a seguinte.
   A interrupção reconhece apenas as mudanças de estado que leu.
   O teste reproduz a troca da conexão e verifica se o trabalho agendado
   para a nova conexão continua válido.
4. Nas compilações normal, UBSan e ASan passaram, por compilação, 980
   casos de enumeração, 320 de contexto do hub, 31 de remoção e
   reconexão, 13 de múltiplos hubs e 17 de controle do hub. O ensaio
   de falha controlada tem entrada e saída de hardware simuladas. Ele
   não garante que um aparelho sem resposta voltará a funcionar.

## 19. Qualificação de software da revisão af92b05

**O que passou.** A integração local e os cinco perfis no KVM do i9.
O identificador de compilação é `2bce6849b3202af5`. O novo menu tem
prefixo `edc8eca13b07cccc`. As seções 21 a 23 registram as partidas físicas
seguintes com essa mesma revisão.

1. **Notebook.** Os seis perfis, as verificações de pilha, os 81 conjuntos
   de testes hospedados e as 111 sessões virtuais passaram. O manifesto
   registrou 56.832 arquivos. Uma extração nova reproduziu os resultados
   e confirmou o bloqueio de leitura do projeto original no processo
   principal e no filho. O SHA-256 de `phase15.tar.zst` é
   `e15ebf3fcd6fc7416c2b58d859140553970405706ab54ca47bda008cc8a4ea66`.
2. **TASKMAN.** Produção e laboratório completaram 17 quadros cada e
   recusaram 46 variações inválidas por perfil. A verificação de memória
   em repouso, sob carga e com pouca RAM completou dez quadros por
   cenário. O ensaio de renovação concluiu 10.000 de 10.000 ciclos,
   625 mudanças de geração e 48 quadros completos. Encerrada a carga,
   o verificador de entrada registrou filas vazias e nenhuma tecla
   fantasma. O tempo máximo da amostra `monitor-full` foi 824.301 ns
   no QEMU. Não há inferência de ganho físico a partir dessa amostra.
3. **Controle do laboratório.** Foram nove sessões virtuais adicionais
   com quatro CPUs e uma décima para testar a espera antes de `pci`.
   A consulta só foi enviada após a confirmação de devolução da pilha
   da tarefa USB. A sessão com espera depois de `mem` observou uma seta
   no TASKMAN e outra 22 segundos após o comando. A carga só começou
   depois de 30 segundos. Produção manteve a serial só para transmissão.
4. **KVM no i9.** Laboratório, migração e produção, com 24 CPUs cada,
   passaram pela seleção GRUB, pelo teclado USB virtual e pela conferência
   dos três canais seriais. O notebook reproduziu os três relatórios
   do i9. O recibo do conjunto tem SHA-256
   `ed859b5b2f2f281888a5b7849fd4880e3748eb4a6b49d22420763a68a4f6a7ce`.
5. **Interrupção preservada.** Na primeira tentativa de comandos H2,
   o canal legado emitiu 113 bytes do firmware virtual e o canal de
   controle ficou vazio. O limite de 300 segundos esgotou sem menu,
   seleção, comando ou registro de entrada no kernel. A etapa seguinte
   foi bloqueada. Não foi identificada a causa da interrupção.
6. **Repetição.** Uma extração nova do mesmo pacote, na mesma partida
   do hospedeiro e com os mesmos limites, passou nos dois perfis H2.
   Foram 15 comandos de laboratório e dois de migração, sem erro, perda,
   descarte ou recusa na serial. Os dois retornos ao GRUB foram
   reproduzidos. Os leitores recusaram 28 e 27 alterações deliberadas,
   respectivamente. O resultado também foi conferido com o decodificador
   integral do projeto no notebook. O registro da primeira tentativa
   permanece separado.

## 20. SanDisk conferido para a nova partida

1. William autorizou as cinco substituições, o novo marcador, a
   releitura e a desmontagem. Também autorizou até 13 reinícios pela
   COM, cada um condicionado à validação da rodada anterior, com parada
   na primeira falha. A autorização não é resultado de teste.
2. Antes da gravação foram conferidos o fabricante, o produto, o número
   de série, a porta, a geometria e o volume FAT do Cruzer Blade. Os 70
   arquivos correspondiam ao inventário da instalação anterior. A simulação
   em uma cópia local também verificou a recuperação dos arquivos originais.
3. Foram atualizados os três kernels, o arquivo de configuração do GRUB
   e o executável EFI do menu. O novo identificador recebeu o nome
   `HobbyOS/menu-edc8eca13b07cccc.id`. Os seis marcadores anteriores e
   a configuração serial PCI em `0x40c0` permaneceram intactos.
4. A verificação e a releitura antes da desmontagem confirmaram os 71
   arquivos e 2.778.624 bytes livres. Só a partição do SanDisk foi
   desmontada. O Twist, o particionamento, os discos internos e a ordem
   permanente de boot ficaram fora da atualização.

## 21. Primeira partida de af92b05 na porta 5

1. **O que funcionou.** A seleção de laboratório pelo GRUB registrou
   53 °C em três leituras. As 24 CPUs ficaram prontas. Os dois inventários
   PCI coincidiram com as 27 funções de referência. Os cinco primeiros comandos
   pela COM foram concluídos. O primeiro inventário USB mostrou 11 aparelhos.
2. **Um erro durante o boot.** O hub já estava ativo na porta raiz 5,
   com quatro entradas e slot 8. A tentativa de atribuir endereço a um
   dispositivo da entrada 1 recebeu o código 4. O controlador confirmou
   a desativação do slot 9. O Twist apareceu na entrada 2. Em seguida,
   a enumeração na entrada 1 do mesmo hub identificou o Bluetooth
   `2357:0604` no slot 12, antes da liberação do terminal.
   A primeira tentativa não chegou a ler a identificação. Só a segunda
   comprova a identidade. O adaptador foi reconhecido, sem driver funcional.
3. **Por que a série parou.** O leitor no notebook atribuía todo erro de
   comando ao endereçamento de uma porta raiz. O registro acima pertence
   a um filho do hub. A preparação parou antes da retirada do cabo e sem
   reinício pela COM. A captura preservada tem 194.800 bytes e SHA-256
   `c60ade5b8a6bd3f126176b2ada8efc033b58f8a596a2a3af9b402b618e5808eb`.
4. **Conferência independente.** O novo leitor exige a sequência completa
   de descoberta, erro, desativação do slot e enumeração no mesmo ramo
   antes do terminal. O laboratório também exige que o inventário confirme
   os vínculos. Passaram 61 casos negativos, 72 comparações da regra das
   raízes e dois casos combinados. A verificação de migração conserva o
   erro registrado e só admite essa recuperação comprovada antes da carga.
   A bateria de oito testes e os 24 controles negativos do leitor adaptado
   passaram. Essas verificações usam arquivos e não dão aceite físico.
5. William confirmou a repetição com parada na primeira falha. O comando
   local `restart` encerrou o USB, estacionou os outros 23 processadores e
   acionou o reset ACPI na porta `0xcf9`. O registro de 565 bytes ficou
   separado dos 13 reinícios programados. A revisão, as imagens e o SanDisk
   permaneceram iguais.

## 22. Mensagens de boot intercaladas na COM

1. Na repetição, o GRUB registrou três leituras de 54 °C. As 24 CPUs
   chegaram ao estado pronto e a COM concluiu cinco comandos. A leitura
   inicial mostrou os 11 aparelhos. O leitor do PCI recusou mensagens
   USB no meio do relatório e a conferência USB recusou registros de
   firmware entre partes de uma mesma mensagem. A coleta parou antes de
   solicitar a retirada do hub. Nenhum reinício foi enviado pela COM. O arquivo de 194.798 bytes e as recusas foram preservados.
   SHA-256 da captura
   `ef297656626ff1a9152daa3b57bacc35cf99dd2f6b59429e76a3dc325c928919`.
2. **Como conferir os registros.** Cada linha PCI saiu inteira. Já o
   diagnóstico USB enviou o texto e os números em chamadas distintas.
   Das 59 linhas de PCI no boot, 39 começaram entre partes de mensagens
   USB. Os intervalos com saída USB entre os registros somaram 765 bytes.
   O leitor identificou os limites exatos das 59 linhas e das duas marcas
   de progresso. Conferiu a ordem, o conteúdo e a identidade do controlador.
   Na sequência, as duas tabelas MCFG, as 27 funções e o inventário do
   comando `pci` conferiram com a referência do i9.
3. A conferência marcou 104 intervalos no boot. Incluem os 61 anteriores,
   as tabelas de firmware, as reservas, o plano de energia e o progresso
   até a transição para o terminal. Em ambas as capturas, recolocar cada
   trecho em sua posição reproduziu o original byte por byte. O protocolo
   de comandos e as medições usam a gravação original. O leitor recusou
   192 alterações em cada partida. Os oito testes de comparação passaram
   e cada uma das duas simulações de migração recusou 24 casos inválidos.
4. **O que mudou de uma partida para a outra.** O hub da raiz 5 recebeu
   o slot 3. A tentativa na entrada 1 falhou com código 4. O controlador
   confirmou a liberação do slot 4. O Twist ficou no slot 5, e a nova
   enumeração reconheceu o Bluetooth no slot 12. O número do slot
   atribuído ao teclado também mudou. A identificação deve considerar a
   controladora, a porta raiz, o caminho no hub e a geração da conexão.
5. A falha de endereçamento foi observada durante a inicialização, antes
   de `mem`. Essa observação distingue o erro no boot da perda posterior
   do teclado descrita na seção 9. A verificação dos arquivos não dá
   crédito aos testes de retirada, reconexão, carga e reinício ainda
   pendentes. A COM foi fechada ao interromper a coleta.

## 23. O teclado no i9 após a reconexão e a carga

1. O GRUB registrou 53, 53 e 54 °C. As 24 CPUs estavam prontas e as 27
   funções PCI conferiram. O hub recebeu o slot 6. Na entrada 1 dele,
   o controlador liberou o slot 7 após o código 4. O Bluetooth apareceu
   no slot 12. O Twist estava no slot 8. O teclado permaneceu no slot 4
   da porta 3 do outro hub, conectado à raiz 2.
2. **Retirada e retorno.** O controlador liberou os slots 8 e 12 antes
   do 6. Os relatórios mostraram 11, 8 e 11 aparelhos, com os vínculos
   esperados pelo inventário de referência. Com o hub fora houve dois relatórios USB, um
   evento de tecla e nenhuma repetição ou perda. A reconexão usou os
   slots 13, 14 e 15 para hub, Bluetooth e Twist. A enumeração dessa
   reconexão terminou sem nova falha de endereçamento.
3. **Memória ao vivo.** O TASKMAN completou dez quadros com 6.689
   trabalhos. A memória acompanhou 0, 64, 192, 128 e 0 KiB, dois quadros
   por valor. As quatro tarefas terminaram sem liberação pendente. As
   duas consultas `mem` confirmaram a integridade do alocador físico e
   do heap. No primeiro resumo estavam em uso 421.134.336 bytes. No
   segundo, já com a carga em andamento, eram 421.150.720 bytes.
4. **Carga.** A espera entre o fim da primeira consulta e o primeiro
   byte da carga foi de 30,00077 s. A segunda consulta foi aceita e teve
   o resumo emitido antes do encerramento do trabalho. O contador ficou
   em 16 antes e depois dessa consulta específica. A coleta comprova
   sobreposição com uma carga em andamento. Não comprova avanço dentro
   da consulta. As 512 rodadas terminaram com 32 mudanças de geração,
   512 alocações de pilha e 512 devoluções. Houve zero violações.
5. **Limite da prova de teclado.** Houve 15 comandos concluídos, sem
   erro, recusa, descarte ou perda na COM. O teclado USB manteve uma
   conexão e zero desconexões. Dos dois eventos físicos observados na
   sessão, um entrou com o hub retirado e outro chegou ao terminal depois
   da segunda leitura dos contadores. O monitor só recebeu o Esc da COM.
   Entre o primeiro quadro e a confirmação de Esc transcorreram 6,97 s
   no relógio do notebook. Os contadores não dão o horário de cada tecla.
6. **Resultado interrompido.** O leitor exigia uma seta durante o monitor
   e uma no terminal após a segunda leitura. A ausência de evento físico
   no monitor impediu o primeiro reinício. A releitura reproduziu a recusa
   e os resultados parciais. A gravação de 427.521 bytes tem SHA-256
   `aafb7c462b78e44ca096da340f6a40f4b7e6e5ab7a88795cb59520e42249076a`.
7. William confirmou que o monitor fechou antes de seu primeiro toque.
   A ausência da seta nessa janela é compatível com o relato. O ensaio
   não demonstrou perda da tecla e também não demonstrou sua entrega ao
   monitor. Na repetição, confirmar a presença do operador junto ao
   teclado antes de liberar a abertura automática.

## 24. Identificação da interrupção do controlador

1. O próximo boot registrou 54 °C em três leituras e reconheceu os 11
   aparelhos sem falha de comando xHCI. O leitor parou na conferência
   do vetor de interrupção. A série foi interrompida antes da retirada e
   sem reinício pela COM. A captura tem 194.469 bytes e SHA-256
   `2ed829472ff9fa43b846b109bc7f65474f9d8d6b241ec7ddfaf38c6d6206f143`.
2. Em `pci.c`, o diagnóstico escreve o vetor e o destino em chamadas
   separadas. A linha completa de criação da tarefa 35 apareceu entre
   `apic_id=` e `0`. Os bytes de 115.547 até 115.649, excluído o limite
   superior, identificam essa tarefa. O dono do serviço tinha geração 35.
   Reunir as partes do diagnóstico confirmou o vetor 64 e APIC 0.
   A conferência também reproduziu os bytes originais na mesma ordem.
3. O leitor foi testado nas sete fronteiras de chamada da mensagem e
   nas 35 posições internas que precisam ser recusadas. Passaram 22
   controles positivos e 280 negativos. As três partidas anteriores
   mantiveram seus resultados. No KVM do i9, a tarefa de inicialização
   de dispositivos recebeu o identificador 35 no laboratório e na
   migração, e 34 em produção, que não cria a tarefa de recepção da
   serial. Quatro simulações do caso de produção recusaram 24 alterações.
   Os testes com arquivos não substituem a execução física em produção.

## 25. Retirada na raiz 5 e tentativas na raiz 10

1. O laboratório reconheceu os 11 aparelhos sem erro de endereçamento no
   boot. A retirada desativou os slots 8 e 7 antes do hub no slot 6.
   Restaram oito aparelhos. O teclado do outro hub registrou dois
   relatórios e uma tecla, sem repetição ou perda.
2. A nova conexão chegou pela raiz 10. O campo `port=9` desse diagnóstico
   é o índice que começa em zero. William indicou que provavelmente usou
   outro conector. A coleta registrou três grupos com três tentativas em
   cada um. Em cada grupo apareceram duas repetições após desativação
   confirmada e, no fim, a recusa da enumeração. Nos nove casos o
   endereçamento recebeu o código 4. O controlador confirmou a liberação
   dos slots 12 a 20. Esse trecho não identifica o dispositivo pelo
   descritor nem permite contar quantas vezes o cabo foi movido.
3. A série parou antes de iniciar o TASKMAN ou reiniciar pela COM. A
   captura de 206.530 bytes tem SHA-256
   `23cc94717a2c6fc290085635f0e753837f8aee1210526a7d9b51bf531fe5d8c2`.
4. **Conferência posterior.** Em outra gravação, com a COM apenas em
   escuta, William recolocou o cabo na raiz 5. Foi possível identificar
   o hub, o Bluetooth e o Twist nos slots 26, 27 e 28. O hub e o Twist
   registraram velocidade 1 (Full Speed). A referência e o boot anterior
   mostravam 3 (High Speed). O relato identifica o conector e não
   substitui a repetição nas condições da referência. A gravação não
   foi contínua entre as duas coletas. O segundo arquivo tem SHA-256
   `334d4e3661e0d74cb1c7bcb319df13d91e3952a2a724c4a6ae59b1e09657df75`.

## 26. Por que o TASKMAN fechou antes do Esc

1. **O papel da seta.** Comandos recebidos pela COM podem funcionar mesmo
   quando o teclado USB para. O teste pede um toque com o hub removido,
   outro dentro do TASKMAN e um terceiro no terminal após `mem`. O primeiro
   comprova a independência dos dois ramos USB. O segundo testa a entrega
   à janela ativa. O terceiro testa a devolução do teclado ao terminal.
   A seta esquerda mantém a linha vazia e, na tarefa com uma única CPU
   permitida, não muda a seleção. O Esc da COM é contado à parte.
2. **Retorno ao conector marcado.** As 24 CPUs e as 27 funções PCI
   conferiram. O inventário passou por 11, 8 e 11 aparelhos. O hub voltou
   na raiz 5 com Bluetooth e Twist nos slots 13 e 14. O hub e o Twist
   voltaram a High Speed. O teclado permaneceu no slot 4 da raiz 2.
3. **Parada.** O quinto quadro mostrou 192 KiB tanto no monitor quanto
   na conta da tarefa 41. O controle ficou em zero e a carga completou
   2.811 trabalhos. O monitor desenhou o sexto quadro, mas o teste
   recusou a linha com `LIVE_ABORT frames=5 reason=owner`. Só cinco
   quadros foram validados. A série parou no comando 9, antes do Esc
   remoto, de `mem`, da carga de 512 rodadas e de qualquer reinício
   automático. A gravação de 212.389 bytes em 2.749 leituras tem SHA-256
   `a554e8300a3977f9bca65611fdd27afac3335db48a0104737a83c7da02290946`.
4. **Conferência local posterior.** Na única sessão, `taskmantest stats`
   mostrou duas mudanças de seleção, 14 entradas ignoradas e a tarefa 43
   selecionada ao final. As 36 linhas couberam em uma página, sem falhas
   de desenho. O teste exige a tarefa 41 selecionada antes de comparar
   os bytes. A troca basta para interrompê-lo. Não há medição aprovada
   da memória no sexto quadro. `td input` confirmou 16 entradas entregues
   ao monitor, sem perda nem desconexão. As 118 repetições no contador
   geral incluem o período de digitação posterior. Não é possível
   atribuí-las a uma tecla ou a uma janela específica.
5. **Código da tecla.** William corrigiu a primeira tentativa de diagnóstico.
   Na nova captura, o teclado enviou três eventos HID `0x50` traduzidos
   para esquerda, dois `0x52` para cima e Enter. O diagnóstico foi
   desligado. O aparelho `0e6a:02c0` expõe duas interfaces de teclado.
   A interface 0 ativa recebeu a seta esquerda. Essa gravação separada
   de 586 bytes tem SHA-256
   `49bbb4538d3e5dc88b149ca9842d794f4ae5b94fdfd7ca589282e8a1a4113763`.
   Os códigos da sessão interrompida não foram gravados.
6. **Controle no QEMU.** Com a mesma imagem, um toque em ← após o quinto
   quadro passou em 4 e 24 CPUs. Em 4 CPUs também passaram os dez
   quadros sem tecla e com ← por 1,25 s. O toque longo gerou 25
   repetições e não satisfaz o critério de toque único. Um e dois
   toques em ↓ reproduziram a recusa no sexto quadro. Na primeira
   tentativa com ↓, o leitor fechou ao encontrar a etiqueta de aborto.
   A repetição leu o restante da linha e manteve a recusa. O resultado
   explica como a mudança de seleção afeta o teste, sem identificar a
   origem dos eventos anteriores no i9.
7. **Controle em C.** Com os 59 bytes de configuração salvos na coleta,
   o leitor encontrou as duas interfaces e escolheu a primeira, como
   ocorreu no i9. Ao inverter os blocos no teste, a escolha acompanhou
   a ordem. Os testes normal, UBSan e ASan reproduziram os 586 bytes da
   segunda captura nas três portas seriais simuladas. O conteúdo dos
   relatórios da interface 1 permanece desconhecido.

## 27. Três entradas físicas e retorno ao GRUB

1. **Partida.** O GRUB mediu 54, 54 e 53 °C. O kernel qualificou o
   relógio, preparou as 24 CPUs e identificou as 27 funções PCI. Os
   aparelhos passaram de 11 para 8 e voltaram a 11. Na raiz 5 o hub
   retornou no slot 12, o Bluetooth no 13 e o Twist no 14. Nenhuma
   repetição de endereçamento foi necessária.
2. **Teclado físico.** Foram seis relatórios USB e três eventos de tecla,
   sem repetição, perda ou desconexão. Um evento chegou ao terminal com
   o hub fora. Depois da reconexão, o TASKMAN recebeu um evento USB e
   o Esc enviado pela COM. O terminal recebeu o último evento USB.
   William confirmou o toque 20 segundos depois de `mem`. A pausa medida
   entre o retorno de `mem` e o início da carga foi de 30,0014 s. O
   contador não registra o instante de cada toque nem o código da tecla.
3. **TASKMAN.** A memória da tarefa acompanhou 0, 64, 192, 128 e 0 KiB,
   duas amostras por nível. A tarefa de controle permaneceu em zero.
   A mediana dos nove intervalos foi 750,11 ms, com extremos de 748,55
   e 751,22 ms. O teste completou 6.411 trabalhos e liberou as quatro
   tarefas. O total de liberações pendentes terminou em zero.
4. **Carga e memória.** As duas consultas confirmaram a integridade do
   heap e do alocador físico, com 421.122.048 e 421.138.432 bytes físicos
   em uso. A segunda consulta ocorreu durante a carga. O progresso estava
   em 16 antes e depois dessa consulta. As 512 rodadas terminaram com
   32 mudanças de geração e zero violações. O ensaio não demonstrou
   avanço simultâneo durante a consulta específica.
5. **Primeiro retorno.** A COM concluiu 15 comandos sem erro, descarte,
   recusa ou perda. A releitura conferiu os 427.184 bytes, SHA-256
   `c9bb016699f96fae361bd0f8e7ada87d2f13080611425d1e0a63f4a6587c5662`.
   Após autorização e nova conferência, o kernel parou o USB, estacionou
   23 CPUs e executou o reinício ACPI pela porta `0xcf9`. O leitor
   confirmou o retorno ao mesmo menu antes da próxima seleção.

## 28. O terminal recusou uma solicitação de migração

1. **Limite da primeira série.** A captura da nova partida começa com os
   mesmos 2.163 bytes do retorno anterior ao GRUB. A temperatura foi de
   54, 53 e 53 °C. O comando `cpu` passou. O kernel respondeu `BUSY` a
   `taskmantest migration 4 5`, antes de aceitar o comando ou iniciar
   qualquer medição. A série terminou com um reinício automático. Os
   152.949 bytes têm SHA-256
   `45153c7816751461b262f80c5e9b4792d339f68cd9491621bba2694ed5290cd5`.
2. **O que se sobrepôs.** A resposta de `cpu` e o início da mensagem
   de retirada da tarefa 36 chegaram no mesmo bloco. Essa tarefa ativou
   o USB durante o boot. O registro de retirada da pilha terminou
   160,19 ms depois da resposta, e a confirmação das 24 CPUs terminou
   336,24 ms depois. O leitor permitia enviar o próximo comando após
   10 ms. A recusa chegou 400,21 ms depois da resposta.
3. **Reprodução em C.** A serial pode continuar ocupada transmitindo
   registros depois do fim da resposta. Se um byte do próximo pedido
   chegar nesse intervalo, o editor guarda a condição de ocupado até
   o fim da linha. Um teste com o código do candidato reproduziu a
   recusa e seu CRC mesmo quando restava apenas um byte de registro.
   Depois da liberação, o comando entrou na fila. Uma linha local em
   edição também pode gerar a mesma recusa. A captura física não
   identifica qual condição interna estava ativa.
4. **Correção no leitor do notebook.** Antes do primeiro byte de uma
   migração, o leitor exige a retirada da tarefa de ativação do USB e o
   registro final da pilha com todos os destinos confirmados. A geração
   da pilha e a sequência de retirada de tarefas são independentes.
   O leitor confere os identificadores, os dois CRCs, o total de CPUs,
   as confirmações e a ausência de falhas. Aguarda pelo menos 2,1 s
   sem tráfego após a última leitura, tanto antes da migração quanto
   antes de pedir as estatísticas finais. Os prazos continuam correndo.
   Uma recusa continua encerrando a série.
5. **Controle das condições.** Seis partidas virtuais usaram a imagem
   de migração do SanDisk. Uma usou 4 CPUs e cinco usaram 24. Todas
   completaram a medição, a releitura e o retorno ao menu. A conferência
   final recusou 233 casos inválidos, incluindo transmissões precoces.
   O leitor da retomada recusou mais 16 casos de continuidade inválida
   e 7 casos de reinício local inválido. Os testes preservam o laboratório
   anterior por referência e exigem que todas as medições sejam novas.
6. **Reprodução no notebook.** O utilitário opcional
   [serial_migration_spacing.py](../../scripts/serial_migration_spacing.py)
   guarda a regra para o perfil de migração com diagnóstico de pilhas.
   O coletor deve continuar lendo a COM e chamando `check()` durante a
   espera. Antes de `transmit()`, consultar `can_transmit()` usando o
   relógio monotônico do coletor. Após a releitura H2, `audit()` confere
   os bytes e tempos do primeiro envio de cada comando protegido. Os
   testes sintéticos rodam com
   `python3 -IB scripts/test-serial-migration-spacing.py`. A versão
   guardada no repositório reproduziu os tempos das seis sessões virtuais
   e das duas físicas. O controlador H2 original continua sendo a referência
   para as capturas anteriores.

## 29. Três reinícios automáticos e duas medições no i9

1. **Escopo escolhido por William.** Limitamos a série a três reinícios
   automáticos. O primeiro saiu do laboratório. Após a recusa da seção
   anterior houve uma recuperação manual, registrada à parte. A segunda
   transição automática saiu do teste entre irmãos SMT. Na volta ao GRUB,
   o leitor interrompeu a seleção originalmente prevista antes de enviar
   qualquer byte ao editor. A nova seleção usou o retorno conferido.
   A terceira transição saiu do teste entre um núcleo P e outro E.
   Os três reinícios automáticos voltaram ao menu identificado no SanDisk.
2. **Condições.** A mesma imagem de medição recebeu os comandos pela
   COM. Antes de cada medição, o leitor do kernel estava bloqueado e fora
   da CPU. A CPU 0 permaneceu como observadora. Houve 40 amostras de
   carga e oito transferências por partida, com quatro em cada direção.
   Os dois experimentos usaram a mesma topologia, relógio, período e
   critérios de validação. O leitor aguardou 2,1033 s e 2,1036 s sem
   tráfego antes dos comandos de migração.
3. **Interpretação.** A primeira coluna de tempo inclui o trabalho do
   auxiliar que consulta o estado a cada 1 ms. A segunda mede a retomada
   depois que a CPU de destino fica disponível. A terceira mostra o
   pior caso observado desse segundo intervalo. As CPUs são as do HobbyOS.

| Origem → destino | Relação | Mediana desde o pedido | Mediana desde a liberação | Máximo desde a liberação |
| --- | --- | ---: | ---: | ---: |
| 4 → 5 | Mesmo núcleo P | 994,24 µs | 8,59 µs | 8,96 µs |
| 5 → 4 | Mesmo núcleo P | 954,86 µs | 8,38 µs | 8,61 µs |
| 4 → 16 | P → E | 1.610,53 µs | 16,84 µs | 31,62 µs |
| 16 → 4 | E → P | 358,39 µs | 6,21 µs | 8,46 µs |

4. **Carga.** Nos 40 intervalos com o vizinho ocupado, esse vizinho
   avançou em todos. Na partida P ↔ E, a mesma carga longa com vizinho
   livre levou 428,01 µs na CPU 4 e 889,89 µs na CPU 16, pela mediana
   de cinco amostras. As estimativas de frequência ativa nas janelas
   ficaram entre 3,70 e 4,90 GHz. As leituras do pacote no início e
   no fim das janelas variaram entre 48 e 61 °C. No ensaio SMT ficaram
   entre 48 e 68 °C, com frequência estimada de 4,90 GHz. As leituras
   pontuais não informam o pico de temperatura dentro de cada janela.
5. **Limites.** Uma partida por par permite observar essas diferenças
   no i9. Não estabelece ganho entre versões nem justifica mudar pesos
   do escalonador. A comparação original exigia três partidas por par,
   incluindo P ↔ P entre núcleos diferentes e E ↔ E. Foram coletadas
   duas das doze medições planejadas. A prova de memória fisicamente
   remota continua dependendo de uma máquina com mais de um nó.
6. **Capturas de medição.** As CPUs 4, 5 e 16 correspondem aos APICs
   16, 17 e 64. Os arquivos de 194.180 e 194.182 bytes têm SHA-256
   `1fc93257b5671e5a6fa86572cb44ab4dc585332146b5c6ed0892c5d448504c80`
   e `80495abb33b4fde44be77bcda015e11398c680ac2d5e4368aab9f4c7b05321f5`,
   respectivamente.

## 30. Produção com teclado local

1. **Origem.** O terceiro retorno ao GRUB levou à imagem de produção
   da revisão `af92b05`. O GRUB registrou 56, 54 e 54 °C. A imagem
   informou `rx=0`. A captura não contém receptor de laboratório ativo
   nem tráfego H2. O terminal recebeu os três comandos pelo teclado.
2. **Memória.** `mem` confirmou a integridade do heap e do alocador de
   páginas. Dos 17.014.837.248 bytes físicos administrados, 345.579.520
   estavam em uso e 16.669.257.728 livres.
3. **Processador e dispositivos.** `cpu` confirmou as 24 CPUs lógicas
   em 16 núcleos físicos. As 24 linhas da topologia conferiram com o
   boot. `pci` confirmou as 27 funções de referência, duas descrições MCFG
   e uma janela efetiva, com zero erros e zero omissões. A controladora
   xHCI permaneceu pronta. O teclado funcionou através do hub.
4. **Fechamento.** A COM foi fechada. A captura de produção mede
   162.840 bytes, SHA-256
   `a40a8cf6b0244cd8772005a8e1a2dde790846c0d8798ba05a82275e5ecc41556`.
   Uma segunda execução do verificador conferiu os quatro papéis
   concluídos, os três retornos automáticos e a recuperação manual
   anterior à coleta SMT. O recibo local `serial04/receipt12/summary.json`
   tem SHA-256
   `ecab03b525f343a26ccbf2c84d472b24b25a2f941833284540e5172e554de06f`.
   O resultado `PASS_SHORT_I9` cobre a bateria de três reinícios.
   A comparação completa e a prova física multinó permanecem em aberto.

## 31. Desligamento no i9

1. **Por que a versão anterior desligava.** Depois que a COM foi fechada,
   William viu `s5-unavailable` ao executar `shutdown`. A captura anterior
   já mostrava `s5=incomplete`. Na DSDT de 577.361 bytes dessa PRIME Z690-A,
   a rotina antiga encontrou os tipos 7 e 0 procurando a assinatura de
   `_S5`. O novo leitor precisa também entender a preparação antes de
   escrever na porta `0x1804`. A reprodução encontrou uma dependência de
   `DEB0` em `DEPM` na DSDT e sete SSDTs incompletas entre doze. O método
   `_PTS` chama sete rotinas, incluindo uma que escreve em um campo de
   `DEB0`. Só conhecer os dois números não resolve essa preparação.
2. **Referência da placa.** O kernel hospedeiro `7.0.0-48-generic` informou suporte a
   S0, S3, S4 e S5. O registro de boot indica os estados disponíveis.
   Não houve rastreamento de um desligamento real do hospedeiro. O HobbyOS
   passou a procurar a alternativa `ResetSystem(EfiResetShutdown)` a cada
   boot. A [política de reinício por modelo](REINICIO-X86.md) é independente.
3. **Ensaio virtual no i9.** Com 24 CPUs virtuais, cinco sessões e oito
   partidas passaram na repetição completa e na releitura dos eventos QMP.
   A série cobre ACPI, UEFI e a identificação simulada do Acer TravelMate.
   Uma tentativa anterior parou no firmware da VM Acer. Outra foi recusada
   antes da partida pela comparação do contêiner FAT. A nova verificação
   fixou o hash da imagem e conferiu cada arquivo de boot. Recibo local
   `power05/i9kvm/kvm24c/receipt.json`, SHA-256
   `988df596e1027767f4d3e43b86ddc6e272b2279b5c6a4cba3d209cc789b7432a`.
4. **Mídia.** Após o ensaio do GRUB virtual, os cinco arquivos de produção
   entraram em `HobbyOS/roles/power-02fbb2eb`. A releitura dos 76 arquivos
   confirmou os 71 originais, inclusive o menu. A seleção dessa pasta
   pelo console do GRUB vale para uma partida. A entrada habitual de
   produção continua na revisão anterior. SHA-256 do kernel
   `65b3e876ce97ab9b754575a48d77d55b6ac5f1a7841660640b82f887ee0eb815`
   e do carregador
   `1c8ab6c6651cf245b3585f99997f51e675bfcabb76e93a3c5fbfe0e738a80875`.
5. **Primeira tentativa física com UEFI.** O GRUB confirmou a origem do
   volume e 53, 52 e 53 °C. O kernel `02fbb2eb4cd92e09` recebeu a versão 2
   do protocolo, iniciou 24 CPUs e manteve a recepção serial desativada.
   A COM registrou `reset-system=runtime-map`, `s5=incomplete` e depois
   `request=shutdown stage=refused reason=s5-unavailable online=24 peers=0`.
   A captura encerrou com 144.094 bytes, SHA-256
   `bb93625fca941d21d29105af784b1ca94c00c56766efed2aedd04b14d8c6114b`.
   Ela não registra um reinício. A prova de desligamento falhou.
6. **Mapa do hospedeiro.** A leitura de `/sys/firmware/efi/runtime-map` do novo
   boot trouxe 13 regiões. Cinco são de serviços de boot, tipos 3 e 4.
   O sistema hospedeiro pode marcar essas reservas durante o boot.
   O mapa exportado por ele não equivale necessariamente
   ao mapa original entregue pela UEFI. Isolamos as oito regiões dos tipos
   5, 6 e 11 para testar a geometria. Só a janela PCIe de `0xc0000000` até
   `0xd0000000`, com fim exclusivo, pede 65.536 páginas de 4 KiB. O código
   anterior admitia 49.152, somando todas as regiões. O ensaio com o limite
   anterior reproduziu a recusa e a liberação das 16 tabelas alocadas.
7. **Correção e limites da prova.** A nova montagem usa páginas de 2 MiB
   dentro de uma mesma região de dispositivos com alinhamento adequado.
   As bordas e a memória de código e dados continuam em páginas de 4 KiB.
   O ensaio com tamanhos e atributos do i9 verificou 136 páginas grandes,
   6.388 pequenas e quatro adicionais para a pilha. A tabela de atributos
   e o conteúdo do firmware nesse ensaio eram simulados.
8. **Nova imagem.** Produção `83cd5548c1bf6fbf`, kernel SHA-256
   `4ce70e137050067fc6d306c393826bf109fe2bcf2563b1537b8041020bddc836`.
   O primeiro convidado de 24 CPUs não alcançou o kernel no prazo com o
   OVMF do i9. Com o OVMF do notebook, as cinco sessões no KVM do i9
   passaram na execução e na releitura. Recibo SHA-256
   `7bb8d4edc431b01b2bab623f733a0c90dea4e560b993bf71c452257665bdb779`.
   Com autorização de William, somente o kernel da pasta isolada foi
   substituído. Os 76 arquivos foram conferidos antes da desmontagem.
9. **Resultado físico da revisão `8a98f08`.** O GRUB registrou 54, 53 e
   53 °C e iniciou a pasta isolada. A imagem de produção informou
   `rx=0`, versão 2 do protocolo, 24 de 24 CPUs prontas e 86 descritores.
   O firmware pediu oito regiões de execução, uma de código, uma de dados
   e seis de dispositivos. A COM registrou 6.388 páginas de 4 KiB e 136 de
   2 MiB. O mapa original marcou zero descritores com RP, RO ou XP.
   Essas contagens antecedem os atributos mais específicos da MAT.
10. **Desligou e permaneceu desligado.** A política foi `default` e
    `reset-system=ready`. Como o S5 ainda estava incompleto, `shutdown`
    escolheu `uefi-shutdown`. A xHCI confirmou interrupções mascaradas,
    trabalho drenado, controlador parado, bus master desativado e zero
    buffers DMA. A COM registrou a parada das 23 CPUs auxiliares e a
    chamada final. William confirmou que o computador permaneceu desligado.
    A COM foi fechada. Esse teste confirma o desligamento pela UEFI nessa
    combinação de firmware e placa. O reinício físico da nova revisão e a
    preparação ACPI direta dessa placa não foram comprovados.
11. **Integridade da captura.** A leitura inicial esperava que o último
    registro fosse o fim do arquivo. Após a linha completa de execução,
    dois bytes sem interpretação, `00 f0`, chegaram em leituras separadas.
    A releitura preservou esses bytes e conferiu os 144.699 bytes até o
    fim do registro e a confirmação humana em separado. O arquivo original
    `power06/physical01/console.log` tem 144.701 bytes, SHA-256
    `c23f797a24a764a030b6b9708038587e6a0ecb269e9379b7ab7b2875dc1cf2d5`.

## 32. C17 no i9

**Resultado em 31/12/2026.** Na ASUS PRIME Z690-A com o i9-12900K,
o HobbyOS reiniciou pelo registro ACPI e desligou pela UEFI. William
confirmou o retorno após `restart` e que a máquina permaneceu desligada
após `shutdown`. A preparação do S5 direto por ACPI continua incompleta.

1. **Imagem conferida.** A única troca no SanDisk foi o `kernel.elf` de
   `HobbyOS/roles/power-02fbb2eb`. A releitura conferiu os 76 arquivos.
   As duas partidas usaram as fontes `65b87ac26c6cd789` e o kernel de
   produção de SHA-256
   `e7082107fa034473ee5b309d4bb997eb96776206deafbaf7516b8fc78bd22b30`.
   A COM selecionou a entrada no GRUB. O kernel manteve `rx=0`. William
   digitou os três comandos pelo teclado do i9.
2. **Consulta e reinício.** `acpi power` indicou UEFI pronta, PM1 válido,
   `S5=incomplete`, reset ACPI na porta `0xcf9` e 8042 sem anúncio.
   A consulta voltou ao terminal. Após `restart`, a COM registrou
   `acpi-reset` e identificou outra sessão do GRUB no mesmo volume.
   O mesmo kernel iniciou com 24 das 24 CPUs nas duas partidas.
3. **Desligamento.** O kernel escolheu `uefi-shutdown` diretamente.
   `s5-unavailable` explicava a escolha. A confirmação física veio de
   William após a espera de 15 segundos. O silêncio da COM, por si só,
   não confirma que a máquina desligou.
4. **Parada dos dispositivos e CPUs.** Nas duas operações, a xHCI parou
   com interrupções mascaradas, trabalho drenado, bus master desativado
   e zero buffers DMA. As 23 CPUs auxiliares pararam antes da execução.
5. **Capturas preservadas.** O registro de reinício tem 144.970 bytes e
   SHA-256 `32620f2e941e66a244fa7f57d3cfed1ba3696b20a4ca1fd3e62f4db65e024817`.
   O de desligamento tem 144.701 bytes e SHA-256
   `12e620a691ef77423ac12e121fca3e529e3edc0a89a782a54ea7ece73ab0b8dc`.
   O último byte, `00`, chegou em leitura separada após o registro completo.
   A reprodução do pacote privado `physical17.tgz` em outra pasta conferiu
   os dois registros e a confirmação humana. Os cinco controles que
   alteraram a resposta, a captura ou o recibo foram recusados.

A [mudança posterior nas mensagens](VALIDACAO.md#5-mensagens-do-terminal)
foi testada em software. A pasta de energia do SanDisk recebeu depois
a versão da seção 33.

## 33. Aceite da versão 0.5

**31/12/2026 · PASS nas duas operações físicas.** No Core i9-12900K da
ASUS PRIME Z690-A, o HobbyOS 0.5 reiniciou pela ACPI e desligou pela UEFI.
Esses resultados completam as [seis operações da C17](VALIDACAO.md#9-aceite-de-restart-e-shutdown).

1. **O que foi instalado.** Na pasta `HobbyOS/roles/power-02fbb2eb`,
   apenas `kernel.elf` e `EFI/BOOT/BOOTX64.EFI` mudaram. A releitura
   conferiu os 76 arquivos antes de desmontar o SanDisk. O GRUB manteve
   o rótulo 0.4. A entrada selecionada pela COM usou o carregador de
   menu 0.5 e o mesmo kernel de produção das duas VMs, revisão `5339ef1`,
   fontes `1b41315413f662ed`. As duas partidas indicaram `rx=0`. William
   digitou apenas `restart` e `shutdown` pelo teclado local.
2. **Reinício.** A COM registrou o reset ACPI na porta `0xcf9` e uma
   nova sessão do GRUB no mesmo volume. A segunda partida devolveu o
   terminal com 24/24 CPUs, teclado e escalonador prontos.
3. **Desligamento.** A preparação do S5 direto estava incompleta.
   O kernel escolheu `uefi-shutdown`. William confirmou que o i9
   permaneceu desligado por 15 segundos, inclusive as ventoinhas.
   Nas duas operações, a xHCI parou com interrupções mascaradas, sem
   trabalho nem buffers DMA pendentes. As outras 23 CPUs pararam antes
   da chamada final.

### Conferência das capturas

O prazo inicial de espera pelo GRUB venceu antes do primeiro boot.
O leitor continuou escutando e recebeu os 2.163 bytes do menu sem
transmitir. A troca de leitor levou cerca de 155 ms. O segundo leitor
preservou esses bytes e seus horários e confirmou o volume com uma nova
consulta ao GRUB. A COM só transmitiu durante o GRUB nas duas partidas.

Na segunda partida, a primeira conferência do retorno encontrou 96 bytes
adicionais. Eram duas linhas sobre o início do serviço de trabalho adiado
e a liberação de uma tarefa. A releitura confirmou o registro inicial e
as duas linhas na mesma partida. Após o registro completo de desligamento,
um byte `00` chegou em leitura separada. A captura ficou aberta por mais
21 segundos. A confirmação física veio do operador.

| Registro | Bytes | SHA-256 |
| --- | ---: | --- |
| Reinício | 144.677 | `f1cd5fa140cbd552e3e6429883b7f81b5db1ae2f0ebf436bd2a9f0664320fc36` |
| Desligamento | 144.700 | `3598ce7d108fc79d306b5c5afd4eb310c3dc31fe036621f1ada2c4f40ef5764f` |

A extração do pacote privado `aceite-05-i9-fisico.tgz` em outra pasta
reproduziu os dois resultados. O leitor também verificou a repetição do
aviso de tempo esgotado no log do primeiro processo após seu fechamento.
O SHA-256 do pacote é
`482943d8a06e64e6ce20571d571ce554e6114dbb023a7d8175d192420f5ee499`.
