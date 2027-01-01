# Console serial de laboratório do HobbyOS

C11.5-SERIAL permite consultas em uma UART 16550 de I/O em laboratório.
O RX exige `SELFTEST=1 SERIAL_CONSOLE=1`. A produção conserva a transmissão
de logs e o teclado local. A combinação com `SERIAL_PROOF_DIAGNOSTIC=1`
exige a opção adicional `SERIAL_PROOF_CONTROL=1`, descrita abaixo.
Use uma conexão local privada. O CRC detecta
corrupção de transporte e a sessão identifica o boot. Nenhum deles autentica
um operador.

## Diagnóstico de plataforma e migração

O perfil `SERIAL_PLATFORM_CONTROL=1` usa o protocolo H2 numa UART do
inventário. É uma opção explícita de laboratório. A produção continua
com entrada pelo teclado e somente transmissão pela serial.

Para uma imagem de laboratório com menu e UART em `0x40c0`, execute

```sh
make image SELFTEST=1 SELFTEST_AUTORUN=0 BOOT_MENU=1 \
    SERIAL_CONSOLE=1 SERIAL_PLATFORM_CONTROL=1 SERIAL_CONSOLE_IO=0x40c0
```

Para a imagem de migração, acrescente `SCALING_PROBE=1 LOCK_VALIDATOR=1`.
Use diretórios de construção separados e registre as identidades das imagens.
O protocolo identifica o perfil em `@H2 P`. O coletor confere o menu, a
seleção, o identificador da compilação, a porta e a sessão antes da carga.

1. O controlador em `scripts/serial_platform_control.py` envia somente
   sequências definidas. Cada solicitação tem identidade, sequência e CRC.
   Uma falha encerra a tentativa. O controlador não repete o comando.
2. No laboratório, o coletor consulta CPU, PCI, diagnósticos, USB e entrada.
   Há duas pausas para retirar o hub externo e recolocá-lo. Uma seta para
   a esquerda, pressionada e solta com o hub fora, testa o teclado
   independente. Os contadores distinguem o teclado do canal serial.
3. O teste ao vivo envia a saída modal após dez quadros conferidos. O
   coletor verifica a memória e a liberação das quatro tarefas. Em seguida
   roda a carga de 512 tarefas e consulta `mem` durante a execução. Registra
   separadamente o progresso antes e depois do comando. Valores iguais
   significam que nenhum lote terminou nesse intervalo.
4. Durante essa carga, cada lote de até 16 tarefas guarda os registros
   de alocação e liberação de pilhas. O controlador envia as linhas completas
   antes de iniciar outro lote. O coletor confere os 512 pares, os endereços,
   as gerações, as confirmações das CPUs e os CRCs. O tempo inclui a saída
   serial e não serve para comparar a vazão do escalonador.
5. Na migração, `cpu` fornece o mapa de APICs antes de selecionar os dois
   slots. A tarefa que lê a serial precisa estar fora da CPU durante a prova.
   Só se admite uma migração por partida.
6. O reinício remoto exige um perfil habilitado, sessão limpa, estatísticas
   finais e autorização vinculada à captura verificada. A confirmação
   do pedido e o retorno efetivo ao GRUB são verificações distintas.
   `shutdown` e comandos de texto livre ficam fora desse perfil.

## Controle finito das três cargas

O perfil separado `SERIAL_WORKLOAD_CONTROL=1` exige `SELFTEST=1`,
`DEBUG_ASSERT=1`, `LOCK_VALIDATOR=1`, `CONCURRENCY_MEASURE=1` e
`CONCURRENCY_WAKE_BATCHES=32`. `SERIAL_WORKLOAD_IO=0` seleciona uma UART
descoberta; uma base explícita precisa pertencer ao inventário inicializado.
Esse perfil é exclusivo com a console H2, prova IRQ, plano de medição antigo,
autorun e produção. O perfil de produção continua somente TX.

O W1 reserva 65.536 eventos, a capacidade já utilizada pelo plano de medição
anterior. A carga mista de 24 CPUs pode exceder a antiga reserva de 32.768.
Isso não muda a população ou a janela medida: cada evento continua obrigatório
e qualquer perda reprova a sessão. O leitor atual recebe o limite explicitamente
do recibo de build por `--event-capacity 65536`; os replays antigos conservam o
limite padrão de 32.768.

