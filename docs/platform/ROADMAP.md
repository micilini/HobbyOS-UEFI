# HobbyOS x86-64 · Boot, dispositivos e tempo de resposta

William, a primeira pergunta é simples. Se o teclado parar amanhã, conseguimos
dizer se faltou uma tabela, se o barramento foi ignorado, se a controladora
parou ou se a tecla está esperando a CPU? A meta deste ciclo é conseguir
responder pelo terminal, mantendo o restante da máquina utilizável.

**HobbyOS 0.5** · Base inicial em `Kernel-Version` no commit `7d23c02`, após o PR #14.
Desenvolvimento em `feat/platform-foundation`. Este plano reúne os cinco
itens de *Boot, devices and responsiveness* do [README](../../README.md).
Abrange a Fase 1 do documento pós-C16 da Área de Trabalho e a parte de
medição da fase seguinte que William incluiu no escopo.

## 1. O que vamos entregar

| Ordem | Frente | Prova que William poderá observar |
| --- | --- | --- |
| 01–04 | Acordo de boot e origem dos dados | Uma imagem incompatível para com motivo claro. A ausência de um recurso opcional segue a política documentada. |
| 05–06 | ACPI, MCFG e PCI | Boot e comando `pci` enxergam as mesmas funções e explicam a origem de cada faixa. |
| 07–10 | Drivers, teclado e recuperação | Uma controladora falha e o teclado da outra ainda permite investigar o erro. |
| 11–12 | Taskman V2 | A memória de uma tarefa sobe e desce enquanto a janela permanece aberta. CPU, espera e progresso mudam junto com a execução. |
| 13–14 | Tempo de resposta e escala | Identificamos onde uma tecla esperou, quem deixou de avançar e quanto custou migrar uma tarefa. |
| 15 | Integração local | Imagens de produção e laboratório identificadas e reproduzíveis. |
| 16 | Validação física | KVM e execução direta no i9, seguidos da prova local/remota em equipamento multinó quando disponível. |
| C17 | Energia | `acpi power` explica os métodos disponíveis. A prova de reinício exige uma nova partida. A prova de desligamento exige que a máquina permaneça desligada. |

## 2. Como passar de uma etapa à seguinte

1. Registrar o comportamento inicial, a revisão, os comandos e as condições
   da prova. Um caso que expõe um defeito fica guardado mesmo após a correção.
2. Escrever o código do HobbyOS do zero. Nomes de funções, mensagens e
   comentários descrevem o comportamento. A numeração fica nos documentos
   e nas ferramentas de validação.
3. Em cada mudança executar o C real em casos positivos, limites e recusas.
   Rodar sanitizadores nos programas hospedados aplicáveis. Para caminhos
   de boot, comprovar a execução em QEMU com OVMF, saída serial, imagem
   identificada e limite de tempo. Um compilado sozinho não comprova boot.
4. Exigir que as provas afetadas passem na mesma revisão, sem perdas de
   registros, falhas escondidas ou regressões de produção. Registrar o
   resultado em [validação](VALIDACAO.md) e avançar automaticamente após
   PASS TOTAL da etapa. Em caso de falha, preservar a tentativa, corrigir,
   repetir a prova e só então avançar.
5. Até a etapa 15, usar apenas o notebook. A COM, o KVM do i9, a mídia e
   os testes físicos ficam na etapa 16. Manter RX de comandos desligado
   em produção. Não alterar pesos P/E, relógios ou prazos para obter PASS.
6. Guardar as coletas fora do repositório. Um pacote por revisão contém
   fontes, opções, hashes, registros brutos, decisões, leitores e instruções.
   Preservar os limites físicos que a máquina não pôde demonstrar.

## 3. Ordem de execução e critérios de aceite

### 01. Carregar exatamente o kernel que foi validado

**Motivo.** O carregador da base usa critérios diferentes para reservar a
memória e copiar segmentos ELF. Uma imagem incompleta pode passar da leitura
do cabeçalho.

1. Em `bootloader/src/kernel_loader.c`, conferir tamanho real, arquitetura
   x86-64, tabela de segmentos, alinhamento, endereços físicos, mapeamento
   inicial e ponto de entrada. Recusar leitura curta mesmo com sucesso da EFI.
