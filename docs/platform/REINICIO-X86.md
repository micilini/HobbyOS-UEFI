# Reinício x86-64 por modelo de máquina

**William, as 38 condições têm uma preferência implementada.** Uma prioriza
a UEFI, uma o controlador 8042, três o registro ACPI, 16 a sequência de
chipset CF9 e 17 a BIOS legada. A preferência só vale quando o hardware
necessário está presente e passa nas verificações. Os 38 casos foram
simulados. A [prova no i9](HARDWARE.md#32-c17-no-i9) usa a política padrão.

## 1. O que essa lista resolve

1. O firmware publica nomes do computador e da placa em tabelas SMBIOS.
   O [carregador](../../bootloader/src/smbios.h) extrai fabricante e modelo
   do computador, fabricante e modelo da placa e versão do BIOS. Nenhum
   número de série entra nas regras.
2. A [política do HobbyOS](../../kernel/src/power/platform_policy.h) usa esses
   dados para reconhecer o modelo. A [sequência de energia](../../kernel/src/power/power_sequence.c)
   confere se o método está disponível. Um nome de máquina, sozinho, nunca
   libera escrita em uma porta.
3. Na serial, `[POWER_FIRMWARE]` informa a política detectada e
   `[POWER] request=restart stage=plan` informa o método escolhido.
   A confirmação vem quando a própria máquina volta ao menu de boot.
4. **O desligamento tem critérios próprios.** Uma preferência de reinício
   deixa `shutdown` intacto. Na [bateria reduzida do i9](HARDWARE.md#29-três-reinícios-automáticos-e-duas-medições-no-i9)
   houve três retornos automáticos ao GRUB por ACPI. A placa indicou a porta
   `0xcf9` e o valor `0x06` na FADT. Isso comprova aquela rota de reinício
   na revisão testada. Na [prova posterior de desligamento](HARDWARE.md#31-desligamento-no-i9)
   o firmware UEFI desligou a máquina com a política padrão. A
   [repetição na C17](HARDWARE.md#32-c17-no-i9) confirmou as duas operações
   com o mesmo kernel de produção.

## 2. Como ler as 38 condições

A [política do HobbyOS](../../kernel/src/power/platform_policy.h) considera
38 condições de identificação. Um computador pode satisfazer mais de uma.
A tabela registra identificadores técnicos e métodos preferidos. A seleção
final depende das verificações da placa descritas na seção 3.

1. Em geral, use o fabricante e o produto do computador. Quando a coluna
   adicional disser **só placa**, use os dois campos da placa-mãe. Quando
   ela indicar uma placa ou versão específica, exija os três campos juntos.
2. Uma busca por trechos pode escolher um modelo diferente. Por exemplo,
   `OptiPlex 7450 AIO` contém `OptiPlex 745`. A tabela atribui a esses
   modelos preferências distintas, ACPI e BIOS, respectivamente.
3. O HobbyOS compara campos completos, distinguindo maiúsculas e minúsculas.
   Ignora espaços ASCII nas extremidades e aceita apenas as famílias
   da seção 4. Campo ausente impede a
   regra que depende dele. Dado sem terminador, caractere inválido, conteúdo
   após o terminador ou preferências conflitantes mantêm `default`.

| Nº | Fabricante | Modelo | Filtro ou identificação comercial | Preferência |
|---:|---|---|---|---|
| 1 | `Acer` | `TravelMate X514-51T` | — | EFI |
| 2 | `Acer` | `AOA110` | Aspire One A110 | 8042 |
| 3 | `ASUSTeK COMPUTER INC.` | `X205TA` | — | ACPI |
| 4 | `ASUSTeK COMPUTER INC.` | `X205TAW` | — | ACPI |
| 5 | `Dell Inc.` | `OptiPlex 7450 AIO` | — | ACPI |
| 6 | `ASRock` | `Q1900DC-ITX` | Só placa | CF9 |
| 7 | `Apple Inc.` | `MacBook5` | Família | CF9 |
| 8 | `Apple Inc.` | `MacBookPro5` | Família | CF9 |
| 9 | `Apple Inc.` | `MacBook6,1` | — | CF9 |
| 10 | `Apple Inc.` | `Macmini3,1` | — | CF9 |
| 11 | `Apple Inc.` | `iMac9,1` | — | CF9 |
| 12 | `Apple Inc.` | `iMac10,1` | — | CF9 |
| 13 | `Certec` | `BPC600` | — | CF9 |
| 14 | `Dell Inc.` | `Latitude E5410` | — | CF9 |
| 15 | `Dell Inc.` | `Latitude E5420` | — | CF9 |
| 16 | `Dell Inc.` | `Latitude E6320` | — | CF9 |
| 17 | `Dell Inc.` | `Latitude E6420` | — | CF9 |
| 18 | `Dell Inc.` | `Precision M6600` | — | CF9 |
| 19 | `Dell Inc.` | `OptiPlex 990` | BIOS de `A00` a `A09` | CF9 |
| 20 | `Dell` | `C6100` | Família PowerEdge | CF9 |
| 21 | `NA` | `ZBOX-CI327NANO-GS-01` | Zotac, fabricante literal `NA` | CF9 |
| 22 | `ASUSTeK Computer INC.` | `P4S800` | Só placa | BIOS |
| 23 | `Hewlett-Packard` | `HP Compaq` | Família | BIOS |
| 24 | `Sony Corporation` | `VGN-Z540N` | — | BIOS |
| 25 | `Dell Inc.` | `Dell DXP061` | — | BIOS |
| 26 | `Dell Inc.` | `Dell DM061` | E520 | BIOS |
| 27 | `Dell Inc.` | `OptiPlex 330` | Placa `0KP561` | BIOS |
| 28 | `Dell Inc.` | `OptiPlex 360` | Placa `0T656F` | BIOS |
| 29 | `Dell Inc.` | `OptiPlex 760` | Placa `0G919G` | BIOS |
| 30 | `Dell Inc.` | `OptiPlex 745` | Placa `0MM599` | BIOS |
| 31 | `Dell Inc.` | `OptiPlex 745` | Placa `0KW626` | BIOS |
| 32 | `Dell Inc.` | `OptiPlex 745` | Qualquer placa | BIOS |
| 33 | `Dell Inc.` | `Precision WorkStation T5400` | — | BIOS |
| 34 | `Dell Inc.` | `Precision WorkStation T7400` | — | BIOS |
| 35 | `Dell Inc.` | `Dell XPS710` | — | BIOS |
| 36 | `Dell Computer Corporation` | `PowerEdge 300/` | Família | BIOS |
| 37 | `Dell Computer Corporation` | `PowerEdge 1300/` | Família | BIOS |
| 38 | `Dell Computer Corporation` | `PowerEdge 2400` | — | BIOS |

## 3. O que já existe e o que falta testar

| Método | Regras | Comportamento do HobbyOS | Próxima prova |
|---|---:|---|---|
| EFI | 1 | `acer-x514-51t` prefere o serviço de reinício UEFI quando validado. | Conferir a preferência numa máquina compatível e a opção habitual quando o serviço estiver ausente. |
| 8042 | 1 | `acer-aoa110` prefere o controlador legado se a FADT indicar sua presença e ele responder livre. | Conferir controlador ausente, ocupado e disponível. Ter um teclado USB conectado independe da presença do 8042. |
| ACPI | 3 | `prefer-acpi` prioriza a FADT inclusive em ACPI reduzido. O reset admite porta de E/S, memória e configuração PCI. | Confirmar que a placa reage ao byte que os testes virtuais já observaram em memória e PCI. |
| CF9 | 16 | `cf9-if-advertised` arma o chipset e pede o reset quando a FADT anuncia `0xcf9` com `0x06` ou `0x0e`. | Conferir a recuperação dos dispositivos após o boot, especialmente o Wi-Fi no Zotac. |
| BIOS | 17 | `legacy-bios-if-present` prioriza a BIOS legada quando o módulo de compatibilidade está presente e o processador de boot pode entrar em modo real. | Repetir a transição numa placa UEFI x86-64 com esse módulo ativo. |

O reset ACPI descrito pela FADT e a sequência direta do chipset em
`0xcf9` exigem decisões e passos de acesso diferentes, mesmo que usem
a mesma porta. O kernel também verifica se a placa usa ACPI reduzido
e se o serviço de reinício do firmware está disponível.

## 4. Famílias aceitas pelo HobbyOS

1. **Apple, linhas 7 e 8.** Aceitar o texto indicado ou uma vírgula seguida
   de um dígito de 1 a 9. Assim, `MacBook5,2` corresponde e `MacBook50,1`
   fica fora.
2. **OptiPlex 990, linha 19.** Exigir a versão completa de `A00` a `A09`.
   `A0`, `A10` e `XA06` ficam fora.
3. **C6100, linha 20.** Aceitar `Dell` ou `Dell Inc.` com o produto
   `C6100` ou `PowerEdge C6100`.
4. **HP, linha 23.** Aceitar `HP Compaq` sozinho ou seguido de um espaço e
   um código alfanumérico com pelo menos um dígito, como `6710b`. Também
   há uma forma com SKU regional, como `6710b (GR680ET#AK8)`.
5. **PowerEdge, linhas 36 e 37.** Aceitar a identificação até a barra ou
   com um a quatro dígitos depois dela.
6. **OptiPlex 745, linhas 30 a 32.** A condição específica da placa e a
   genérica podem coincidir. As duas apontam para o mesmo método. O 7450
   AIO coincide apenas com a linha 5.

## 5. Como conferir a seleção

O [teste em C](../../scripts/power-policy-host.c) verifica a seleção em memória
com entradas sintéticas. Cada compilação executa 1.333 casos, incluindo as
38 condições, campos truncados, sufixos indevidos, identidades contraditórias
e os 256 valores possíveis para o terceiro byte da versão do OptiPlex 990.
Outros 258 controles verificam variantes. O teste percorre oito combinações
de recursos para cada regra, totalizando 304 escolhas pelo sequenciador
real. Para antes de parar qualquer dispositivo. O desligamento conserva a
sua própria política.

Na raiz do repositório, execute o [teste de política](../../scripts/test-power-policy.sh)
com um diretório de saída novo.

```sh
bash scripts/test-power-policy.sh "$(mktemp -d)/politica"
```

As três compilações usam o modo normal, UBSan e ASan. Os resultados cobrem
a decisão de software. Cada confirmação física requer observar a volta ao
boot, conferir o inventário dos dispositivos e registrar o firmware testado.

## 6. Reinício com ACPI reduzido

1. **A placa indica o tipo de ACPI.** A FADT tem um bit chamado
   `HW_REDUCED_ACPI`. A partir da revisão 5 da tabela, esse bit faz o
   HobbyOS priorizar o serviço UEFI, se validado, e pedir reinício a quente.
   Sem o serviço, permanecem os métodos permitidos pela própria placa.
2. **Uma exceção observada na VM.** O firmware
   [OVMF usa o 8042 no reinício a quente](https://github.com/tianocore/edk2/blob/master/OvmfPkg/Library/ResetSystemLib/ResetSystemLib.c#L26-L51).
   Com o 8042 ausente, registramos a escrita de `0xfe` em `0x64`, sem
   evento de reinício. O mesmo kernel voltou ao boot com o 8042 presente.
   Em ACPI reduzido, se os campos OEM da FADT forem exatamente `BOCHS `
   e `BXPC    ` e o bit do 8042 estiver ausente, a
   [política local](../../kernel/src/power/platform_policy.h) seleciona
   reinício a frio pela UEFI. Os espaços fazem parte dos campos de seis
   e oito bytes. A exceção não libera nenhuma porta e não altera o
   desligamento. O nome do fabricante da CPU é irrelevante nessa decisão.
3. **Como conferir.** Consulte `acpi power` no terminal. A serial registra
   `uefi-warm` ou `uefi-reset` e o motivo `platform-preference` ao usar
   essa preferência. O [teste da placa simulada](../../scripts/test-reduced-power.py)
   exige o evento de reset originado pelo convidado e outra partida válida,
   com o mesmo kernel. A simulação usa uma cópia do carregador de teste.
   O [teste de seleção](../../scripts/power-policy-host.c) percorre os 65.536
   valores do campo de arquitetura e altera cada byte dos dois campos OEM.
4. **O que ainda falta.** Comparar o comportamento com outras implementações
   UEFI. Se o firmware receber o pedido e ficar preso, o kernel pode não
   recuperar o controle para tentar outro método. Cada exceção deve indicar
   a identificação exata da plataforma, a falha reproduzida e um controle
   positivo.

## 7. O que precisa existir para usar a BIOS legada

1. O [carregador](../../bootloader/src/legacy_bios.h) consulta o protocolo
   de compatibilidade da [especificação CSM](https://www.intel.cn/content/dam/www/public/us/en/documents/reference-guides/efi-compatibility-support-module-specification-v098.pdf)
   antes de encerrar os serviços de boot. Passa só um sinal no `BootInfo`.
2. No processador de inicialização, o [kernel](../../kernel/src/power/legacy_reset.c)
   verifica o mapa da memória baixa, os dados da BIOS, a tabela de
   compatibilidade, o vetor de reinício e as portas CMOS. Reserva uma
   página separada da usada na partida dos outros processadores.
3. Quando o usuário pede `restart`, o kernel exige o plano ACPI publicado,
   registros e código intactos, portas disponíveis e execução no processador
   de boot. Repete as verificações após a parada dos demais processadores.
   A [transição](../../kernel/src/power/legacy_reset_entry.S) usa um mapa
   privado para sair dos 64 bits e transferir o controle a `F000:FFF0`.
4. Os [testes em C](../../scripts/test-legacy-reset.py) cobrem a decisão.
   O [teste da transição](../../scripts/test-legacy-reset-guest.py) executa
   o assembly real em isolamento com firmware simulado. Exige um sinal do
   modo de 16 bits antes do reset. Essa prova ainda deixa em aberto a
   inicialização completa em placa com BIOS legada. Sem o módulo ou fora
   do processador de boot, permanecem os outros métodos admitidos.