O opt-in adicional `SERIAL_WORKLOAD_MEASURE=1` prepara a coleta completa
`lock-window-v1`. Ele exige W1 e continua desligado na produção. Cada handler
chama `lockdiag stats` antes e depois da carga e usa a janela de tempos de locks
já existente no plano de medição: criação de tarefas, mapeamento, retirada e
exportação ficam fora da janela. Validação e contagens continuam sempre ativas;
as gerações impedem combinar endpoints de janelas diferentes. O perfil registra
totais e máximos por classe, contagens válidas/inválidas/indisponíveis e lotes
concluídos por trabalhador e CPU. Esses lotes são pontos de conclusão de trabalho,
não uma observação contínua de residência. HPET conserva a seleção de 1/64 dos
endpoints de locks; os outros provedores usam divisor 1. Não extrapole amostras
para o total de operações, nem represente classes sem amostras como custo zero.

Nesse perfil, após fechar o gravador, `[CONCURRENCY][EVENTSHEX]` transporta até
quatro eventos por linha. Os nove campos de cada evento são inteiros hexadecimais
absolutos, sem perda, filtragem ou redução de precisão. Sequência inicial,
quantidade, larguras e população completa são verificadas. O CRC W1 continua
cobrindo os bytes originais. Só então o leitor expande os registros em memória
para os oráculos semânticos existentes; o log bruto nunca é substituído pela
expansão. Use explicitamente `--measurement-profile lock-window-v1` no replay.
Referências precisam de novo registro de fonte/build/adaptação e mantêm seus
leitores históricos para cargas e relógios. O verificador adicional dos locks
usa o inventário de classes daquela fonte, em processo separado. Os perfis
legados conservam seu formato e resultados. As imagens deste novo perfil ainda
precisam da validação virtual e dos pares físicos completos para fechar C12.

Depois da liberação final do boot, a própria tarefa do shell recebe os
pedidos e chama os handlers síncronos reais, nesta ordem e uma vez por boot:
`concurrency wake-churn`, `concurrency cpu-batch` e
`concurrency mixed-priority`. Não existe tarefa extra de RX, callback ou
poll do receptor durante um handler. Fora dos handlers, a leitura usa lotes
limitados e espera de 1 ms. O shell fica reservado ao plano. Um retorno de
falha impede os próximos despachos; consultas de estado continuam possíveis.

A reserva começa em `shell_init`: durante o plano, a tela informa que os testes
automáticos estão ativos e não mostra um prompt com cursor piscando. Após três
retornos bem-sucedidos e a resposta de estatísticas da sessão ativa, o receptor
termina. A shell descarta, de forma limitada, os eventos já observados na fila
padrão, restaura o prompt e emite `[WORKLOAD_RX] LOCAL_READY`. HELLO e consultas
intermediárias não liberam o teclado. A partir desse ponto o teclado local usa
o fluxo normal da shell; não há nova rodada W1 nesse boot.

W1 usa o pedido ASCII `@W1 NONCE32 SESSION16 SEQ CRC8` terminado por CR.
O CRC32 cobre os bytes anteriores ao espaço que precede `CRC8`. Sequência
zero e sessão zero solicitam HELLO; sequência zero na sessão ativa solicita
estatísticas. As sequências de 1 a 3 selecionam exclusivamente as três cargas.
Cada resposta correlaciona sessão, nonce, CRC do pedido e sequência. O anúncio
liga a sessão ao ID das fontes, porta, identidade do shell e população.

O ACK `A` abre um intervalo de bytes originais. O resultado `E` registra o
retorno real, permanência do dono, CRC do cabeçalho, comprimento e CRC32 do
fluxo inteiro. O driver conta também os CRs que gera e todos os escritores,
uma só vez, mesmo se a primeira porta da transmissão para várias UARTs estiver
morta. Erros de RX observados por consultas LSR de TX permanecem registrados.
Nenhum dado entra no buffer de texto H2 de 1 MiB. Ao final, estatísticas
confirmam três despachos, todos os bytes dos cinco pedidos e zero recusas.