2. Montar uma lista única dos trechos que entram na RAM. Reservar o intervalo
   inteiro uma vez, zerar lacunas e BSS, copiar só bytes do arquivo. Liberar
   tudo em caso de erro antes de transferir o controle.
3. **Aceite.** Carregar o ELF real, verificar conteúdo e limites da reserva.
   Recusar arquivo truncado, segmento sobreposto, endereço inválido e entrada
   sem instrução executável. No QEMU, chegar a `mem` e `cpu` na imagem boa e
   observar o carregador barrar uma imagem adulterada antes do kernel.

### 02. Firmar o acordo entre UEFI e kernel

**Motivo.** Se um lado alterar um campo, o outro pode interpretar um tamanho
como endereço. A reserva de uma única página errada pode corromper o sistema
muito depois da partida.

1. Versionar `BootInfo` em `shared/protocol.h`. Conferir assinatura, versão,
   tamanhos e opções obrigatórias antes de seguir qualquer endereço recebido.
   Conferir também a cópia feita em `starter.c` na transição para memória baixa.
2. Validar o último mapa entregue a `ExitBootServices`, repetir a obtenção
   quando a chave expirar e respeitar o passo real de cada descritor. Em
   `boot_address.c`, reconciliar a imagem, o mapa, a própria estrutura,
   a tela, a fonte, o logo e as áreas de firmware com o que o alocador protege.
3. **Aceite.** Trocar só o carregador pela versão antiga, variar cabeçalho,
   limites, interseções e passo do mapa. Nenhuma página protegida pode ser
   oferecida ao alocador. Sem logo opcional, chegar ao shell. Com contrato
   incompatível, parar com motivo reproduzível antes de usar dados aninhados.

### 03. Saber por onde sai o diagnóstico

**Motivo.** O carregador tenta descobrir a porta antes de obter a raiz ACPI.
Uma máquina que só anuncia a porta pela tabela SPCR pode ficar muda.

1. Em `bootloader/main.c` localizar a raiz uma vez antes da primeira busca.
   Validar tabelas, tipo de acesso, endereço e largura da porta. Não truncar
   um endereço inválido para fazê-lo parecer uma porta de E/S.
2. Unificar candidatos de SPCR, PCI e configuração explícita. Registrar origem,
   rejeições, ordem e porta efetiva na passagem para o kernel. Evitar programar
   ou emitir duas vezes na mesma UART e limitar a espera por uma porta travada.
3. **Aceite.** SPCR sozinha, SPCR e PCI coincidentes, SPCR inválida, PCI tardio,
   configuração alternativa e nenhuma porta. Conferir a sequência e uma única
   cópia de cada mensagem em cada destino. Produção continua só transmitindo.

### 04. Descobrir as tabelas antes de imprimir

**Motivo.** Na base, a rotina que lista o ACPI também completa o inventário.
Desligar a listagem pode mudar o que o kernel conhece da máquina.

1. Separar descoberta, validação, retenção e impressão em `acpi.c`. Validar
   raiz, tamanhos, soma de verificação, limites de endereços e número de
   entradas. Preservar índice e endereço de tabelas com o mesmo nome.
2. Fazer MADT, SRAT, SLIT, MCFG e demais leitores consumirem o inventário
   estável. Explicar tabela ausente, inválida, não suportada ou sem espaço.
3. **Aceite.** Repetir com XSDT e RSDT, impressão normal, silenciada e omitida,
   inclusive com tabelas opcionais antes da topologia. Obter as mesmas CPUs,
   nós e faixas. Listar de novo sem adquirir mapas nem modificar o resultado.

### 05. Resolver as duas MCFG e fazer o PCI bater com o boot

**Motivo.** O i9 anunciou duas descrições de PCI em endereços diferentes.
Ainda precisamos ler o conteúdo das duas. A varredura atual também pode
pular o último barramento e calcular um endereço diferente do diagnóstico.

1. Mostrar em `pci` cada origem, tamanho, segmento, barramentos inicial e
   final, base e decisão. Comparar bytes e intervalos efetivos. Consolidar
   duplicatas, conservar faixas complementares e isolar conflitos lógicos
   ou físicos independentemente da ordem das tabelas.
