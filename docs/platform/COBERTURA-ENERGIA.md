# Até onde chegam `shutdown` e `restart`

**William, a versão 0.5 passou nos três ambientes.** Na PRIME Z690-A,
o [reinício pela ACPI trouxe as 24 CPUs de volta](HARDWARE.md#33-aceite-da-versão-05).
A UEFI desligou o computador. A revisão `5339ef1` repetiu as duas rotas
[observadas em `31192a6`](HARDWARE.md#32-c17-no-i9). As duas VMs
reiniciaram pela ACPI e desligaram por ACPI S5.

**O foco é a compatibilidade com placas x86-64.** O HobbyOS usa código
próprio para decidir, preparar e executar os pedidos. As 38 regras por modelo já
participam da escolha de rota, mas uma tabela de nomes sozinha não resolve
a preparação específica de cada placa.

| O que William pode afirmar | Onde foi demonstrado |
| --- | --- |
| O HobbyOS 0.5 reiniciou e desligou no i9 físico e nas duas VMs. | [Seis operações na mesma versão de produção](VALIDACAO.md#9-aceite-de-restart-e-shutdown). |
| A versão 0.5 reconhece as cinco preferências de reinício presentes nas 38 regras e pode executar cada método quando há suporte. | [Identificações simuladas e teste dos mecanismos](REINICIO-X86.md). |
| O kernel consegue trocar de rota se o pedido anterior não desligou a máquina ou o firmware devolveu o controle. | [QEMU e testes em C](VALIDACAO.md#c17-compatibilidade-de-energia). |
| Ainda é preciso ampliar a preparação de desligamento para placas que dependem de programas do firmware. | A seção 4 mostra os efeitos observados nas tabelas do i9. |

## 1. Como ler esta comparação

O ponto de partida é o HobbyOS em `7d1d9d3`. A [bateria de máquinas
virtuais](#7-provas-em-máquina-virtual) mede os avanços desde então.
A análise cobre os dois comandos em máquinas x86-64 com UEFI. O [registro de
validação](VALIDACAO.md#c17-compatibilidade-de-energia) identifica cada
versão que passou por testes. A tabela abaixo indica como comprovar
as diferenças encontradas na revisão de partida.

| Prioridade | Situação | Prova que interessa |
| ---: | --- | --- |
| 1 | A placa aponta para um registro de reinício fora das portas de E/S. | Identificar a origem e escrever só o byte autorizado. Recusar um endereço que mude ou coincida com outro recurso. |
| 2 | A primeira rota não funciona. | Observar o próximo método, o tempo de espera e a volta ao boot ou a perda de alimentação. |
| 3 | O desligamento ACPI precisa executar instruções da placa. | Reproduzir a preparação do i9 com dispositivos simulados e conferir cada efeito antes de liberar acesso real. |
| 4 | A placa usa ACPI reduzido ou registra o controle de sono em memória. | Conferir a prioridade do firmware e o destino de cada escrita quando a UEFI estiver indisponível. |
| 5 | O modelo ou chipset pede um tratamento especial. | Comparar dois modelos quase iguais e provar que a exceção só afeta o alvo previsto. |
| 6 | Um dispositivo, uma interrupção ou outra CPU ainda trabalha. | Demonstrar a recuperação antes do compromisso de parada e ausência de atividade indevida depois dele. |
| 7 | O kernel já entrou em pânico ou o ambiente não é um PC UEFI convencional. | Testar o caminho de emergência e a plataforma exata em separado. |

**Para conferir no terminal**, execute `acpi power`. A consulta mostra o
que o firmware anunciou. O código posterior à revisão de partida também
identifica os descritores de reinício em memória e PCI. A presença de um
descritor válido ainda exige a conferência do dispositivo. A serial mostra
o método escolhido quando o usuário pede a transição.

## 2. Reinício por porta, memória e configuração PCI

A FADT é a tabela em que a placa descreve o registro de reinício.
O leitor confere a revisão da tabela e o bit de suporte.
Desde a revisão 2, se o bit 10 das opções da FADT estiver ligado, o
endereço pode descrever uma porta de E/S, um registro de dispositivo
em memória ou a configuração de uma função PCI. O
[formato ACPI](https://uefi.org/specs/ACPI/6.6/05_ACPI_Software_Programming_Model.html)
especifica oito bits e deslocamento zero para o registro.

1. **Porta.** O [leitor do HobbyOS](../../kernel/src/acpi/sleep.c) já
   conferia o tamanho da tabela, o valor e conflitos com outros controles.
   No i9 a placa declarou a porta `0xcf9` e o valor `0x06`. Se um
   firmware declarar uma porta com formato inconsistente, é preciso
   registrar o caso antes de considerar uma exceção específica.
2. **Memória de dispositivo (MMIO).** A revisão inicial só tratava portas.
   O [novo caminho MMIO](../../kernel/src/power/reset_mmio.c) verifica
   a origem física, exige uma página de dispositivo indicada pela UEFI
   e rejeita o uso da RAM ou de um registro já ocupado. O mapeamento é
   preparado antes de parar as CPUs. A leitura do próprio byte pode ter
   efeito, então a conferência usa a descrição do recurso.
3. **Configuração PCI.** O [novo caminho PCI](../../kernel/src/power/pci_reset.c) usa segmento
   zero, barramento zero, dispositivo, função e posição do byte. A
   [conferência do destino](../../kernel/src/drivers/pci.c) usa o mesmo
   inventário de `pci`.
   Um teste deve trocar a identidade da função entre a preparação e a
   escrita e mostrar que o segundo dispositivo ficou intacto.

## 3. Se o pedido não surtir efeito

1. **Reinício normal.** Na revisão inicial, o
   [HobbyOS](../../kernel/src/power/power_sequence.c)
   tentava cada método uma vez e exigia que a placa anunciasse o 8042 e
   ele respondesse livre. Um teclado USB funciona sem esse controlador.
   Na revisão de fontes `4e9469e664264387`, o HobbyOS admite uma segunda
   rodada se o primeiro método foi o registro ACPI em porta. Antes de
   repetir, confere novamente o plano e o relógio. Cada tentativa pelo
   8042 permite até dez pulsos. Na revisão `1b41315413f662ed`, a segunda
   tentativa também vale se a UEFI devolver o controle ou se a BIOS
   recusar a entrada antes do primeiro pedido ACPI. A espera entre
   leituras ocupadas do 8042 é de dois microssegundos.
   O HobbyOS preserva o limite de 100 mil consultas. Se o relógio
   falhar, o controlador ainda precisa indicar que está livre.
   O reset em memória ou PCI e a solicitação
   de sono no ACPI reduzido são únicos. A seção 4 explica a repetição
   separada do desligamento clássico. A [espera do HobbyOS](../../kernel/src/power/power.c)
   tem limite de 500 ms e limite de leituras. Pode terminar antes dos 500 ms.
2. **Retorno inesperado.** O contrato de
   [`ResetSystem` da UEFI](https://uefi.org/specs/UEFI/2.11/08_Services_Runtime_Services.html)
   prevê que a chamada encerre a execução. Na revisão inicial, se o firmware
   devolvesse o controle, o HobbyOS registrava a falha e parava. Na
   [sequência atual](../../kernel/src/power/power_sequence.c), se a UEFI
   era a primeira escolha e retorna, o kernel pode revalidar o plano e
   tentar outra rota sem chamar o firmware de novo. Se o firmware travar
   dentro da chamada, o kernel pode nunca recuperar o controle.
3. **Último recurso de reinício.** Com as CPUs auxiliares paradas e o
   plano reconferido, o kernel pode provocar uma [falha tripla
   x86](../../kernel/src/power/x86_reset.h). O processador deixa de
   conseguir tratar a exceção. A resposta da placa determina se ocorre
   um reset. Essa tentativa é exclusiva de `restart`.
4. **Resultado final.** Um `restart` precisa de uma segunda partida
   identificada. Um `shutdown` exige confirmação externa do desligamento.
   Trocar desligamento por reinício ou interpretar o silêncio da serial como
   sucesso invalidaria a prova.

## 4. O que falta para desligar o i9 diretamente pela ACPI

O [pacote de desligamento do i9](VALIDACAO.md#2-o-que-o-i9-informa)
contém os valores 7 e 0. O método `_PTS` executa operações de hardware.
A DSDT também usa `MPGN` numa condição relacionada a `PEG3`. Essa
condição é separada da chamada a `_PTS`. O [leitor estático do HobbyOS](../../kernel/src/acpi/aml_static.c)
aceita caminhos cuja preparação consegue demonstrar sem efeitos externos.
Por isso a máquina usou a UEFI.

1. **Preparar o firmware.** A análise da transição para S5 deve cobrir
   a notificação `_TTS(5)`, a preparação `_PTS(5)` e a indicação de estado
   `_SST`, conforme os métodos disponíveis. Também é preciso investigar
   quais placas exigem preparação antes de reiniciar. A etapa final de
   `restart` continua sendo um pedido de reinício.
2. **Controlar os efeitos.** O [ensaio externo com o
   ACPICA](../../scripts/observe-s5-preparation.py) permite consultar as
   tabelas salvas com regiões simuladas. Serve de referência para conferir
   a execução autoral. O HobbyOS ainda precisa resolver os nomes entre
   tabelas, conferir as regiões usadas pelos métodos, limitar a execução
   e registrar os acessos de cada ramo. Os valores simulados podem mudar
   o ramo escolhido pelo firmware.

   Nas tabelas salvas do i9, o ACPICA encontrou `_S5 = (7, 0, 0, 0)`
   e não encontrou `_TTS` ou `_SI._SST`. Na simulação de `_PTS(5)`,
   sete chamadas diretas e três indiretas produziram sete leituras e
   13 escritas em memória, oito acessos a portas de E/S e 13 acessos à
   configuração PCI. Os dois conjuntos de tabelas deram a mesma contagem.
   Houve quatro diagnósticos de carga ligados a nomes USB. O teste ocorreu
   fora do kernel, com regiões simuladas e sem executar `_INI`. Esses
   números não autorizam repetir as escritas no i9.

   O avaliador autoral da versão 0.5 resolve também laços finitos, operações
   aritméticas e alterações de variáveis locais nos métodos aceitos.
   Aceita até sete argumentos inteiros por rotina auxiliar. Uma chamada
   usada como parte de uma expressão pode devolver o resultado de um
   único `Return` puro. A DSDT do i9 chama `D8XH` com dois argumentos.
   Agora o avaliador entende essa quantidade de argumentos. O acesso
   a campos de hardware dentro da rotina ainda exige suporte. Ele recusa
   laços sem limite demonstrável, divisão por zero, valores dependentes da
   largura do inteiro e acessos a hardware sem um executor próprio.
3. **Ordenar os eventos.** A sequência ACPI clássica precisa tratar os
   eventos de despertar e definir o tipo de sono antes de habilitar a
   transição. O HobbyOS limpa o [indicador de
   despertar](../../kernel/src/power/wake_status.h) em portas validadas
   ou em [registradores de memória](../../kernel/src/power/pm1_mmio.c).
   Os bancos A e B podem usar espaços diferentes. As partes em memória
   ficam reservadas como um conjunto antes do primeiro acesso. O kernel
   escreve apenas no indicador de despertar e preserva a palavra vizinha
   que habilita os eventos.
   Se ainda estiver executando, aguarda pelo menos dez segundos medidos
   pelo HPET, revalida a placa e o controle e repete uma vez o pedido PM1.
   Preserva os tipos definidos pela placa e evita limpar eventos duas vezes.
   Se o relógio falhar, pula essa repetição. A gestão completa dos
   eventos ACPI requer identificar seus donos, esvaziar
   o trabalho pendente e definir quais fontes podem acordar a máquina.

## 5. ACPI reduzido e UEFI

O [carregador](../../bootloader/src/starter.c) verifica se o firmware
mantém `ResetSystem` após a saída dos serviços de boot. O
[kernel](../../kernel/src/power/efi_reset.c) valida a entrada e prepara o
mapa usado na chamada. Presença da UEFI e serviço utilizável são duas
condições distintas.

1. **Reinício.** A [política de modelos](REINICIO-X86.md) considera
   exceções antes da preferência pelo reinício a quente via UEFI em
   ACPI reduzido. No [QEMU sem 8042](REINICIO-X86.md#6-reinício-com-acpi-reduzido),
   o HobbyOS precisou de uma exceção específica para voltar a frio.
2. **Desligamento.** A [política do HobbyOS](../../kernel/src/power/power.c)
   prefere o desligamento UEFI no hardware reduzido quando o serviço
   está pronto. A alternativa usa dois registros de oito bits em portas
   de E/S ou [memória de dispositivo](../../kernel/src/power/sleep_mmio.c).
   É possível ter o controle em memória e o estado em porta ou o inverso.
   Os dois destinos passam pela verificação antes da primeira escrita.
   Se faltar uma página de memória, o kernel também preserva a porta.
3. **Atualizações de firmware.** Uma atualização pendente pode exigir
   um modo específico de reinício. Essa decisão depende de suporte ao
   envio de atualizações pela UEFI.

## 6. Modelos, drivers e recuperação

1. **Identificar um modelo e executar a correção são provas diferentes.**
   Entre as [38 condições de identificação](REINICIO-X86.md#2-como-ler-as-38-condições),
   16 indicam a sequência direta do chipset em `0xcf9` e 17 indicam BIOS
   legada. O reset ACPI observado no i9 comprova só a operação indicada
   pela FADT. Para a sequência direta, o HobbyOS exige
   a [regra de modelo](../../kernel/src/power/platform_policy.h), a porta
   validada na FADT e um dos valores previstos, `0x06` ou `0x0e`.
   Para a [BIOS legada](REINICIO-X86.md#7-o-que-precisa-existir-para-usar-a-bios-legada),
   o carregador detecta o módulo de compatibilidade. O kernel comprova
   separadamente a presença da ROM e do vetor antes de entrar no modo real.
   A rota requer o processador de inicialização. Não há migração automática
   para ele nesta versão.
2. **Parar a máquina.** A [parada SMP do HobbyOS](../../kernel/src/power/power_smp.c)
   usa o contador HPET para limitar a espera. O i9 comprovou a parada da xHCI,
   do DMA e de 23 CPUs auxiliares. A inclusão de armazenamento e rede
   exigirá que cada driver consiga parar e desfazer uma preparação
   interrompida. Uma placa sem HPET precisa de outro relógio qualificado.
3. **Emergência e plataformas especiais.** O [pânico do HobbyOS](../../kernel/src/core/panic.c)
   tem caminho próprio, incluindo CF9 e falha tripla. Em `8223d90a8aecc23f`
   esse caminho ainda acessava CF9 sem qualificar o chipset. Na 0.5 o
   pânico só envia o byte ACPI publicado para CF9, restrito aos valores
   `0x06`, `0x0e` e `0x0f`. A falta de um plano válido elimina essa escrita.
   A seleção manual do método e o reinício por interfaces específicas
   de hipervisores exigem implementação e ensaios próprios.

## 7. Provas em máquina virtual

Os testes usaram QEMU/KVM, placa Q35, quatro CPUs virtuais, entrada pelo
teclado USB e kernel com serial apenas para saída. Cada reinício exigiu
um evento `RESET` gerado pelo convidado, outra partida identificada e
resposta a `mem` e `cpu`. Cada desligamento exigiu `SHUTDOWN` gerado
pelo convidado. A imagem e as alterações de cada ensaio são conferidas
separadamente.

| Ensaio | VMs | Partidas | O que foi observado |
| --- | ---: | ---: | --- |
| 1. [Registro em memória](../../scripts/test-reset-mmio-guest.py) | 2 | 4 | A primeira VM escreveu `0xa6` em um único byte do bloco de teste de 1 MiB. A segunda recebeu a mesma FADT sem a região de dispositivo declarada pela EFI. Nenhum byte mudou. Ambas reiniciaram pela UEFI. |
| 2. [Configuração PCI](../../scripts/test-pci-reset-guest.py) | 1 | 2 | A escrita de um byte chegou a `0000:00:11.3`, posição `0x91`, valor `0xa5`. A função simulada permaneceu ativa e o kernel reiniciou pela UEFI. |
| 3. [Retorno da chamada EFI](../../scripts/test-firmware-return.py) | 2 | 3 | Uma porta exclusiva do teste confirmou o tipo de pedido recebido. Após o retorno simulado, o reset ACPI em `0xcf9` trouxe o sistema de volta. Na outra VM, o S5 clássico em `0x604` desligou o convidado. |
| 4. [Último recurso x86](../../scripts/test-terminal-reset.py) | 1 | 2 | Sem as portas disponíveis na escolha inicial e após o retorno simulado da EFI, a serial registrou a falha tripla. O KVM registrou uma única saída de código 8 e o QEMU confirmou o reinício. |
| 5. [Porta do chipset](../../scripts/test-chipset-restart.py) | 3 | 6 | Com Dell Latitude E5420 simulado e valor ACPI `0x06`, o QEMU registrou `0x02` e `0x06` em `0xcf9`. Com o nome E5420X ou o valor original da FADT, houve uma única escrita ACPI. |
| 6. [Controlador 8042](../../scripts/test-keyboard-reset.py) | 3 | 6 | O Acer AOA110 simulado enviou um pulso `0xfe` ao controlador disponível. O mesmo modelo sem 8042 e o modelo fictício AOA1100 com 8042 usaram o reset ACPI e enviaram zero pulsos ao controlador. |
| 7. [Serviço de firmware indisponível](../../scripts/test-no-reset-service.py) | 2 | 3 | Sem `ResetSystem`, registro ACPI ou 8042, o reinício recorreu à falha tripla. Na outra VM, com S5 incompleto, `shutdown` foi recusado. O sistema manteve o teclado e respondeu a `pci`, `mem` e `cpu`. |
| 8. [ACPI reduzido](../../scripts/test-reduced-power.py) | 4 | 6 | O kernel de produção desligou pela UEFI sem escrever nos controles de sono. Reiniciou a frio sem 8042 e a quente com 8042. Ao inverter a preferência em uma cópia de teste, o QEMU registrou `0x80` em `0xa41`, depois `0x20` em `0xa40`. As escritas ficaram sem efeito e a UEFI desligou a VM. |
| 9. [Repetição do reset ACPI](../../scripts/test-restart-retry.py) | 2 | 4 | Com a tabela original, o registro ACPI reiniciou a VM. Com o mesmo kernel e o endereço da FADT apontado para uma porta de teste, o QEMU mediu duas escritas de `0x0f` em `0xa43`. A UEFI reiniciou a VM com `0x06` em `0xcf9`. |

**Identificação das imagens.** O ensaio 2 usou as fontes
`8b14d374e635dbf4`. Os ensaios 1 e 3 a 7 partiram de `4e9469e664264387`
e os ensaios 8 e 9, de `8223d90a8aecc23f`. As 20 máquinas e 36 partidas
somam provas em três revisões. Nos ensaios 1, 2, 5, 7, 8 e 9, um
carregador de teste permite simular as tabelas e os dados de boot
necessários ao caso. O ensaio 6 usa a imagem original e varia a placa
simulada. As áreas de teste dos ensaios 1 e 2 recebem a escrita e permitem
observar a alternativa. O efeito de reset dessas áreas ainda depende de
uma placa que execute o pedido.

**Identificação das falhas simuladas.** Os ensaios 3 e 4 alteram uma
cópia isolada da última chamada da ponte para a EFI. A troca de pilha e
de mapa é executada pelo kernel. No ensaio 3, o reinício
(`f42b113156cd9915`) usa a preferência do Acer TravelMate X514-51T.
O desligamento (`265c70deb89a3eb8`) também simula uma preferência pela
EFI, exclusiva do teste. No ensaio 4 (`822e29555b38dda8`), a cópia
oculta as portas na seleção inicial. A confirmação combinou a saída
`KVM_EXIT_SHUTDOWN` do processador virtual
com o [tratamento desse evento pelo QEMU](https://github.com/qemu/qemu/blob/v8.2.2/accel/kvm/kvm-all.c).
Esse nome interno do KVM também aparece quando a VM reinicia.

**Controle das tentativas.** No ensaio 8, a cópia `54218588424cdb9b`
remove apenas a preferência automática pela UEFI no desligamento com
ACPI reduzido. No ensaio 9, a releitura da serial conferiu tanto a
sequência completa quanto a quantidade prevista de cada registro. Nos
dois perfis, rejeitou quatro alterações deliberadas, uma de cada vez.
Foram elas a omissão de uma linha, a duplicação, a inversão de ordem e
a perda de um dos dois caracteres que encerram a linha.

### Revisão integrada do HobbyOS 0.5

Com as [fontes de produção `22e920d78c96b6d4`](VALIDACAO.md#6-verificações-do-hobbyos-05)
repetimos os nove ensaios acima e acrescentamos duas provas de desligamento.

10. **[Placa que demora a desligar](../../scripts/test-sleep-retry.py).**
    O kernel fez uma segunda solicitação PM1. O intervalo medido entre as
    tentativas foi de pelo menos 10,000006877 segundos. Com a porta
    de teste inerte, a UEFI completou o desligamento.
11. **[Registros reduzidos em memória](../../scripts/test-sleep-mmio-guest.py).**
    Os ensaios separam controle e estado na mesma página ou em duas
    páginas. Na cópia que exercita o caminho alternativo, a VM registrou
    a limpeza do indicador de despertar e o pedido de sono no dispositivo
    simulado. A UEFI completou o desligamento. Uma placa real ainda
    precisa confirmar o efeito elétrico desses registros.

Com as consultas, recusas, provas clássicas e UEFI em dois carregadores,
foram 46 sessões e 72 partidas em 17 grupos. A identificação do kernel de
produção aparece em 35 sessões e 55 partidas. As outras 11 sessões e 17
partidas usaram cópias com alterações deliberadas para exercitar falhas
ou escolhas de rota. Mesmo com o kernel de produção, alguns ensaios
substituem tabelas do firmware. As seis VMs da ponte para BIOS legada
ficam fora dessa contagem.

### Nova prova com controles clássicos e mistos

Na [revisão de fontes `1b41315413f662ed`](VALIDACAO.md#7-revisão-dos-caminhos-mistos-e-do-pm1-em-memória),
a bateria foi refeita do início. Os resultados abaixo substituem os totais
anteriores na avaliação dessa revisão.

| Caso de desligamento | O que a VM comprovou |
| --- | --- |
| [Controle e estado em memória, PM1 clássico](../../scripts/test-pm1-mmio-guest.py) | O kernel marcou somente o bit de despertar e ativou a transição. O dispositivo simulado consumiu o primeiro pedido. A segunda tentativa ocorreu depois de pelo menos 10,000447114 segundos. A UEFI desligou o convidado. |
| Controle presente e página de estado ausente | A região de teste de 1 MiB permaneceu intacta. A UEFI desligou o convidado. |
| [Controle em porta e estado em memória, ACPI reduzido](../../scripts/test-sleep-mmio-guest.py) | Ao exercitar a alternativa, houve uma escrita de `0x80` na memória e uma de `0x20` na porta `0xa40`. |
| Estado em porta e controle em memória, ACPI reduzido | A porta `0xa41` recebeu `0x80` e a memória recebeu `0x20`. Nos dois sentidos, retirar a página necessária impediu também a escrita na porta. |

**Resultados em 18 grupos de energia.** Foram 54 sessões e 80 partidas.
O kernel de produção aparece em 41 sessões e 61 partidas. As outras 13
sessões e 19 partidas usam versões de teste com falhas ou preferências
induzidas. Todas as partidas mantiveram a serial de produção sem entrada.
O caso PM1 usa o kernel de produção com tabelas fornecidas pelo carregador
de teste. A prova do par reduzido inverte a preferência pela UEFI em uma
cópia de laboratório. O desligamento por um chipset físico que implemente
esses registros continua sem confirmação.

## 8. Critério de conclusão

O aceite da C17 cobre o retorno ao terminal e o desligamento completo
naquelas três configurações. As lacunas da tabela da seção 1 orientam
a escolha das próximas placas e dos métodos a implementar.

Para cada rota, registrar separadamente se ela foi identificada, exercitada
com dispositivos simulados, observada em máquina virtual e confirmada em
hardware. Guardar a revisão, o firmware, a origem do registro e cada
tentativa recusada. O [plano de energia](ROADMAP.md#c17-compatibilidade-de-energia-em-x86-64-uefi)
mantém abertas as combinações que ainda dependem de implementação ou de
equipamento. Uma única máquina não permite calcular um percentual de
compatibilidade com todo o parque de PCs.