`capture-serial-proof.py --source-id ID --workload-cpus 24
--workload-environment qemu|physical` usa o mesmo picocom e a mesma reserva
de espaço. O controlador envia HELLO, três cargas e estatísticas, sem reenvio,
com no mínimo 2 ms entre bytes. Os prazos de transporte são 180 s por carga
no QEMU e, no perfil físico declarado, 720/300/450 s. Isso não altera os
prazos internos de preparação, medição ou retirada dos trabalhadores. O prazo
de boot de 240 s começa com a recepção de bytes. Na conexão física, um prefixo
composto somente por NULs de abertura da UART permanece no arquivo original,
mas não inicia esse prazo. O primeiro byte diferente de NUL inicia os mesmos
240 s, sem reinício posterior; o tempo anterior de preparação não o consome.

A opção `--hold-after-workloads` conserva a captura após a conclusão W1 até o
pedido de parada vinculado ao PID do picocom. Ela exige o perfil de cargas e
mantém os prazos anteriores, limites de espaço e tratamento de falhas. Serve
para registrar a retomada do console local. O controle QEMU
`run-serial-workloads-qemu.py --local-keyboard` desliga o i8042 emulado, espera
`LOCAL_READY` e envia `mem` pelo teclado USB via HMP. O comando tem prazo de
30 s dentro dos mesmos 900 s da execução inteira. O replay das cargas permanece
obrigatório; o resultado virtual do teclado não comprova funcionamento físico.

`verify-serial-workloads.py` confere o envelope, relógio e as três cargas do
candidato atual. Não é um leitor universal para versões históricas. Referências
adaptadas precisam de identidade e leitores correspondentes às suas versões.
`test-serial-workload-control.py` exercita o C real com interfaces de hardware
substituídas e mutações compiladas. `test-serial-workload-capture.py` cobre PTYs,
picocom, recibos e corrupção. Esses testes hospedados não dão crédito físico.

`verify-serial-workload-reference.py` exige `--source` para a árvore adaptada e
`--reference-source` para a árvore histórica exata. O registro
`serial-workload-references.json` fixa o manifesto original, os recibos da
derivação e os arquivos de validação adicionais. O leitor confere o inventário
completo e os artefatos antes de carregar os leitores históricos contra suas
fontes originais. Para derivados registrados com a nova reserva de eventos,
identifica uma adaptação de exatamente uma comparação do leitor: o limite
esperado passa de 32.768 para 65.536. Registra os hashes do texto original e do
executado; conserva os arquivos históricos e todas as verificações de perda,
população, relógio e cobertura. Os derivados anteriores executam o texto original.
A adaptação registra separadamente RX e a correção da
espera limitada dos APs e, nos novos derivados, a devolução da shell ao teclado;
não recebe o nome de binário histórico exato. A mesma correção de interface deve
estar presente em todos os membros de uma comparação, pois o cursor anterior
podia executar trabalho durante a janela medida.
`test-serial-workload-reference.py` confere recusas por alterações não declaradas,
recibos trocados, artefatos alterados e referências não registradas.

A ponte virtual escoa no máximo 64 KiB por rodada de leitura e escrita, mantendo
o espaçamento mínimo dos pedidos. O encerramento do socket ainda escoa os bytes
já recebidos que aguardam a PTY. Os testes usam tráfego fragmentado, comunicação
nos dois sentidos e encerramento sob pressão da PTY. Essa melhoria do transporte
não atribui causa às falhas anteriores nem altera o UART ou os prazos do kernel.

## Picocom na máquina de captura

O perfil de prova com controle exige `SELFTEST=1 IRQ_LATENCY=1
SERIAL_CONSOLE=1 SERIAL_PROOF_DIAGNOSTIC=1 SERIAL_PROOF_CONTROL=1` e um
`SERIAL_PROOF_ID` não nulo. Ele acrescenta somente a forma exata
`irqlatency reference` à lista, exclusivamente com um pedido H2 correlacionado.
A produção e a console H2 comum conservam seus perfis anteriores.

Antes do ACK, o shell solicita a suspensão do receptor. Uma observação por
handle exige a espera ativa no semáforo privado, geração não nula, estado
BLOCKED, ausência física de execução, fila WAIT e nenhuma intenção de wake.
A espera de preparação tem limite de dois segundos e 2.000 tentativas. Só o
shell sinaliza esse semáforo e a tarefa receptora é protegida contra kill.
Assim, a observação confirma uma suspensão que permanece até a liberação,
sem poll, timer ou transmissão H2 do receptor durante a prova.