2. Em `pci.c`, `device_origin.c` e no diagnóstico de memória, usar a mesma
   tradução. O deslocamento parte do barramento zero. Exigir janela física
   válida e protegida antes de acessar configuração PCI. Não confundir
   segmentos não atendidos com o segmento zero.
3. **Aceite.** Faixas 0–0, 4–4, 4–7 e fim 255, função no último barramento,
   duplicata exata, interseções, RAM no caminho e uma MCFG inválida ao lado
   de outra válida. Comparar os conjuntos de funções por segmento, barramento,
   dispositivo e função. `pci` consulta o inventário sem reinicializar drivers.

### 06. Dar dono aos recursos e respeitar dependências

**Motivo.** Encontrar um dispositivo ainda deixa duas perguntas. Quem pode
usar aquela região de memória? O que precisa estar pronto antes do driver?

1. Separar enumeração de PCI, escolha do driver e ativação. Registrar por
   instância as regiões, portas, interrupções, dependências e geração.
   Exibir o motivo de espera ou recusa e detectar ciclos.
2. Ler descrições estáticas de placa-mãe, inclusive complementos DSDT/SSDT,
   começando por identidade, recursos e dependências. Delimitar os formatos
   de AML atendidos e deixar métodos desconhecidos sem efeitos parciais.
   Distinguir inventário SMBIOS de acesso direto aos módulos de memória.
3. **Aceite.** Dois pedidos incompatíveis pela mesma região, fornecedor
   atrasado, dispositivo completado pela segunda tabela e método desconhecido.
   O terceiro dispositivo independente continua disponível. Uma nova consulta
   não disputa novamente os recursos já ocupados.

### 07. Parar, recuperar e retirar um driver com segurança

**Motivo.** Uma placa pode continuar escrevendo na RAM por DMA mesmo depois
de o driver declarar falha. Reutilizar esse espaço cedo demais estraga dados.

1. Distinguir encontrado, aguardando, iniciando, pronto, parando, parado,
   falhou e retirado. Registrar o último erro e o dono de cada buffer DMA,
   interrupção e trabalho pendente. Impor prazos às transições.
2. Bloquear novos pedidos, silenciar a fonte de interrupção, drenar trabalho
   e comprovar o fim do DMA antes de devolver memória. Se o hardware não
   confirmar a parada, manter a área isolada e contabilizada.
3. **Aceite.** Injetar falha em cada aquisição e na retirada, repetir a
   retirada, entregar interrupção tardia e recuperar a instância. Nenhuma
   duplicação, uso após liberação ou anúncio de sucesso com o dispositivo parado.

#### 07.1. Gerenciar energia, reiniciar e desligar de forma previsível

**Motivo.** Uma máquina pode reiniciar pelo registro ACPI e exigir outro
caminho para desligar. William precisa saber qual método a placa oferece,
qual o sistema escolheu e se o computador de fato desligou ou reiniciou.

1. Na descoberta da etapa 06, conferir na FADT se o reset está disponível,
   se o endereço cabe, se a largura é atendida e se os registros estão
   completos. Resolver o estado de desligamento ACPI S5 em DSDT e SSDT
   nos formatos suportados. Informar ausências ou conflito antes de escrever.
2. Em `power.c`, separar preparação e ação final. Serializar pedidos,
   interromper novas operações, drenar trabalho, parar DMA e coordenar as CPUs.
   Preservar o diagnóstico até a última mensagem. Se faltar um requisito,
   explicar a recusa antes de desmontar o terminal sempre que possível.
3. Registrar o método escolhido, limites de espera e razão de cada alternativa.
   Não escrever em portas truncadas ou em controlador legado ausente ou ocupado.
   Uma parada de emergência deve ser identificada como tal.
4. **Aceite.** Usar registros simulados para provar a ordem e a ausência de
   escritas indevidas. Injetar registros incompletos, método ausente, resposta
   tardia e pedido duplicado. No QEMU observar novo boot após `restart` e
   desligamento após `shutdown` pelo monitor externo. Repetir na etapa 16
   com retorno ao GRUB e confirmação física de desligamento no fim da sessão.
   Silêncio na COM sozinho não confirma nenhuma das duas ações.
5. Repouso de CPU e custo de acordar entram na etapa 14. Suspender a máquina
   inteira e restaurar cada driver requer outra campanha de validação.