O registro H2 `Q` liga sessão, nonce, CRC, sequência, ID de prova e identidade
da espera ao contrato `H2_PROOF_CONTROL_V1`. A prova usa o esquema 6, mantém
os critérios do esquema 5 e exporta os bytes originais. A captura de texto H2
fica desativada nessa operação; o `E` contém o retorno real e zero blocos de
texto. O shell só libera o receptor depois de emitir esse resultado. Uma
consulta de estatísticas posterior confirma a retomada. A tentativa pelo
teclado local ou sem enquadramento H2 não inicia essa prova.

`scripts/capture-serial-proof.py` mantém picocom como único leitor da TTY e
transmite pelo PTY do mesmo processo, com intervalo mínimo de 2 ms por byte.
O plano finito envia HELLO, uma referência IRQ e estatísticas. Antes de READY,
reserva blocos para o log original, cópia do terminal, eventos, TX e recibos.
Falhas de encerramento não substituem a primeira causa. O replay exige o ELF
congelado, seu hash e `--schema-version 6 --control-receipt control.json`.
Não basta receber `E`: todas as provas, clocks e qualificações anteriores
continuam obrigatórias. Os ensaios são `test-serial-proof-control.py` e
`test-serial-proof-capture.py`, cada um com `--output` novo.

A ponte privada do QEMU preserva o fluxo bruto em `rx.bin`, mas agrupa as
observações RX de `events.tsv` em intervalos de 20 ms. Cada linha cobre um
intervalo contíguo de bytes; seu tempo é o da observação agrupada, não o
instante individual de cada byte. Antes de transmitir um comando e ao
encerrar, a ponte registra qualquer intervalo RX restante. TX conserva uma
linha por byte e o espaçamento mínimo de 2 ms. A cópia do fluxo para o PTY
continua imediata, com escrita não bloqueante e buffer limitado. O recibo
`bridge.json` informa `rx_observation_interval_ns`; os recibos antigos não
são alterados. `test-serial-bridge.py --output DIRETORIO_NOVO` exercita
fragmentação de um byte, contrapressão do PTY, comandos simultâneos e a
cobertura do fragmento final usando sockets e PTYs reais.

Use Bash na raiz do repositório. O exemplo reserva um diretório curto e
privado. O computador de captura abre o listener e o QEMU se conecta como cliente. Cada
execução precisa de um diretório de saída novo.

```bash
set -e
lab=$(mktemp -d /tmp/hobby-serial.XXXXXXXX)
export QEMU_RUNTIME="$lab/vm" QEMU_SERIAL_SOCKET="$lab/com1.sock"
profile=(SELFTEST=1 DEBUG_ASSERT=1 SERIAL_CONSOLE=1 SERIAL_CONSOLE_IO=0x3f8)
make deps-check
make kernel-check JOBS=8 "${profile[@]}"
make image "${profile[@]}"
python3 -B scripts/hobbyos-serial.py bridge --listen "$QEMU_SERIAL_SOCKET" \
    --output "$lab/manual" >"$lab/bridge.log" 2>&1 &
bridge=$!
for i in {1..100}; do test -S "$QEMU_SERIAL_SOCKET" && break; sleep .05; done
test -S "$QEMU_SERIAL_SOCKET"
port=$(awk '$1=="PTY"{print $2}' "$lab/bridge.log")
test -c "$port"
MACHINE=q35 SMP=1 ACCEL=tcg bash scripts/qemu-agent.sh start
picocom --baud 115200 --flow n --noreset "$port"
```

Espere `[SERIAL] ready io=03f8 115200 8N1` e `hobby> `. Digite `mem` e
Enter. Confira `Memory Statistics`, a linha `Global free` com ambas as
contagens em páginas, `status=0 lost=0` e o prompt. Aguarde o retorno
antes de enviar a próxima linha. Deixe o eco local desligado. A ponte
grava desde o boot. Ela pode exibir logs normais junto da resposta.

Para sair do picocom use Ctrl+A, Ctrl+X. Encerre a VM da sessão no
mesmo Bash. Os arquivos de captura continuam em `$lab`.

```bash
bash scripts/qemu-agent.sh stop
wait "$bridge"
printf '%s\n' "$lab"
```

Para usar o terminal integrado, substitua a ponte e o picocom por
`python3 -B scripts/hobbyos-serial.py interactive --listen "$QEMU_SERIAL_SOCKET" --output "$lab/terminal"`
no primeiro terminal. Inicie e pare o QEMU em outro terminal com os
mesmos valores de `QEMU_RUNTIME` e `QEMU_SERIAL_SOCKET`. Ctrl+] fecha
a sessão interativa. Use um leitor por porta. Entre os modos manuais
e o controlador, encerre a VM anterior e seu leitor antes de abrir o
novo listener e iniciar o próximo boot. A saída padrão em arquivo do
launcher segue disponível ao omitir as duas variáveis de socket.

## Plano automático

O exemplo reutiliza a imagem COM1. O plano comum inclui consultas,
duplicata, corrupção de CRC e comando proibido. O ensaio com teclado
ocupado fica no validador de aceitação. Em uma máquina com KVM disponível
execute o bloco seguinte no mesmo Bash após encerrar a VM anterior.

```bash
export QEMU_RUNTIME="$lab/smp" QEMU_SERIAL_SOCKET="$lab/smp.sock"
python3 -B scripts/hobbyos-serial.py plan scripts/serial-smoke.json \
    --listen "$QEMU_SERIAL_SOCKET" --output "$lab/smoke" >"$lab/client.log" 2>&1 &
client=$!
for i in {1..100}; do test -S "$QEMU_SERIAL_SOCKET" && break; sleep .05; done
test -S "$QEMU_SERIAL_SOCKET"
MACHINE=q35 SMP=4 ACCEL=kvm bash scripts/qemu-agent.sh start
rc=0
wait "$client" || rc=$?
bash scripts/qemu-agent.sh stop
cat "$lab/client.log"
test "$rc" = 0
cat "$lab/smoke/001/result.json"
cat "$lab/smoke/001/output.bin"
python3 -B scripts/hobbyos-serial.py replay "$lab/smoke"
```

No lugar de `plan scripts/serial-smoke.json` também são aceitos `hello`,
`stats` e `command 'mem'`. O modo `--listen` espera o banner e o marcador
`[BOOT][RUNTIME_READY] PASS`, depois confirma a sessão por consulta.
`--socket CAMINHO` conecta a um servidor local já ativo. `--tty CAMINHO`
seleciona explicitamente uma TTY configurada em 115200 8N1, sem controle
de fluxo. Esses dois modos permitem consulta após o banner.

A transação 000 é a consulta de prontidão. Cada diretório contém
`tx.bin`, `rx.bin`, `output.bin`, `events.json` e `result.json`. Eventos
associam tempo monotônico em ns, direção, posição e quantidade de bytes.
O receptor agrupa leituras contíguas até uma quebra de linha ou cerca de
4 KiB e preserva o fragmento final. `summary.json` registra identidade,
retorno e motivo. Uma recusa só satisfaz um caso que a exija explicitamente.
O modo de teste `--step` continua drenando a UART nas pausas e salva
`wait-NNN.bin` e os intervalos correspondentes. O controlador encerra
com erro na primeira falha e conserva a última observação. Investigue
um resultado incerto antes de qualquer ação adicional.

## Perfil, edição e propriedade

- `SERIAL_CONSOLE_IO=0` escolhe a primeira porta aceita. Um valor explícito
  deve ser uma base de I/O alinhada a oito. A descoberta UEFI e o BootInfo
  permanecem iguais. O driver seleciona uma só entrada. Uma base ausente
  ou em quarentena desativa a sessão e mantém o acesso local. Uma falha
  durante a sessão encerra o receptor sem migrar para outra porta.
- O leitor coleta no máximo 16 amostras por passagem e dorme com
  `timer_sleep(1)`. Uma FIFO de 16 bytes a 115200 8N1 pode encher em
  aproximadamente 1,39 ms. O cliente e a ponte enviam um byte a cada
  2 ms para reservar margem. O escalonamento pode atrasar o leitor.
  As leituras normais de LSR sob o lock da UART preservam os erros de RX
  observados durante TX. Erro de linha invalida a edição inteira. Envie
  uma linha vazia adicional até aparecer `resynced` antes de prosseguir.
- A edição humana admite até 255 bytes. CR, LF e CRLF terminam uma linha.
  BS e DEL apagam um caractere. Ctrl+C cancela uma edição válida. Linha
  vazia é ignorada. ESC, NUL, byte inesperado e excesso descartam até o
  delimitador. Linhas iniciadas por `@` pertencem ao protocolo. O parser
  recusa mais de 16 argumentos, aspas, aliases e formas fora da lista.