6. **Revisão após a primeira produção no i9.** A cada partida, descobrir
   os serviços UEFI, conferir os dados ACPI e consultar as
   [exceções por modelo](REINICIO-X86.md). Quando o caminho ACPI estiver
   incompleto, verificar se o firmware oferece uma alternativa válida
   para a mesma ação. Registrar em separado os modelos reconhecidos,
   os ensaios em VM e as máquinas físicas testadas.

### 08. Isolar as controladoras USB

**Motivo.** Há espaço para descobrir várias controladoras, mas parte do estado
de DMA ainda é única. Uma confirmação atrasada pode atingir a conexão errada.

1. Em `xhci.c` e `xhci_dma.c`, dar a cada controladora seus próprios anéis,
   interrupções, filas, conexões e prazos de reset. Reservar trabalho de
   atendimento e tratar fila cheia sem perder a pendência.
2. Relacionar resposta a controladora, comando emitido, conexão e geração.
   Um reset invalida respostas antigas. Preservar o atendimento da vizinha.
3. **Aceite.** Duas controladoras com conexão 1, confirmações para 1, 2 e 63,
   erro, atraso, duplicação, fila cheia e travamento no reset. A outra
   controladora permite digitar e consultar o motivo da falha pelo terminal.

### 09. Manter o teclado certo funcionando

**Motivo.** Desconectar um teclado com Shift pressionado pode alterar o que
o segundo digita. A origem precisa acompanhar a tecla até o consumidor.

1. Separar transporte xHCI, identificação USB, relatório HID, estado físico
   e tradução pelo terminal. Conservar origem e geração na fila. Soltar apenas
   as teclas do aparelho retirado e descartar respostas de uma ligação antiga.
2. Alinhar PS/2 e USB para navegação, repetição e modificadores. Observar
   filas cheias e perdas por etapa, inclusive durante uma janela modal.
3. **Aceite.** Dois teclados por hub, remoção segurando Shift, reconexão e
   repetição durante atividade. Conferir texto e navegação com Home, End,
   Page Up e Page Down no shell e no TASKMAN. Repetir em controladoras distintas.

### 10. Manter uma saída de emergência

**Motivo.** Preciso descobrir onde o sistema parou mesmo se vídeo, USB ou
armazenamento falharem. Uma falha antes de uma entrada segura exige um
diagnóstico de saída e uma parada controlada.

1. Definir o mínimo necessário para entrar em modo de diagnóstico. Reutilizar
   o terminal com os dispositivos disponíveis para consultar `mem`, `cpu`,
   `pci`, estado dos drivers e último erro. Reservar memória para essas consultas.
2. Distinguir falha deste boot, registro anterior oferecido pelo firmware
   e causa desconhecida. Ler o registro anterior com limites, sem apagá-lo.
3. **Aceite.** Simular falhas isoladas e combinadas, registro válido, ausente
   e truncado. Testar sem disco após a carga e sem uma controladora. Verificar
   saída serial quando não houver tela e RX somente no laboratório.

### 11. TASKMAN V2 — mostrar o que a tarefa está fazendo

**Motivo.** Ver `Any` não diz em qual CPU a tarefa está rodando. Ver uma
tarefa dormindo também não explica o que ela está esperando.

1. Em `scheduler.c`, `task_metrics.c` e `task_format.c`, obter uma fotografia
   consistente por identidade e geração. Separar CPU em execução, última CPU
   e CPUs permitidas. Mostrar classe, estado, motivo da espera, último progresso
   comprovado e idade da observação. Explicar quando o dado não está disponível.
2. Evitar percorrer a lista inteira para cada linha. Coletar com trabalho
   limitado e desenhar fora das travas. Se a tarefa mudar durante a leitura,
   sinalizar a mudança. Preservar seleção e navegação ao ordenar ou paginar.
3. **Aceite.** Fixar, migrar, bloquear, acordar e encerrar uma tarefa durante
   atualizações. Reutilizar o identificador e comprovar que a nova geração
   não herda os dados antigos. Comparar com eventos reais do escalonador.

### 12. TASKMAN V2 — ver a memória mudar ao vivo

**Motivo.** A estimativa `MEM~` da primeira versão inclui estruturas e pilha
de tamanho fixo. William quer abrir o monitor uma vez e enxergar o consumo
subir e cair enquanto a máquina continua trabalhando.