- O único consumidor é a thread do shell. Uma vaga pré-alocada mantém a
  solicitação até a reserva e o término. Um semáforo sinaliza a chegada
  da linha e dos eventos reais do teclado. A rota, o histórico e o cursor
  locais permanecem independentes. Há nova verificação de disponibilidade
  antes do despacho. Modal, edição local ou comando em curso levam a
  `BUSY`. O dispatcher e os handlers do registro executam em contexto
  da task, após liberar os locks. O caminho serial só admite retorno
  síncrono. O histórico local não recebe o comando serial.
- A lista de consultas no laboratório inclui `help`, `mem`, `cpu`, `ps`, `pci`, `diag`,
  `cpu topology`, `irq check`, `taskdiag check` e `taskdiag rcu`.
  O texto de `help` descreve o registro local mais amplo. A lista serial
  permanece restrita. Produção aceita zero comandos seriais.
- A captura pertence ao ID e à geração do shell durante o handler.
  Reúne texto do vídeo e, no modo automático, os registros específicos
  de topologia e RCU. A saída humana reaproveita as mensagens já emitidas
  e envia o texto que faltava pela porta selecionada.

### Consulta de emergência

Use `diag` sem argumentos. A saída indica se há vídeo de texto, se houve
entrada PS/2, quantos teclados USB estão conectados e se a leitura serial
está liberada. O primeiro evento PS/2 confirma o teclado. A presença da
controladora por si só deixa a entrada em `input-unconfirmed`.

- `rx=off` indica produção ou receptor indisponível. No laboratório
  `pending` significa que o leitor ainda aguarda o fim do boot e `lab`
  indica que o terminal serial já foi liberado. O valor `workload` identifica
  o perfil separado W1 e não confirma um leitor ativo.
- `[DIAG][CURRENT]` descreve este boot. `[DIAG][PREVIOUS]` pertence ao
  firmware. `[DIAG][LAST]` usa a última falha observada entre as controladoras
  xHCI. Uma controladora ocupada ou uma disputa pelo horário mais recente
  deixa a causa indefinida. Uma recuperação preserva o histórico da falha.
- `global_free` inclui apenas páginas livres no alocador global. A leitura
  não espera pelo alocador se ele estiver ocupado. Para o censo detalhado
  use `mem`. Os contadores podem mudar entre linhas.
- A falta de fonte de texto ainda permite o envio pela UART. A ausência
  de GOP antes da entrega ao kernel provoca parada do carregador, com
  `[UEFI][STOP]` se houver uma UART operacional. O terminal não inicia
  nesse caso. Sem saída funcional não há garantia de diagnóstico externo.

## Transmissão H2 e limites

Em laboratório, a linha `[SERIAL][ROUTE]` informa a base pedida e a
escolhida. É um log comum. Só a porta escolhida transmite o anúncio H2.
Antes de criar a thread do shell, o bootstrap inicializa um semáforo sem
permissões. A tarefa `uart-rx` espera nele sem possuir o transmissor.
O BSP sinaliza depois da última mensagem de entrada no laço principal.
Uma sinalização adiantada deixa uma permissão. A tarefa só anuncia H2 e
lê comandos se a prontidão final dos testes tiver sido publicada com êxito.
O teclado e os logs de boot continuam independentes da espera.

Uma captura física de 24 CPUs terminou em `[S`. Em teste do driver anterior,
injetar 4.101 bytes de logs durante uma pausa após o quarto byte do anúncio
excedeu a fila, desativou a UART e produziu o mesmo prefixo. O log físico
não registrou o motivo da interrupção. A regressão hospedada verifica a
entrega integral dos logs, as duas ordens do semáforo e a recusa no boot
com falha. Os novos boots QEMU conferem a sequência até o prompt.

Um registro ocupa até 384 bytes com os delimitadores. Um proprietário
síncrono mantém a posição de envio. Cada seção protegida faz até 16
consultas ao LSR. Quando a porta continua ocupada, o driver libera o
lock e restaura IF antes de esperar 1 ms. A arbitragem, o envio e a
drenagem dos logs pendentes compartilham 2 s por registro e no máximo
2000 esperas. O prazo inclui o tempo fora da CPU e é observado ao
retomar a execução. Durante o registro, a porta selecionada enfileira
até 4096 bytes de logs. Ausência, quarentena, excesso e timeout têm
diagnósticos distintos. Uma falha permanente encerra o RX serial.
O pânico conserva prioridade e pode interromper um registro parcial.

O buffer estático da sessão tem 1 MiB e pertence ao shell. Para esta
versão há até 4096 bytes de texto geral, 384 de resumo e, por CPU, 640
para a identificação e 81 linhas de até 384 bytes. São 4 domínios, 37
registros RAW, 8 níveis, 16 caches e 16 máscaras de membros por CPU.
O orçamento para 32 CPUs é 1.020.288 bytes. Para cada grupo adicional de
até 64 CPUs, o relatório inclui uma nova palavra de 64 bits por domínio e
por cache de cada CPU. O verificador exige todas as palavras, mesmo quando
valem zero. O limite de transporte continua em 1 MiB. Em topologias maiores
a saída pode ultrapassar a capacidade do comando. A saída excedente marca
`lost=1`. O host falha mesmo se o handler retornar zero. Uma nova
consulta de prontidão permite recuperar a sequência.

O limite de 8192 blocos de 128 bytes, com aceite e fim, reserva no máximo
3.146.496 bytes no fio. Cada captura de operação admite 8 MiB e 262144
eventos, incluindo os logs concorrentes. Há mais de 5 MiB de folga para
esses logs, inclusive a segunda cópia de até 1 MiB do relatório bruto.
Em 115200 8N1, 8 MiB consomem 728,18 s de fio. O prazo de 900 s para
`cpu topology` inclui margem para a cadência de 1 ms entre blocos,
o envio do pedido em até 641 intervalos nominais de 2 ms, a execução
e a janela final de 200 ms. O boot dispõe de 180 s e as outras operações
de 60 s por padrão. A capacidade é um limite de armazenamento. Um atraso
excessivo ainda causa falha. O plano comporta 127 casos além da consulta
inicial. Nenhum resultado no QEMU qualifica latência física.

## Protocolo H2

ASCII e espaços simples. O kernel envolve cada registro em CRLF. O host
termina o pedido com CR. `crc` é o CRC-32 de `tasktest_transport_crc32`,
compatível com `zlib.crc32`, em oito dígitos hexadecimais minúsculos.
O cálculo inclui o prefixo e todos os campos anteriores, exclui o espaço
antes de `crc` e os delimitadores. `sid` e `build` têm 16 dígitos hexadecimais
e `io` tem quatro. `build` identifica as fontes de `scripts/serial-build-id.py`.
O recibo de compilação identifica o ELF e a imagem.

```text
@2 id sid seq len hex crc
@H2 B sid build io next 255 128 query,stats,crc32 crc
@H2 H sid id request_crc seq build io next 255 128 query,stats,crc32 crc
@H2 S sid id request_crc seq bytes errors discarded refused completed lost crc
@H2 A sid id request_crc seq crc
@H2 D sid id request_crc seq index len hex crc
@H2 E sid id request_crc seq status blocks bytes output_crc lost completed crc
@H2 N sid id request_crc seq reason crc
@H2 X sid reason crc
```

A cada consulta o host sorteia um novo `id` de 128 bits, em 32 dígitos
hexadecimais minúsculos. `B` anuncia o boot. A consulta `@2?` usa o
envelope geral com sessão de dezesseis zeros, sequência 0, tamanho 1 e
dado `3f`. Somente `H` confirma a sessão. `@2#` usa a sessão atual,
sequência 0 e dado `23` para obter `S`. O controlador H2 recusa H1.
Para capturas antigas use exclusivamente o leitor histórico identificado
da entrega R1, `review/history/hobbyos-serial.py replay DIRETÓRIO`.

Use um único pedido por vez e a sequência decimal positiva `next`.
O envelope aceita até 640 bytes antes de CR e o comando até 255 bytes
ASCII imprimíveis, com dois dígitos hexadecimais minúsculos por byte.
`A` confirma a reserva e consome a sequência. `D` começa no índice zero
e transporta de 1 a 128 bytes. `E` inclui o retorno, contagens e CRC dos
dados decodificados concatenados. `completed` conta os comandos seriais
executados neste boot. `N` indica recusa antes do despacho e conserva a
sequência. `X` é um erro sem correlação e nunca vale como resposta válida.