1. Mostrar **uso atual, diferença desde a última leitura e pico** por tarefa,
   separando custo fixo e alocações vivas. Atualizar também RAM livre, memória
   em uso, heap, reservas e memória aguardando devolução. Mostrar a unidade,
   o intervalo e a idade da leitura. Identificar dados parciais.
2. Registrar o dono ao alocar. Descontar do dono correto quando outra CPU
   ou tarefa liberar. Tratar realocação, falha, cache, DMA, memória compartilhada
   e objetos que sobrevivem ao criador. Não somar a mesma página ao heap e
   ao total como dois consumos. Distinguir devolução ao heap de devolução à RAM.
3. **Prova visível.** Manter o monitor aberto. Uma tarefa reserva 64 KiB,
   depois mais 128 KiB, libera os 64 KiB e por fim os 128 KiB. Segurar cada
   estado por pelo menos duas atualizações. O adicional solicitado deve seguir
   **0 → 64 → 192 → 128 → 0 KiB**. O pico adicional foi 192 KiB. Uma tarefa
   de controle permanece estável. Conferir cada quadro e os contadores de origem.
4. **Aceite.** Repetir sob carga, com liberação cruzada, término, reutilização
   do identificador e pouca memória. Medir com monitor fechado e aberto o
   custo de coleta, desenho, CPU, memória temporária, pausas, atualizações
   perdidas e impacto na entrada. Publicar o pior caso e o p99, tempo dentro
   do qual terminaram 99% das observações. Proibir crescimento por atualização.

### 13. Medir a demora de uma tecla e o trabalho que fica para trás

**Motivo.** Uma carga pode acabar mais cedo e ainda deixar algumas teclas
esperando mais. O tempo total do teste não revela onde isso aconteceu.

1. Acompanhar um evento desde interrupção ou consulta periódica, atendimento
   adiado, fila, despertar, execução, tradução e escrita final no framebuffer.
   Separar repetição, PS/2 e USB. A última escrita mede entrega ao vídeo.
   Saber quando o pixel apareceu fisicamente exige uma medição externa.
2. Correlacionar as pausas com interrupções desabilitadas, travas, invalidações
   remotas de TLB e manutenção de cache. Registrar quantidade, mediana, p99,
   máximo, perdas e custo da instrumentação com relógio validado entre CPUs.
3. Sob rajadas de temporizadores e comandos curtos, fixar entrada e manutenção
   em CPUs distintas. Medir maior espera de tarefas prontas, pilhas pendentes,
   ritmo de coleta e tempo para voltar à base. Comparar RAM livre e maior
   trecho contíguo com e sem fragmentação. Preservar espaço para diagnóstico.
4. **Aceite.** Reconciliar cada evento, sem sumiço nem duplicação. Mostrar
   progresso de fundo e recuperação após a rajada. Corrigir a causa medida
   e comparar cenários iguais. Publicar regressões e o resultado real diante
   da referência de 50 µs da C16, inclusive quando excedida.

### 14. Descobrir o custo de cada CPU adicional

**Motivo.** Um núcleo a mais pode ajudar no cálculo e aumentar o tempo de
coordenação. Um único nó de memória não permite medir acesso remoto real.

1. Variar separadamente CPUs, tarefas e memória. Comparar 1, 4 e 24 CPUs e
   cruzar limites em 33, 65 e 129 com recursos admitidos. Medir travas,
   avisos entre CPUs, filas, memória fixa e custo de consultar estoques vazios.
   Testar os limites maiores também em C sem reduzir a capacidade do kernel.
2. Repetir em dois e quatro nós virtuais com distâncias invertidas. Controlar
   afinidade, origem real das páginas, conjunto de dados, aquecimento, caches,
   migrações e quedas para outro nó. Validar descrições Intel e AMD.
3. Preparar medições separadas de núcleo P, E, irmãos SMT, origem e destino da
   migração, repouso e retomada. Usar cargas curtas e longas, com e sem vizinho
   ocupado. Manter o período LAPIC de 1 ms e os pesos atuais.
4. **Aceite local.** Explicar as diferenças de custo e provar a escolha do nó
   em ambiente controlado. A medição de capacidade híbrida e da memória
   fisicamente remota fica identificada para a etapa 16.