O cliente observa RX antes de enviar, durante as pausas e até a escrita
de CR. Um início de resposta nesse período invalida a consulta. O recibo
`boundary` guarda instante, índice do evento e posições de TX e RX
na escrita de CR. São fronteiras observadas pelo host. A correlação
também exige o ID novo, a sessão, o CRC do pedido e a sequência.
O replay reconstrói os pedidos e verifica essas fronteiras, integridade,
ordem, conteúdo, conclusão única e prazo. Mudança de sessão, duplicata,
perda, reinício, pânico, timeout e desconexão durante a operação invalidam
o caso. Não há reenvio automático.

## Reprodução da matriz com novas VMs

O utilitário de validação requer KVM para SMP4 e SMP24, picocom,
OVMF, os três kernels e as imagens geradas localmente. Execute em uma
árvore de trabalho livre de builds concorrentes. `stack-check` faz uma
recompilação limpa, por isso copie a imagem antes dele.

```bash
set -e
work=$(mktemp -d /tmp/hobby-matrix.XXXXXXXX)
for role in human automatic production; do
    mkdir -p "$work/images/$role"
    if test "$role" = production; then
        profile=(DEBUG_ASSERT=0 SELFTEST=0)
        make kernel-check JOBS=8 "${profile[@]}"
        make production-image JOBS=8
    else
        io=0x3f8
        if test "$role" = automatic; then io=0x2f8; fi
        profile=(DEBUG_ASSERT=1 SELFTEST=1 SERIAL_CONSOLE=1 SERIAL_CONSOLE_IO="$io")
        make kernel-check JOBS=8 "${profile[@]}"
        make image JOBS=8 "${profile[@]}"
    fi
    cp kernel.elf hobbyos.img "$work/images/$role/"
    make stack-check JOBS=8 "${profile[@]}"
    cmp kernel.elf "$work/images/$role/kernel.elf"
done
ln -s automatic "$work/images/smp24"
python3 -B scripts/test-serial-qemu.py --candidates "$work/images" \
    --runtime "$work/run" --output "$work/guests"
python3 -B scripts/test-serial-qemu.py --candidates "$work/images" \
    --output "$work/guests" --verify
```

A validação automática usa `QEMU_SERIAL_SOCKET` e
`QEMU_SERIAL_SECOND_SOCKET`. Os dois listeners são mantidos pelo ensaio.
A entrada escolhida é 0x2f8. Em SMP4 a primeira porta recebe o controle negativo.
Em SMP24 o mesmo kernel atende quatro despachos sem teclado. O relatório
completo exige 24 CPUs online, 888 pares RAW únicos, níveis, caches e
membros em ordem, igualdade com os logs das duas UARTs e 24 linhas RCU.
O observador lê o contador, o cursor e a edição por QMP com `xp` nos
endereços físicos derivados do ELF. Só os controles locais usam teclas HMP.
O modo `--verify` relê bytes e recibos sem abrir um terminal ou iniciar VM.

## C12 futura, somente após autorização do mantenedor

William identifica a placa PCI, o BAR de I/O 16550 aceito no BootInfo,
a pinagem e o caminho estável do adaptador na máquina de captura. Selecione a base
observada em `SERIAL_CONSOLE_IO`. Registre o identificador da imagem.
William grava e inicia a máquina manualmente. Confirme a porta real e o
boot no banner, feche o terminal de logs e só então use a TTY escolhida.
Exemplo para a fase física, com o identificador preenchido pelo mantenedor.

```bash
tty_path="/dev/serial/by-id/IDENTIFICADOR_CONFIRMADO"
python3 -B scripts/hobbyos-serial.py hello --tty "$tty_path" --output c12-hello
# Confira build, sessão e base de I/O antes da primeira consulta.
python3 -B scripts/hobbyos-serial.py command mem --tty "$tty_path" --output c12-mem
python3 -B scripts/hobbyos-serial.py replay c12-mem
```

Compare a sessão, a porta, a identificação do build, o status, a integridade
e as páginas livres. Receber logs comprova apenas HobbyOS → computador de captura.
O cabo de retorno, a capacidade da placa real, a meta de 50 µs com IRQs
mascaradas e o desempenho do i9 continuam pendentes.