### 15. Congelar e reproduzir a versão em software

**Motivo.** Testar uma imagem e levar outra ao i9 deixaria a prova incompleta.

1. Congelar revisão, configuração, compilador, leitores, geometria de CPU,
   RAM e nós. Conferir recursos disponíveis. Construir imagens separadas
   de produção e de laboratório com o Makefile raiz, registrando seus hashes.
2. Repetir provas do C real, sanitizadores aplicáveis, controles que precisam
   falhar, boot, PCI, duas controladoras, emergência, monitor, latência,
   pressão, SMP e NUMA. Incluir CPU única, SMP e topologias multinó em QEMU.
3. **Aceite.** Reabrir o pacote em pasta nova sem acesso aos originais,
   conferir integridade e recalcular o resultado dos registros brutos.
   Identificar as imagens exatas liberadas para hardware. Uma mudança de
   código reabre os testes afetados e exige nova integração.

### 16. Testar no i9 com KVM e depois diretamente no hardware

**Resultado de 31/12/2026.** William limitou a bateria do i9 a três
reinícios automáticos. Os três retornos e a [produção com teclado
local](HARDWARE.md#30-produção-com-teclado-local) passaram. A série
cobriu SMT e P ↔ E uma vez cada. Os itens 4 e 5 abaixo preservam os
critérios para a comparação completa e para a prova física multinó.
A [revisão de energia](HARDWARE.md#31-desligamento-no-i9) confirmou o
desligamento físico por UEFI na PRIME Z690-A. Os três reinícios acima
pertencem à imagem anterior. A [C17](HARDWARE.md#33-aceite-da-versão-05)
confirmou o retorno ao GRUB e o desligamento na versão 0.5.

**Motivo.** O emulador não responde o que as duas MCFG reais descrevem,
quanto custa migrar entre núcleos diferentes ou se o teclado sobrevive
ao comportamento elétrico da placa.

1. **Pedir autorização ao William e aguardar a confirmação antes de iniciar.**
   Só então avisá-lo para iniciar o sistema hospedeiro do i9 e conectar a COM.
   Registrar firmware, CPU, topologia, memória, portas, tabelas ACPI brutas,
   dispositivos e as duas MCFG. Comparar faixas, conteúdo e decisões do
   HobbyOS com a coleta de referência. Rodar também os candidatos em KVM no i9.
2. Identificar a mídia de laboratório, preservar seu conteúdo e conferir por
   releitura os arquivos preparados. Preservar discos internos e ordem de boot.
   Combinar cada reinício com William e confirmar GRUB e identidade da imagem
   pela captura. Parar a sequência se uma etapa falhar.
3. **Bare metal.** Conferir as 24 CPUs lógicas e 16 núcleos esperados, relógio,
   tabelas, PCI, recuperação USB com teclado independente, emergência, monitor
   aberto durante alocações e liberação, digitação sob carga e retomada.
   Finalizar em produção com teclado local, `mem`, `cpu` e `pci`, serial só TX.
4. Comparar pelo menos três pares intercalados por carga nas mesmas condições.
   Registrar temperatura, frequência, afinidade, migração, tempo de resposta e
   vazão. Distinguir regressão, ganho e resultado inconclusivo. Não deduzir pesos
   de escalonamento apenas da letra P ou E.
5. **Aceite físico separado.** O i9 da C16 expôs um nó de compatibilidade.
   Se isso se repetir, marcar a prova multinó física como pendente e executá-la
   em hardware com pelo menos dois nós reais. Fixar CPU, alocar páginas no nó
   local e no remoto, verificar origem antes e depois e inverter o sentido.
   Registrar separadamente KVM no i9, i9 direto e multinó físico. Só declarar
   o ciclo completo quando as provas exigidas estiverem documentadas.

### C17. Compatibilidade de energia em x86-64 UEFI

**PASS TOTAL em 31/12/2026** · [6/6 operações de `restart` e `shutdown`](VALIDACAO.md#9-aceite-de-restart-e-shutdown)

[Cobertura por caso](COBERTURA-ENERGIA.md) · [38 regras por modelo](REINICIO-X86.md)

**Critério de conclusão.** William escolheu duas operações em três ambientes.
O HobbyOS 0.5 voltou ao terminal com todas as CPUs após `restart` e
permaneceu desligado após `shutdown`. O QEMU confirmou os dois pedidos
nas VMs do notebook e do i9. No [i9 físico](HARDWARE.md#33-aceite-da-versão-05),
a COM registrou o retorno e William confirmou o desligamento completo.

**Na versão 0.5**, a escolha de rota inclui reset por memória e PCI,
desligamento clássico e reduzido por portas e memória, repetição limitada
de PM1, sequência CF9 e BIOS legada com verificação própria. A frente 2
detalha os requisitos para liberar o acesso a dispositivos durante a
preparação ACPI.

**Limite da prova.** As VMs desligaram por ACPI S5. Na PRIME Z690-A,
o reinício usou ACPI e o desligamento usou a UEFI. O S5 direto dessa
placa ainda depende da preparação AML da frente 2.

**O que ainda podemos ampliar.** Na PRIME Z690-A, o primeiro mapa de
memória da UEFI excedeu o limite que o kernel usava na época.
Uma segunda placa pode expor outro modelo de registradores ou exigir que o
firmware execute uma preparação diferente. A meta é ampliar, medir e
documentar a cobertura com as tabelas e as medições de cada máquina.
O código continua autoral. Os pontos abaixo orientam as próximas provas
de compatibilidade e os recursos futuros de energia.

1. **Desligamento e reinício.** Identificar as rotas em cada boot e
   expor ao operador as capacidades e as recusas. Ampliar as formas aceitas
   de S5, a preparação AML, os registradores ACPI e a validação UEFI.
   Exercitar indisponibilidade, mudança de estado, conflito de registros e
   falha de uma rota com alternativa funcional. Confirmar o resultado
   externamente. Guardar em separado o que só passou com hardware simulado.
2. **Métodos de firmware e recursos da placa.** Resolver o espaço de nomes
   entre DSDT e SSDTs. Vincular acessos a campos AML a regiões validadas,
   donos e limites de tempo. Confrontar a sequência de preparação do i9
   com uma reprodução isolada antes de liberar efeitos reais. Incluir
   na prova física os controles PM1 em memória e o reset PCI. Conferir
   cada exceção por modelo com dados de firmware e um teste de controle.
3. **Eventos, bateria e temperatura.** Integrar SCI, eventos fixos, GPE
   e controlador embarcado com tratamento de interrupções e trabalho
   adiado. Demonstrar botão de energia, tampa, alimentação externa,
   capacidade de bateria e limites térmicos. Simular sensores ausentes,
   valores expirados e tempestades de eventos. Exibir os dados no terminal.
4. **Consumo e desempenho.** Medir repouso, frequência, tempo de resposta
   e energia antes de oferecer perfis econômico, equilibrado e desempenho.
   Exigir telemetria válida, limites da placa e restauração dos valores
   anteriores em caso de erro. Preservar o relógio, os temporizadores
   locais, a afinidade e o progresso das tarefas.
5. **Suspensão e retomada.** Dar a cada driver uma forma de parar, salvar
   estado e reativar. Testar a reversão de falhas em cada passo, fontes de
   despertar, APs, interrupções, DMA e relógio. Qualificar repouso leve e
   suspensão em RAM por plataforma. Hibernação depende de armazenamento
   persistente e restauração íntegra da imagem.
6. **Comparação final.** Para cada máquina, registrar firmware, capacidades
   vistas no sistema de referência e no HobbyOS e resultado observado de cada operação.
   Separar tabela reproduzida, simulação, VM e hardware. Usar o i9 com
   William para o encerramento físico combinado. Marcar como pendentes as
   provas que dependem de notebook, outra placa ou recurso ausente.
   O aceite de uma combinação não garante compatibilidade universal.

## 4. Como decidir o que vem depois

1. O [quadro de validação](VALIDACAO.md) informa o último resultado reproduzido
   e o que falta. Trabalho em andamento não recebe crédito de etapa concluída.
2. Comparar as decisões do HobbyOS com as tabelas do firmware e as
   medições de referência da mesma máquina. Toda implementação aqui é
   autoral e voltada a x86-64.
3. Este ciclo termina no terminal. Processos isolados, sistema de arquivos
   persistente, rede e novos drivers de vídeo têm critérios próprios no plano
   maior. A interface gráfica continua por último.
