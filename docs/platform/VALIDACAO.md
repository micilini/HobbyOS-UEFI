# Validação de boot, dispositivos e tempo de resposta

[Plano e critérios das etapas](ROADMAP.md) · HobbyOS 0.5 x86-64

| Etapa | Resultado | Evidência ou pendência |
| --- | --- | --- |
| 01 | **PASS TOTAL** | `85d709e` · 258 casos hospedados, 13 controles e 3 partidas |
| 02 | **PASS TOTAL** | `1b9320a` · 27 execuções de memória, entrega EFI e 6 partidas |
| 03 | **PASS TOTAL** | `2ed6cd6` · 8 partidas de serial, 6 de regressão e 2 de SMP |
| 04 | **PASS TOTAL** | `93b112b` · inventário ACPI, leitura física no QEMU e 19 partidas |
| 05 | **PASS TOTAL** | `4adea3e` · último barramento, dados PCI contra QEMU e 25 partidas |
| 06 | **PASS TOTAL** | `538ca3e` · recursos, dependências, descoberta de energia e 27 partidas |
| 07 | **PASS TOTAL** | `c3c1d3b` · recuperação USB, DMA, retirada e 30 partidas |
| 07.1 | **PASS TOTAL** | `11340a3` · energia, retomada e 38 partidas |
| 08 | **PASS TOTAL** | `f1f5a3e` · controladoras isoladas, dois teclados e 42 partidas |
| 09 | **PASS TOTAL** | `f8adf17` · entrada por teclado, reconexão, memória limitada e 46 partidas |
| 10 | **PASS TOTAL** | `5568729` · diagnóstico sem teclado, disco ou vídeo de texto e 67 partidas |
| 11 | **PASS TOTAL** | `46c44b7` · execução, espera, identidade, encerramento e referência de relógio |
| 12 | **PASS TOTAL** | `c987b82` · memória ao vivo, 30 quadros conferidos e custo de 265 atualizações |
| 13 | **PASS TOTAL** | `80d9747` + leitor `5a9c4be` · [409 eventos e recuperação após rajadas](RESPOSTA.md) |
| 14 | **PASS TOTAL** | `d171a79` + controles `e6617f6` · [escala, memória e migrações](ESCALA.md) |
| 15 | **PASS TOTAL** | `bcbf2be` + testes `3ed6728` · [108 sessões virtuais e reprodução isolada](INTEGRACAO.md) |
| 16 | **PASS no i9 em escopo reduzido** | `af92b05` · [3/3 reinícios e produção verificados](HARDWARE.md#30-produção-com-teclado-local) · comparação completa e multinó físico pendentes |
| C17 | **PASS TOTAL no escopo combinado** | `5339ef1` · [6/6 operações na 0.5](#9-aceite-de-restart-e-shutdown) · [i9 físico](HARDWARE.md#33-aceite-da-versão-05) · [cobertura por caso](COBERTURA-ENERGIA.md) |

**Última prova física de energia.** Na versão 0.5, o i9 voltou ao terminal
com as 24 CPUs após `restart`. William confirmou que o computador permaneceu
desligado após `shutdown`. A placa usou o reset ACPI e o desligamento UEFI.

## Referência inicial

1. `Kernel-Version` em `7d23c02`, após o PR #14. `make deps-check` e
   `make -j6 production-image` concluídos em árvore limpa.
2. QEMU/KVM, OVMF, q35, 4 CPUs, 1 GiB, xHCI e teclado USB. A imagem original
   chegou ao shell. `mem` confirmou integridade do heap e do alocador físico.
   `cpu` entregou as quatro linhas da topologia. Esta é a referência anterior
   às mudanças no carregador.

## 01. Carregamento ELF64 · PASS TOTAL

1. Na base, a reserva considerava endereços a partir de 64 KiB e a cópia
   usava outro limite. O novo plano valida cada trecho uma vez antes da
   reserva. O piso de 1 MiB preserva a região baixa. O caminho de identidade
   termina em 4 GiB e o apelido alto da entrada cobre o primeiro GiB.
2. Em `85d709e`, a imagem real exigiu 73.883.648 bytes a partir de
   `0x02000000`. Cada perfil (normal, UBSan, ASan) passou em 6 aceitações,
   60 recusas antes da reserva, 1 falha de alocação e 19 testes de desfazer
   a operação. A comparação byte a byte inclui BSS e a lacuna da entrada.
   Treze variantes compiladas com erros deliberados falharam nos casos previstos.
3. OVMF e QEMU/KVM em q35, 4 CPUs, 1 GiB e USB. Produção chegou ao shell,
   `mem` confirmou integridade e `cpu` entregou quatro linhas. Duas cópias,
   com entrada zerada e com cabeçalho de 63 bytes, pararam no carregador.
   Os três processos terminaram de forma controlada.
4. Reprodução a partir da revisão indicada, com diretórios de saída novos.

   ```sh
   make deps-check
   make -j6 production-image
   python3 -I -B scripts/test-elf-loader.py --kernel kernel.elf --output /tmp/hobby-elf-host
   python3 -I -B scripts/test-platform-boot.py --image hobbyos.img --output /tmp/hobby-elf-boot
   ```

5. Pacote privado `phase01.tar.gz` em `~/.local/state/hobbyos/platform-7d23c02/`.
   SHA-256 `f7093f8eda46fde472a71e7d1d8ccb096ca4d6a53e53e72f33366e4e22d6cb9a`.
   Imagem FAT `4a38eb3e46130dc81701cfb306735ace955fc5e399901f3defe077f726330326`.
   O aceite é do carregamento ELF em software. A prova física pertence à 16.

## 02. Entrega de dados da UEFI ao kernel · PASS TOTAL em `1b9320a`

1. O formato `BootInfo` tem versão própria, independente da versão pública
   do sistema. Em `1b9320a`, o kernel conferia os 16 bytes iniciais
   antes de ler a estrutura de 320 bytes e comparar novamente o cabeçalho.
   A versão 1 não aceita opções obrigatórias desconhecidas.
2. **Atualize o carregador e o kernel juntos.** O último carregador sem
   versão, de `85d709e`, foi recusado com `bootinfo_magic` antes de iniciar
   o alocador. Em produção, sem logo e sem fonte, cada partida chegou a
   `mem` e `cpu` por teclado USB virtual. Sem fonte houve saída pela serial,
   sem texto local. As duas imagens ELF inválidas da 01 seguiram bloqueadas.
3. Nas três partidas positivas, o monitor do QEMU releu as estruturas de
   memória após os comandos. Conferimos tamanhos, ponteiros físicos e virtuais,
   todos os bytes do mapa EFI, imagem completa, tela, fonte, logo e raiz ACPI.
   O leitor identifica explicitamente capturas antigas e novas. 18 alterações
   dos registros e 21 alterações de cabeçalho ou formato foram recusadas.
4. **Testes do C real.** Em cada um dos perfis normal, UBSan e ASan, 81
   casos de entrega EFI, 48 de adaptação do kernel, 184 de BMP/PSF e 86
   de ELF. As provas incluem troca da chave do mapa, esgotamento das dez
   tentativas de saída, cópia de objetos acima de 4 GiB, intervalos que
   colidem por um byte, estruturas que compartilham uma página e tentativas
   de reutilizar páginas protegidas. O menu EFI e a transmissão serial
   também passaram. O verificador de pilha encontrou zero violações.
5. **Alocador.** O teste chama `init_pmm` de produção em seis mapas por
   perfil, com passos de 40, 48 e 256 bytes e RAM baixa ou também acima
   de 4 GiB. Compara os dois bitmaps com a lista esperada página por página,
   esgota os blocos disponíveis, tenta devolver páginas protegidas e confere
   a restauração do saldo e da enumeração usada pela topologia. A memória
   de apoio e as operações privilegiadas são simuladas nesses testes.
6. **Falhas preservadas.** Na referência, o lado EFI aceitava versão de
   descritor desconhecida, páginas vazias e sobreposição. Uma realocação
   alterava o descritor de fonte original. O teste antigo do kernel também
   esperava 4 GiB quando a RAM simulada acabava em 3,5 GiB. Corrigimos o
   valor esperado e mantivemos a política do alocador. Um ensaio inicial de
   RSDP curto foi corrigido porque a página vizinha da simulação estava mapeada.

### Reprodução

Em árvore de trabalho nova da revisão indicada, `OUT` é um diretório
externo existente e vazio. O carregador anterior serve apenas à prova de
incompatibilidade e permanece fora do sistema que será distribuído.

```sh
mkdir "$OUT/legacy"
git archive 85d709e | tar -xf - -C "$OUT/legacy"
make -C "$OUT/legacy" -j6 production-image
make deps-check
make JOBS=6 stack-check
make -j6 production-image
bash scripts/test-efi-handoff.sh "$OUT/efi"
bash scripts/test-boot-reservations.sh "$OUT/ram"
python3 -I -B scripts/test-boot-assets.py --output "$OUT/assets"
python3 -I -B scripts/test-elf-loader.py --kernel kernel.elf --output "$OUT/elf"
python3 -I -B scripts/test-boot-menu-file.py --output "$OUT/menu"
python3 -I -B scripts/test-boot-serial.py --output "$OUT/uart"
python3 -I -B scripts/test-platform-boot.py --image hobbyos.img \
  --legacy-loader "$OUT/legacy/BOOTX64.EFI" --output "$OUT/boot"
```

Pacote privado `phase02.tar.gz`, no mesmo diretório da 01.
SHA-256 `91a5ab66b1320be831d14b5a9a52edf44e9a2eac75bcebc63ae594e7c4907d4d`.
Imagem FAT `be8dac3a17de06c67446a088c80ab3b0c0fdb348caa953f8441dc6caeab5a70f`.

## 03. Origem e continuidade da serial · PASS TOTAL em `2ed6cd6`

1. **O que mudou.** O carregador localiza a raiz ACPI antes da busca e confere
   cada leitura pelo mapa EFI. Reúne as origens SPCR (01), PCI (02), porta
   legada (04) e configuração (08) antes de programar cada endereço uma vez.
   O kernel herda a configuração e informa quais portas admitiu na partida.
   Esse registro inicial não garante que uma UART permaneça operante.
2. **O defeito visto em duas portas.** Cada CPU secundária escrevia três letras
   diretamente em COM1 durante a partida, mesmo com outra porta selecionada.
   As seis escritas diretas de sucesso e erro foram retiradas. Em erro de
   parâmetros a CPU informa o estado à CPU de partida. Comparamos os 884 bytes
   do trecho de inicialização e confirmamos os mesmos deslocamentos e todos
   os bytes fora das seis alterações. O leitor preserva registros antigos.
3. **Testes hospedados.** 549 casos de descoberta, 63 do kernel e três
   execuções de transmissão do carregador. Os testes recusaram 10 variantes
   defeituosas da descoberta e sete do kernel. Conservamos as primeiras
   falhas e o ajuste de seleção dos trechos alterados nos controles.
   No modelo, uma porta travada atinge o limite de consultas e a outra
   continua transmitindo. Os limites são contados em leituras de registrador.
4. **Oito partidas OVMF.** Sem UART comprovamos prontidão pela RAM da máquina
   virtual. Também passaram SPCR isolada em `0x4100`, COM1, endereço acima de
   16 bits recusado, alternativa em `0x40c0`, PCI, SPCR junto com PCI em
   `0x6060` e duas portas simultâneas. Nas duas provas com rastreamento,
   confirmamos uma programação, conteúdo transmitido idêntico à captura e
   nenhuma leitura de dados RX. As saídas das duas portas simultâneas
   coincidiram byte a byte a partir do anúncio do carregador.
5. **Regressões.** Seis partidas da etapa 02, entrega EFI, reservas e ELF,
   seis baterias de serial de laboratório e zero violações de pilha.
   O primeiro coletor das partidas extras rejeitou os dois avisos do KVM
   sobre 24 CPUs virtuais em um notebook com limite recomendado de 12.
   Guardamos a recusa e repetimos admitindo apenas os dois avisos exatos
   nesse perfil. Os perfis de uma e 24 CPUs verificam funcionamento.
   A medição no i9 permanece na etapa 16.

### Reprodução

Usar uma árvore nova e repetir a compilação e as regressões da etapa 02
com outro diretório de saída. Os testes específicos são os seguintes.

```sh
python3 -I -B scripts/test-serial-discovery.py --output "$OUT/discovery"
python3 -I -B scripts/test-kernel-serial.py --output "$OUT/driver"
python3 -I -B scripts/test-platform-uart.py --image hobbyos.img --output "$OUT/ports"
python3 -B scripts/test-serial-console.py "$OUT/console"
for test in serial-proof serial-defer-host serial-workload-control serial-proof-control serial-workload-restart
do
  python3 -B "scripts/test-$test.py" --output "$OUT/$test"
done
```

Na rodada extra com 24 CPUs, as 23 secundárias saíram do código de partida
e o sistema devolveu as quatro páginas temporárias. Duas CPUs excederam
o limite de 100.000 ns na qualificação do relógio KVM. O kernel escolheu
HPET. Com uma CPU escolheu KVM. O TSC não foi qualificado em nenhum dos dois
perfis. Não alteramos relógios nem limites para obter esses resultados.

O pacote privado `phase03.tar.gz` inclui a imagem, a coleta extra em
`extra-ap/capture_v2.py` e a verificação em `verify03.py`. A partir da
árvore de fontes, use `P` apontando para a extração do pacote para executar
`python3 -I -B "$P/verify03.py"`.
SHA-256 `53425a21a1c3ab4c122196a90f79ca4978aa329919c0e178c8c5677fe870d414`.
Imagem FAT `96b4f078aed9dab13cdf175f143c6a4ac102225e6d0eac3d0de632a7f34ab638`.

## 04. Inventário ACPI independente da impressão · PASS TOTAL em `93b112b`

1. **Por que importava.** Na referência, uma partida simulada com SRAT e
   SLIT no fim da lista perdia um dos dois nós ao omitir a impressão.
   Em outra ordem, continuava com dois nós e trocava as distâncias 21 e 37
   por 20 e 20. Uma consulta posterior do shell abria mapeamentos tarde demais.
   O defeito apareceu nas duas raízes, RSDT e XSDT.
2. **Decisão.** A CPU de partida valida a raiz, tenta RSDT se a XSDT for
   inválida e publica o inventário completo uma vez. Cada entrada mantém
   índice, endereço, assinatura, tamanho, revisão e resultado. Um endereço
   repetido reutiliza a mesma visão. Duas tabelas com nome igual em lugares
   diferentes continuam distintas. DSDT é validada a partir da FADT.
   A lista aceita até 256 entradas e cada tabela até 1 MiB. As causas de
   recusa distinguem formato, soma, capacidade e mapeamento.
3. **Duração dos dados.** A leitura de firmware exige que todas as páginas
   estejam protegidas do alocador. Na referência bastava o 37º byte passar
   de uma página ACPI para RAM livre para a consulta reter memória reutilizável.
   O teste novo recusa a leitura antes de instalar o mapa. Conferimos também
   os limites da FADT curta e dos registros de watchdog. A rotina de WDRT
   identifica o registro de controle separado do contador. Os testes de
   campos usam entradas simuladas. A política de energia pertence à 07.1.
4. **Provas em C.** As mesmas 30 combinações da referência, em três perfis
   de compilação, mantiveram CPUs, nós, faixas e distâncias com impressão
   normal, silenciada ou omitida. Foram mais 90 execuções de portas simuladas,
   882 de limites de inventário e 45 do comando de memória. Os testes de
   inventário recusaram 15 variantes com erro. O leitor de memória recusou
   17 alterações e releu os casos históricos. Por perfil, foram ainda 68
   testes de reservas e 461 verificações dos campos de energia e watchdog.
5. **Máquinas virtuais.** Quatro partidas de produção e uma de laboratório
   em q35, 4 CPUs e 1 GiB. Exercitamos um nó de compatibilidade, dois e
   quatro nós declarados, duas MCFG de mesmo conteúdo em endereços diferentes
   e o comando de laboratório `memmap`. Nas cinco partidas, a listagem
   inicial e duas consultas `acpi` pelo teclado USB coincidiram com a XSDT
   lida da RAM. Permaneceram idênticos o inventário, as visões de memória,
   o contador de novos mapas e o plano NUMA. A etapa 05 decidirá como usar
   as faixas PCI. O conteúdo das duas tabelas do i9 só será conferido na 16.
6. **Regressões.** 23 casos NUMA, 21 de propriedade e dispositivos, 15 de
   cache e 17 controles, 27 execuções de memória, zero violações de pilha,
   seis partidas de boot e oito de serial.
7. **Tentativas guardadas.** A primeira tabela sintética de 1 MiB incluía a
   própria raiz. Separamos o caso de conflito da entrada válida. O coletor
   passou a reconhecer a mensagem de encerramento do seu próprio QEMU e a
   localizar variáveis locais pelo arquivo de origem no ELF de laboratório.
   O primeiro ensaio de dispositivos usou o perfil histórico de 97 verificações
   para um binário de 100. Repetimos com o perfil do Makefile. As recusas,
   as versões dos leitores e os registros originais permanecem no pacote.

### Reprodução

Usar `OUT` externo e vazio e uma árvore nova na revisão indicada. Manter a
imagem de laboratório separada da produção. Para a regressão de boot usar
o carregador antigo compilado conforme a etapa 02.

```sh
make deps-check
make JOBS=3 stack-check
make -j6 production-image
mkdir "$OUT/lab"
git archive HEAD | tar -xf - -C "$OUT/lab"
make -C "$OUT/lab" -j6 image SELFTEST=1 SELFTEST_AUTORUN=0
bash scripts/test-firmware-storage.sh "$OUT/storage"
bash scripts/test-boot-reservations.sh "$OUT/ram"
python3 -I -B scripts/test-acpi-inventory.py --output "$OUT/inventory"
python3 -I -B scripts/test-acpi-bounds.py --output "$OUT/bounds"
python3 -B scripts/test-acpi-observation.py --output "$OUT/observation"
python3 -B scripts/test-numa-host.py --output "$OUT/numa"
HOBBYOS_VALIDATION_CONTRACT=guarded-kernel-stacks \
  python3 -B scripts/device-ownership-host.py --output "$OUT/devices"
python3 -B scripts/device-cache-host.py --output "$OUT/cache"
python3 -I -B scripts/test-platform-acpi.py --image hobbyos.img \
  --lab-image "$OUT/lab/hobbyos.img" --output "$OUT/acpi"
python3 -I -B scripts/test-platform-boot.py --image hobbyos.img \
  --legacy-loader "$OUT/legacy/BOOTX64.EFI" --output "$OUT/boot"
python3 -I -B scripts/test-platform-uart.py --image hobbyos.img --output "$OUT/serial"
```

Pacote privado `phase04.tar.gz`, no mesmo diretório da 01.
SHA-256 `8c0a3bb7c85b9620f2cba7bb8d0d15c4f79a34bcbe39e5b00a8dabf01ebb4330`.
Imagem de produção `a0e41dc4d313c593e047d38ac64f8c9a453bb3f186046b3c154da4f0c01d60df`.
Imagem de laboratório `2c4eea11a23dca5f69e5fd7561aee62790b645c5623f694cce3ef8de1398d919`.

## 05. As duas MCFG e o inventário PCI · PASS TOTAL em `4adea3e`

1. **O efeito visível.** Em uma mesma topologia Q35 com duas pontes e
   um periférico no barramento 255, o QEMU informou 11 funções. A versão
   anterior imprimiu apenas 10. Agora o boot e cada uma das duas consultas
   `pci` mostram as 11, inclusive `0000:ff:00.0` em `0xeff00000`.
   Outro caso da referência mostrava a faixa 4–7 em `0xe0000000` e omitia
   a segunda tabela. O endereço correto começa 4 MiB adiante, em `0xe0400000`.
2. **Como decidimos.** O catálogo guarda uma linha por entrada, com a
   origem na raiz ACPI, a posição física, a faixa e a decisão. A base se
   refere ao barramento zero. Ambos os extremos estão incluídos. O código
   compara separadamente os bytes da tabela inteira e os da entrada.
   Para faixas idênticas usa a entrada de menor endereço físico. Faixas
   adjacentes continuam independentes. Sobreposição parcial recusa as
   duas entradas inteiras. O diagnóstico indica conflito lógico, físico ou
   ambos. Entradas que cobrem RAM não autorizam acesso. Segmentos diferentes
   de zero são identificados e não ativados. Quando fisicamente admissíveis,
   ainda participam da verificação de conflito físico.
3. **O que o comando faz.** O boot captura fabricante, dispositivo, classe,
   endereço e estado inicial. `pci` lê a mesma lista, sem consultar novamente
   os registros do dispositivo ou chamar o driver. O acesso à configuração
   exige uma janela válida e protegida. A ativação xHCI altera apenas os
   16 bits de comando e confere os bits de memória e de mestre do barramento.
   O limite é 512 registros de origem e até 256 janelas. Se o catálogo
   exceder o limite, não habilitamos uma lista incompleta. Até 1.024 funções
   ficam registradas. Excesso aparece como omitido e resultado parcial.
4. **Limite atual.** A segunda xHCI é identificada e fica adiada nesta
   revisão. `started` indica retorno da chamada inicial do driver. A prova de
   recuperação com dois teclados pertence à 08. O i9 ainda precisa fornecer
   os bytes reais de suas duas MCFG na 16.
5. **C hospedado.** O catálogo passou em 414 execuções com RSDT e XSDT,
   incluindo permutações, faixas 0–0, 4–4, 4–7, fim 255, interseções,
   duplicatas, reservas e excesso de entradas. O diagnóstico de memória
   passou em 99 execuções, 38 recusas do leitor e 23 releituras históricas.
   A origem da janela 4–7 foi conferida com 14 categorias de memória,
   o último byte, a primeira posição fora da faixa e devolução da visão.
   O inventário passou em 35 casos em cada um dos três perfis, mais três
   simulações de recusa de escrita e 12 mutantes recusados. Na versão
   anterior, as cinco faixas perderam a função do barramento final no boot.
6. **Máquinas virtuais.** O verificador consultou o QEMU antes e depois dos
   dois comandos `pci`. Os cinco perfis tiveram 8, 11, 8, 8 e 9 funções,
   respectivamente com ponte, barramento final, duplicata, faixa inválida
   junto da válida e controladora adicional. Os dados coincidiram por
   segmento, barramento, dispositivo, função, fabricante, produto e classe.
   A faixa inválida ficou isolada com resultado parcial e motivo explícito.
   A releitura recusou 60 alterações intencionais dos registros. Uma sexta
   máquina, PC sem MCFG, respondeu a `pci`, `mem` e `cpu` via PS/2 virtual.
7. **Regressões e tentativas.** Mais 19 partidas de ACPI, boot e serial,
   testes de mapeamento, posse e cache e zero violações de pilha. A primeira
   prova hospedada de mapeamento deixou de configurar a política de CPU da
   simulação. Uma compilação intermediária ainda referenciava a antiga
   leitura PCI. A primeira releitura privada procurou o arquivo QMP sem
   extensão. Mantivemos as falhas, corrigimos os três casos e repetimos.

### Reprodução

Usar árvores novas de produção e laboratório e repetir as regressões de
boot, ACPI, serial, propriedade e cache da etapa 04. Os casos focais são
executados na raiz da revisão indicada. O coletor do PC sem MCFG e o
leitor independente das cinco coletas estão no pacote privado.

```sh
python3 -I -B scripts/test-pci-ecam.py --output "$OUT/catalog"
bash scripts/test-pci-origin.sh "$OUT/origin"
python3 -I -B scripts/test-pci-inventory.py --output "$OUT/pci-host"
python3 -B scripts/test-acpi-observation.py --output "$OUT/memmap"
python3 -I -B scripts/test-platform-pci.py --image hobbyos.img --output "$OUT/pci"
```

Pacote privado `phase05.tar.gz`, no mesmo diretório da 01.
SHA-256 `86f527923c66e9d0aeb5ee2fe277b5e47e27d5bbc611f4b3242df738a7067389`.
Imagem de produção `c4814b7f90ea17112e982fc7714006176361a52189f190d817b8d6cac5086a6e`.
Imagem de laboratório `dfd7fe5fa52d873289e861d951c4b2d32f9cde10a052a9356cd8a361ee086354`.

## 06. Quem pode usar cada recurso · PASS TOTAL em `538ca3e`

1. **Resultado para William.** Na placa de teste, um dispositivo pediu
   duas faixas de portas. A segunda já tinha dono. O primeiro dispositivo
   manteve a reserva. O concorrente recebeu `resource_busy` com o ID do
   dono e não reteve a primeira faixa. Um terceiro dispositivo pôde usá-la.
   O teclado respondeu a `mem`, `cpu` e a duas rodadas de `acpi` e `pci`.
2. **Como consultar.** Em `acpi`, procure o caminho, as tabelas de origem,
   o estado e as linhas de recurso e dependência. Uma reserva pronta
   descreve o recurso fixo da placa. Ela não executa um driver. `pci` mostra
   os endereços anunciados, a escolha do driver e a razão de uma recusa.
   A geração identifica uma instância dentro do boot. A RAM continua vindo
   do mapa UEFI. O kernel não importa inventário SMBIOS nem acessa diretamente
   o SPD dos módulos. Capacidade, fabricante e temporizações não são inferidos.
3. **Antes de escrever.** A tarefa de inicialização começa após a barreira
   de interrupções das CPUs. Reserva cada janela de configuração antes da
   leitura. Só depois de enumerar todas as funções escolhe os drivers.
   Para xHCI confere os fornecedores, reserva a janela do driver e o vetor
   64 e relê a identidade e o BAR antes da primeira escrita. A reserva de
   1 MiB segue a janela do driver. Não medimos o tamanho físico do BAR por
   escritas de sondagem. Linha PCI, vetor e número global de interrupção
   são informações distintas. O sistema só publica a conclusão depois de
   congelar o registro. Uma nova consulta é somente leitura.
4. **O que o leitor ACPI entende.** DSDT e SSDT podem completar o mesmo
   caminho. São aceitas declarações estáticas em `Device`, `Scope` e
   `Name` para identidade, endereço, presença, recursos fixos e referências
   de dependência. O leitor entende memória fixa de 32 bits, portas fixas,
   interrupções simples e descritores de endereço de consumidor sem tradução
   nos formatos delimitados no código. Não há interpretador de métodos.
   Um método no dispositivo impede usar as suas reservas parciais. Se não
   for possível delimitar um bloco inteiro, suas contribuições são descartadas
   e o desligamento fica indisponível por possível ambiguidade.
5. **Limites explícitos.** Até 257 blocos, 1 MiB por tabela, 4 MiB de corpos
   AML, 32.768 termos e 16 níveis. Caminhos de até 63 caracteres, identidades
   de até 31, 256 descrições, oito recursos e quatro referências por descrição.
   O registro tem 1.537 posições, incluindo o fornecedor de interrupções,
   até 256 janelas e 1.024 funções PCI. As verificações hospedadas percorreram
   os 512 grafos de três nós, um ciclo de 1.537 instâncias, um fornecedor que
   chega depois e quatro leitores concorrentes após a publicação.
6. **Energia.** O código anterior aceitava uma sequência dentro de um método,
   fora dos limites de um pacote e com tipo 255. Agora o plano exige uma
   definição raiz estática de `_S5_`, pacote de dois ou quatro inteiros,
   tipos de 0 a 7 e campos extras zerados. O reset exige suporte anunciado
   na FADT, endereço e largura válidos. Conflito entre seu endereço e os
   controles de sono recusa ambos. A Q35 informou reset em `0xcf9`,
   valor `0x0f`, PM1a em `0x604` e tipos 0/0. A fase verifica a descoberta.
   Parada, remoção, DMA, política de alternativas e execução de energia
   ainda exigem a 07 e a 07.1. A segunda xHCI continua adiada para a 08.
7. **Ensaios em C.** Nos modos normal, UBSan e ASan passaram 366 execuções
   de AML com cinco DSDT do QEMU, 30 do registro, 141 de PCI, mais três
   recusas de escrita simuladas e 1.039 casos por modo de descoberta de
   energia. A integração com tabelas sintéticas passou em 56 execuções,
   incluindo um perfil de laboratório com console serial. Testamos o S5
   vindo só da SSDT, links repetidos e cópias em endereços diferentes.
   Dez alterações propositais no registro e 14 em PCI foram detectadas.
   As 24.604 linhas comparáveis de PCI coincidiram com a referência da 05.
8. **QEMU e regressões.** Três partidas focais com 46, 36 e 35 descrições.
   A primeira completou o mesmo dispositivo em duas tabelas, isolou um ciclo,
   dois nomes ausentes, um método e uma disputa. A segunda descartou uma
   tabela truncada sem perder a anterior. A terceira recusou duas definições
   de desligamento. Em cada máquina, 14 blocos da RAM permaneceram idênticos
   após cada par de consultas. A releitura recusou 44 alterações dos registros.
   Somam-se cinco partidas de PCI, cinco de ACPI, seis de boot e oito de
   serial. Os testes de memória de firmware, posse, cache e pilha passaram.
9. **Correções durante os testes.** A primeira compilação foi recusada pelo
   verificador que ainda exigia o corpo antigo da tarefa. Atualizamos a
   sequência e verificamos 20 ordens inválidas. A placa Q35 redireciona a
   IRQ ISA 0 à entrada global 2. A primeira integração a confundia com a
   entrada global 0 e recusava o outro dispositivo. Ambas foram reservadas
   corretamente depois da tradução via MADT. Corrigimos a contagem de caminhos
   de fornecedores ausentes, o conflito entre portas de reset e sono e a
   publicação após falha do registro. Preservamos a simulação inicial que
   confundia ponteiro ausente com zero bytes retidos e o erro de parâmetro
   duplicado no leitor de registros PCI e uma cópia de teste
   inicialmente sem o cabeçalho compartilhado do mapa de memória.

### Reprodução

Usar diretórios vazios e a compilação de produção e laboratório da 04.
Repetir as regressões da 05, incluindo o teste PCI com a versão atual do
verificador. Usar em `$ACPI` o diretório com as cinco partidas de ACPI.

```sh
python3 -IB scripts/test-aml-static.py --output "$OUT/aml" --qemu-acpi "$ACPI"
python3 -IB scripts/test-device-registry.py --output "$OUT/registry"
python3 -IB scripts/test-pci-inventory.py --output "$OUT/pci-host"
bash scripts/test-power-discovery.sh "$OUT/power"
python3 -IB scripts/test-board-integration.py --output "$OUT/board-host"
HOBBYOS_VALIDATION_CONTRACT=guarded-kernel-stacks python3 -B scripts/device-mapping-order.py --fixtures
python3 -IB scripts/test-platform-board.py --image hobbyos.img --output "$OUT/board"
```

Pacote privado `phase06.tar.gz`, no mesmo diretório da 01.
SHA-256 `797e4287671362a2aba0cb755bacc16e89a5386575877656f41b255af43b19bf`.
Imagem de produção `8a4cd6e31692506eee971c6d31b0fb511500f4209f997ba01cb220b967b218f8`.
Imagem de laboratório `20862e9c1db3cfdf49322843760627aae35fc1feec33f3529667068cd9749e0d`.

## 07. Parada, recuperação e retirada · PASS TOTAL local em `c3c1d3b`

1. **O que mudou para William.** Antes, ao impedir a partida da controladora
   em uma cópia da 06, vimos o aviso de que ela estava parada e, logo depois,
   uma mensagem de sucesso. Agora o comando `pci` separa o inventário do boot
   da situação atual. Mostra o dono, a geração, o estado, a memória reservada
   para o dispositivo e a última falha, mesmo depois de recuperar o teclado.
2. **Quem pode escrever na RAM.** A parada bloqueia novos pedidos e eventos
   de conexão, silencia a interrupção e espera os trabalhos já admitidos.
   Para devolver a memória, o sistema exige a parada do xHCI e a confirmação
   de que a função PCI perdeu a permissão de iniciar transferências.
   Quando omitimos a prova de parada, os 17 buffers (68 KiB) ficaram isolados.
   A recuperação e a alocação foram recusadas. Com a parada confirmada, o
   saldo foi a zero. A nova geração recebeu os próprios 17 buffers.
3. **Prova pelo teclado.** Com PS/2 desativado, testamos 20 gerações em um
   único boot. Foram 14 pontos de falha da partida, mais uma recusa de
   partida sem o bit de execução, duas entregas tardias de IRQ e trabalho
   de gerações antigas, falha ao retirar o mapeamento e retirada repetida.
   Após a recuperação, `pci`, `mem` e `cpu` responderam pelo teclado USB.
   O monitor do QEMU releu a configuração PCI e os registradores xHCI em
   seis momentos. Ao fim, a controladora estava parada e o DMA desativado.
   O leitor verificou 64 eventos e recusou 20 alterações nos registros.
4. **E se falhar durante o boot?** As duas primeiras injeções revelaram
   um pânico por tentar esperar um semáforo no contexto inicial da CPU.
   A ativação agora roda em tarefa própria, com identidade conferida e
   prazo. Outra rodada foi recusada por misturar os anúncios de duas CPUs
   na serial. A tarefa agora espera a publicação de sua identidade.
   Nas duas imagens finais de teste, houve uma única nova tentativa e
   sucesso apenas na geração 2. A falha inicial permanece visível. Em
   `run`, o inventário inicial mantém `PARTIAL`. A linha atual mostra
   o estado recuperado. O leitor recusou 16 adulterações por imagem.
5. **Validação.** Foram 30 partidas locais em OVMF/KVM. Seis de boot,
   oito de serial, cinco de ACPI, cinco de PCI, três da placa e as três
   de USB acima. Os testes em C usaram normal, UBSan e ASan. Incluíram
   276 execuções PCI, 66 de conexão e retirada, 27 de ciclo de vida e
   30 de DMA, além das regressões. Por modo houve 2.854 casos de registradores
   e teclado e 152 de comandos e enumeração. `stack-check` passou. Produção
   manteve os 13 comandos e a serial apenas para saída.
6. **Limites.** O xHCI do QEMU usou consulta periódica. A prova de MSI
   combina os registros simulados com a recusa antes de habilitar a rota
   no convidado. Um vetor físico não traz a geração do driver. As entregas
   tardias testam a admissão por geração no software. O endereço de um
   comando também pode voltar a ser usado após uma volta completa do anel.
   Por isso, um comando sem confirmação bloqueia novas submissões até a
   parada comprovada. Uma identidade PCI divergente veta o reinício. A 08
   tratará as controladoras simultâneas. O teste físico fica na 16.

### Como repetir a 07

Use diretórios novos. Construa produção e laboratório em cópias separadas
da revisão indicada. Os comandos abaixo usam `PROD` e `LAB` para os caminhos
absolutos das duas imagens e `OUT` para uma pasta externa ao projeto.
Os testes comuns de boot, UART, ACPI, PCI e placa seguem as seções anteriores.

```sh
make deps-check
make -j6 production-image
# Na segunda cópia
make -j6 image SELFTEST=1 SELFTEST_AUTORUN=0
# Em outra cópia limpa para a análise da pilha
make JOBS=3 stack-check
for suite in driver-lifecycle xhci-registers usb-enumeration pci-inventory xhci-hotplug-retire
do
    python3 -IB "scripts/test-$suite.py" --output "$OUT/$suite" || exit 1
done
python3 -IB scripts/test-dma-session.py --legacy --output "$OUT/dma"
for suite in device-ownership-host device-cache-host
do
    HOBBYOS_VALIDATION_CONTRACT=guarded-kernel-stacks python3 -B "scripts/$suite.py" --output "$OUT/$suite" || exit 1
done
python3 -IB scripts/test-platform-board.py --image "$PROD" --output "$OUT/board"
python3 -IB scripts/test-platform-usb.py --image "$LAB" --output "$OUT/usb"
python3 -IB scripts/test-xhci-boot-retry.py --output "$OUT/boot-retry"
```

Pacote privado `phase07.tar.zst`, no mesmo diretório da 01.
SHA-256 `b5a6bd67a13aed2c72ea43903b77941def7bd63f217c6a7c63c51c95470e4e82`.
Imagem de produção `48cbd61311040dfa34c7f1261a318b14ef6835c55508e8047db58416f3b43d9c`.
Imagem de laboratório `ec1c1c9f01963956bce888cdf36634347f72cf0da25cf63537630c84eeda9141`.

## 07.1. Reinício e desligamento · PASS TOTAL local em `11340a3`

1. **Comportamento de `11340a3`.** Antes de mexer no teclado, o HobbyOS
   confere se a placa informa um caminho utilizável. Para reiniciar, prefere
   o registro de reset da ACPI. Só admite o controlador legado 8042 quando
   informado e livre. Para desligar, exige um S5 válido, registros completos
   e modo ACPI confirmado. O diagnóstico informa método, limite ou recusa.
2. **Até onde dá para voltar.** Um pedido por vez. O kernel para o USB e
   seu DMA, drena o trabalho adiado e espera as outras CPUs em pontos de
   parada conhecidos. Uma recusa durante essa preparação libera as CPUs e
   reabre os serviços. Depois do compromisso final, se o hardware ignorar
   a ação, o kernel identifica a parada de emergência. Os ciclos de espera
   têm limites. A última mensagem usa a serial de saída com espera limitada.
3. **Confirmação externa.** No QEMU/KVM com 1 e 4 CPUs, 1 GiB e teclado
   USB, o QMP viu o reinício pedido pelo convidado e o segundo boot. No
   desligamento viu o evento do convidado e a saída normal do processo.
   Seis partidas, 78 leituras de verificação e 166 adulterações recusadas
   pelo leitor. As outras 32 partidas foram 27 de regressão, três de USB
   e duas de recusa. Total de 38 partidas locais.
4. **Recuperação medida.** Uma SSDT conflitante na imagem de produção
   impediu desligar antes de tocar na controladora. Uma cópia de teste
   alterou somente o retorno após a terceira confirmação de parada das
   CPUs. O cancelamento liberou o pedido, reabriu o atendimento e recuperou
   a controladora da geração 1 para a 2. Nos dois casos avançaram os quatro
   contadores de interrupção local e o teclado USB executou `pci`, `mem` e
   `cpu`. O leitor recusou 22 alterações nos registros.
5. **Testes no host.** `test-power-sequence.py` cobriu escritas, demora,
   pedidos duplicados e falhas de preparação com registros simulados.
   `test-acpi-power-plan.py` fez 336 execuções, `test-power-smp.py` fez
   30 e `test-dpc-drain.py` fez 60. Juntos, os quatro recusaram 42 cópias
   do código com defeitos introduzidos. Também passaram a verificação da
   pilha, a política de produção, as regressões de ACPI, IRQ, reinício
   de laboratório, propriedade de dispositivos e cache.
6. **Reprodução e limites.** Rodar `scripts/test-platform-power.py` com
   `--smp 1` e `--smp 4`, depois `scripts/test-power-refusal.py`. Usar
   `--image caminho/hobbyos.img --output diretório-novo` em cada execução.
   Preservadas as tentativas iniciais, inclusive a leitura do evento de
   relógio, fechamento do QMP, marcador cortado, falha de ligação da
   prova hospedada e cópia incompleta das dependências do teste de recusa.
   O pacote inclui as leituras corrigidas. A confirmação de retorno ao
   GRUB e do desligamento físico do i9 continua na etapa 16.

Pacote privado `phase071.tar.zst`, no mesmo diretório da 01.
SHA-256 `1fd0d4621730f39ebeeecbfa33471a3e573f5311848814c175ff480c102eddb5`.
Imagem de produção `5742412cb4b4c3957e5089f4712d1ce80328b61da1615afbd2e8e9a3c3ed8e6a`.
Imagem de laboratório `be72239f864af5176ec8601291b9a7231e8484f43966f9242df8643959f92fc6`.

## 08. Duas controladoras, dois teclados · PASS TOTAL local em `f1f5a3e`

1. **O que William ganha.** Se uma controladora parar, o teclado conectado
   à outra permite abrir `pci` e consultar o que falhou. Na imagem anterior
   ao teste, o segundo teclado aparecia no QEMU, mas não entregava o
   comando ao HobbyOS. Agora cada controladora tem seu próprio atendimento,
   interrupção reservada, conexões, anéis de comandos e memória de DMA.
2. **A prova.** QEMU/KVM, q35, 4 CPUs, 1 GiB, dois teclados USB, sem PS/2.
   Ambos usaram porta 1 e conexão 1. Cada teclado recebeu comandos pelo seu
   próprio caminho de entrada. Conferimos os relatórios USB capturados, os
   endereços dos anéis, os registros PCI e o que saiu no terminal.
   Ao pedir o reset da primeira, a imagem de laboratório simulou a espera
   esgotada pelo bit de reset. A primeira ficou parada na geração 2, com
   acesso à memória desativado. A segunda ficou na geração 1. O contador
   passou de 56 para 80 quando usamos `pci`, `mem` e `cpu` por ela. Depois
   da recuperação na geração 3, voltamos a consultar o sistema pelos dois
   teclados. Na produção, as duas pararam antes de o monitor confirmar o
   desligamento. As duas imagens repetiram os resultados em uma nova partida.
3. **Os limites importam.** Há quatro reservas de controladora e vetores
   64 a 67. O teto anterior de 16 portas raiz por controladora foi mantido.
   O QEMU usou janelas vizinhas de 16 KiB e atendimento por consulta periódica.
   O caminho MSI foi exercitado em C. Em outra placa, o tamanho da janela
   continua conservador, limitado pelo alinhamento, pela próxima região
   conhecida e por 1 MiB. A medição física do i9 fica para a etapa 16.
   A prova de isolamento não demonstra ainda a retirada com Shift pressionado.
4. **Prazos.** Um reset em andamento impede certificar a parada pelo
   indicador de controladora parada sozinho. Cada controladora tem uma vaga
   de atendimento reservada. Avisos repetidos se acumulam no anel sem exigir
   uma alocação na interrupção. A fila de conexão mantém a pendência e admite
   três novas tentativas antes de registrar a falha. Com várias controladoras,
   a primeira sondagem divide os 60 segundos, reservando cinco para parada e
   dois de margem por unidade. As rotas que funcionam são publicadas antes
   de repetir as que falharam. Os dois limites externos de 120 s foram mantidos.
5. **Testes em C.** Normal, UBSan e ASan. Por modo, 3.084 casos de registros,
   comandos e atendimento, 608 de enumeração e 22 de retirada. Conferimos
   respostas para as conexões 1, 2 e 63, inclusive atrasos, erros, repetições,
   dono trocado e geração antiga. Quatro controladoras simuladas, filas
   cheias e isolamento do DMA. Também passaram os 291 casos PCI, a política
   de produção com 13 comandos, a pilha, as regressões de cache e propriedade,
   as 33 execuções do dispatcher e as 120 de temporizadores, incluindo
   controles que introduzem defeitos e exigem sua detecção.
6. **Contagem.** 42 partidas na revisão final. Foram 27 de boot, UART,
   PCI, placa e ACPI, três de recuperação USB, oito de energia e quatro
   com duas controladoras. A comparação com a imagem anterior é separada.
   Preservadas as tentativas recusadas, inclusive o leitor que esperava a
   saída antiga de `pci`, a janela de desligamento encerrada cedo e uma
   recompilação que detectou uma mudança de fonte durante a coleta. A
   repetição final conferiu os 521 arquivos de produção e laboratório.
7. **Para repetir o teste central.** Use dois diretórios novos. A primeira
   imagem leva `SELFTEST=1 SELFTEST_AUTORUN=0`. A segunda é produzida por
   `make production-image`. Os comandos de injeção só existem no laboratório.

```sh
python3 -IB scripts/test-xhci-isolation.py --image "$LAB" --output "$OUT/lab"
python3 -IB scripts/test-xhci-isolation.py --production --image "$PROD" --output "$OUT/prod"
python3 -IB scripts/test-xhci-registers.py --output "$OUT/registers"
python3 -IB scripts/test-usb-multi-hub.py --output "$OUT/hubs"
python3 -IB scripts/test-dma-session.py --legacy --output "$OUT/dma"
```

Pacote privado `phase08.tar.zst`, no mesmo diretório da 01.
Após nova extração, a lista de arquivos e a releitura dos resultados
com as fontes extraídas coincidiram. A integração isolada fica na etapa 15.
SHA-256 `0a13fa7e7bc4e6df15532c35583969a75df95536d5db6ced1515ced3e7a55e65`.
Imagem de produção `9d8c2b16315f6e93340ce17fdc1d565b33326c9766a2ca4385f27603eaa9aad2`.
Imagem de laboratório `1b4829db6677480daaf3191c8c9e99656ac72d2f0bd99638375a53bf3753ab39`.

## 09. Cada tecla pertence a uma conexão · PASS TOTAL local em `f8adf17`

1. **O problema que apareceu de verdade.** Com duas controladoras, retiramos
   o teclado que repetia Shift + V. Na imagem da 08, mesmo após o QEMU
   confirmar a retirada, a linha passou de 33 para 45 letras V em 350 ms.
   Ainda entraram letras entre o `c` do vizinho e o `de` após a reconexão.
   O PS/2 também produzia texto ao receber teclas de navegação e o Escape
   não fechava o TASKMAN. Preservamos as três partidas de comparação.
2. **O que mudou.** Cada evento informa o teclado, a conexão, a tecla,
   os modificadores e se é repetição. O transporte lê os oito bytes do
   relatório. O teclado acompanha as teclas físicas e a fila confere se a
   conexão continua válida na entrada e na entrega. Retirar um aparelho
   cancela só o estado dele e de seus filhos. O outro continua digitando.
   Se o hub indicar uma troca entre consultas, até a porta que continua
   ocupada precisa ganhar uma nova identidade.
3. **Como conferir no terminal.** Segure uma letra e aperte e solte Shift.
   A repetição USB acompanha a mudança. No shell, Home e End atravessam
   a linha. Page Up e Page Down percorrem oito comandos por vez, sem
   perder o rascunho nem a posição do cursor. No TASKMAN atual elas
   navegam pela lista e pelas páginas. O teste usou uma janela com apenas
   duas linhas visíveis para obrigar a troca de página. No laboratório,
   `taskdiag input` distingue pressão nas filas de eventos envelhecidos e
   mostra as contagens de PS/2 e USB.
4. **Memória com quatro reconexões do mesmo teclado.** São páginas de
   4 KiB que a controladora mantém reservadas para comunicação com os
   dispositivos. O teto abaixo vale para as configurações medidas.

   | Caminho | Imagem da 08 | Imagem da 09 |
   | --- | --- | --- |
   | Dois teclados no hub | 33 → 46 → 59 → 72 → 85 | 33 → 46 → 46 → 46 → 46 |
   | Primeira controladora | 17 → 30 → 43 → 56 → 69 | 17 → 30 → 30 → 30 → 30 |
   | Controladora vizinha | 17 em todas | 17 em todas |

   O primeiro retorno reserva um segundo conjunto de páginas por posição
   USB. A partir daí os dois se alternam. A reutilização exige confirmação
   de desativação, término do processamento dos eventos e fim da configuração.
   Um pedido de controle ainda em andamento ou uma desativação incerta
   impedem o reuso. A parada comprovada da controladora libera a sessão.
5. **Limite observado.** O hub é consultado periodicamente. A repetição pode
   continuar entre a retirada física simulada e a detecção pelo sistema.
   Depois da detecção, as linhas estabilizaram e o segundo teclado digitou
   em minúsculas. O teste de PS/2 injetou códigos de pressão repetidos.
   O tempo de repetição de um teclado físico ainda precisa ser medido.
6. **Provas em C.** O teclado, o transporte, as filas e a navegação passaram
   em 108 execuções normais ou com ASan e UBSan. Os 53 defeitos injetados
   foram detectados. Por compilação, a enumeração executou 880 casos,
   inclusive 32 ciclos sucessivos por caminho e controladora. O teste
   interrompeu um pedido de controle antes da reserva e outro antes da
   primeira publicação para o dispositivo. O vizinho continuou operando.
   Também passaram os controles de remoção de subárvore, fila cheia, DMA,
   PCI, interrupções, temporizadores, pilha e propriedade dos dispositivos.
7. **Provas no sistema inicializado.** Aos 42 boots de regressão juntaram-se
   hub, controladoras distintas, PS/2 e os 13 comandos da prova de filas.
   A fila recebeu 299 eventos no hub, 274 com as duas controladoras e 147
   em PS/2. Conferimos 525 relatórios em cada ensaio USB e 87 recusas do
   leitor de capturas. Os três casos finais terminaram sem perdas na fila.
   O QEMU/KVM recebeu os comandos por teclado USB. Os produtores entregaram
   100 mil eventos em ordem, sem duplicação. Uma sessão recebeu 10 mil
   eventos da fila real. A fila de teste com oito lugares recebeu oito e
   recusou os 9.992 excedentes. Quatro descartes de fim de sessão foram
   provocados deliberadamente. As 68 sessões deixaram a rota padrão livre.
   A produção conservou 13 comandos, com a recepção serial desabilitada.
8. **Tentativas preservadas.** Em uma retirada havia 60 entradas, 59
   entregas e uma repetição antiga descartada. Outra amostra flagrou uma
   transferência em andamento além das 46 páginas persistentes. As duas
   foram recusadas pelo ensaio que exige filas sem descartes e DMA em
   repouso. Mantivemos as capturas e a leitura separada dos contadores.
   Também ficaram registradas saídas de diagnóstico intercaladas com a
   liberação de tarefas e compilação de teste com dependências ausentes.
   O coletor espera o fim da liberação e recusa linhas partidas. A geração
   final repetiu as provas sem editar as capturas.
9. **Repetição.** Use a imagem de laboratório feita com
   `SELFTEST=1 SELFTEST_AUTORUN=0`. Cada saída de coleta precisa ser nova.

```sh
python3 -IB scripts/test-keyboard-paths.py --image "$LAB" --output "$OUT/teclados"
python3 -IB scripts/test-keyboard-paths.py --replay "$OUT/teclados"
python3 -IB scripts/test-input-commands.py --image "$LAB" --output "$OUT/filas"
python3 -IB scripts/test-input-commands.py --replay "$OUT/filas"
```

Pacote privado `phase09.tar.zst`, no mesmo diretório da 01.
Após nova extração, a lista de arquivos e a releitura dos resultados
com as fontes extraídas coincidiram. A integração isolada fica na etapa 15.
SHA-256 `fa054988fc0151eaf09c7974e3350d790ffa2bf116a05a47dc77f3b9a340e47b`.
Imagem de produção `1b8a77e587f964bd21d3129ff8a9c1b4cad1b34454888c278e1fa57dd8d28651`.
Imagem de laboratório `a043017d95a95989c84828c780580d2682b98d39cca176497e1d5e77d488f2ab`.

## 10. Diagnóstico de emergência · PASS TOTAL local em `5568729`

1. **Como usar.** William, digite `diag` no shell. Veja a condição do vídeo
   de texto, as entradas confirmadas, o estado da serial, a memória global,
   as CPUs, o inventário PCI e cada controladora xHCI. Para ver os detalhes,
   use `mem`, `cpu` e `pci`. A consulta compacta tem uma área fixa de até
   4 KiB, além da pilha do chamador. Não requer disco. Um segundo pedido
   simultâneo encontra a área ocupada. O total de páginas livres dessa
   consulta exclui caches locais. As linhas podem ter instantes diferentes.
2. **Quando o terminal é seguro.** A entrega do carregador, o mapa de
   memória, o escalonador e o atendimento de interrupções precisam funcionar.
   O núcleo publica o resumo após verificar a prontidão dos serviços. Se a
   entrada ainda não foi confirmada, falta texto ou há diagnóstico pendente,
   o resumo pode sair pela serial sem uma tecla. A primeira tecla comprova
   a presença de PS/2. Uma UART funcional é indispensável para receber a
   saída sem vídeo. Sem GOP antes da entrega, o carregador anuncia a causa
   e para. Sem a fonte PSF, com framebuffer válido, o kernel pode continuar.
3. **De onde veio o erro.** `CURRENT` descreve este boot. `PREVIOUS` resume
   o registro anterior que o firmware forneceu por ACPI BERT. Limitamos a
   cópia a 4 KiB de uma região reservada e validamos o formato aceito,
   inclusive a revisão 3 da entrada. O firmware conserva a página original.
   `LAST` usa o erro xHCI mais recente que pôde ser observado neste boot.
   Ausência de informação, empate ou estado ocupado impedem atribuir uma
   causa com certeza. Não há histórico universal de todos os drivers.
4. **Dois problemas reproduzidos.** A ativação do USB podia ficar sem
   pilha quando o leitor de laboratório já tinha iniciado. O BSP não pode
   esperar por novos mapeamentos nesse contexto. Agora há oito pilhas
   preparadas de 16 KiB no perfil comum, mais uma para o leitor de laboratório
   e outra se o observador de arquitetura estiver habilitado. O teste
   inclui retirada antecipada da tarefa de descoberta e os quatro perfis.
   Uma segunda falha misturou o log de criação com a liberação de outra
   tarefa. A criação agora envia uma linha única usando dados privados
   depois de soltar as travas. O teste tradicional do USB continua exigindo
   a identidade e a linha completas.
5. **Provas da etapa.** Nas 21 novas partidas, nove testaram a entrega EFI,
   cinco o registro BERT, cinco a produção e duas o terminal de laboratório.
   Confirmamos sete paradas EFI por estado da CPU, interrupções desabilitadas
   e instrução de parada. No QEMU com BERT comparamos os 4 KiB antes e depois.
   Houve casos ausente, válido, truncado, com bit inválido e em RAM comum.
   A consulta no terminal separou a falha atual de um registro anterior.
   Em dois testes com dois teclados, a segunda controladora mostrou a
   retirada de serviço da primeira e sua recuperação sem perder a causa
   registrada na geração 2.
6. **Serial e disco.** Retiramos o disco virtual após a carga e confirmamos
   a remoção por QMP. A controladora SCSI continuou presente. O kernel
   ainda não utiliza o disco por um driver de armazenamento nesse cenário.
   Outra máquina iniciou sem xHCI. Na combinação sem teclado, os cinco
   bytes de `diag` e Enter permaneceram na UART por 1,5 s em produção.
   No laboratório, com e sem fonte, cada boot completou nove consultas,
   recusou dois pedidos com argumentos extras e registrou zero perdas e
   erros. O perfil separado de cargas W1 não participou dessa prova.
7. **Comprovação local.** Ao todo, 67 partidas na matriz final, contando
   46 de regressão. Os casos hospedados específicos incluíram 42 de EFI,
   174 de BERT, 39 do relatório, 12 de reserva de pilhas e 18 de formatação.
   Usamos modo normal, UBSan e ASan. Os testes recusaram, entre outros,
   15 mutações de BERT, 15 do relatório, oito da reserva e quatro da criação.
   Conservamos os pânicos de laboratório, as recusas por mudança dos fontes,
   a linha intercalada, uma repetição vencida na retirada de teclado e uma
   diferença de um CR entre coletores. A nova prova exige duas saídas
   idênticas byte a byte e mantém os limites de tempo. A tentativa por
   socket continua recusada. A causa do byte a mais não foi demonstrada.
8. **Limites.** A etapa cobre o notebook, C hospedado e OVMF no QEMU.
   Um ensaio auxiliar de admissão IRQ com seletores de campanhas anteriores
   não compilou nesse conjunto. A incompatibilidade antecede a mudança
   do log e ficou registrada em separado. A regressão de reescalonamento
   por IRQ utiliza seu próprio executor. Não há resultado de latência,
   equipamento físico ou comparação de desempenho nesta etapa.

Para reproduzir, use pastas novas e imagens separadas da mesma revisão.
Gere `PROD` com `make production-image`, `LAB` com
`make image SELFTEST=1 SELFTEST_AUTORUN=0` e `RX` com a mesma opção
de laboratório mais `SERIAL_CONSOLE=1 SERIAL_CONSOLE_IO=0x3f8`.
Cada variável aponta para o respectivo `hobbyos.img`. `OUT` deve estar
fora do repositório.

```bash
python3 -B scripts/test-early-diagnostic.py --image "$PROD" --output "$OUT/efi"
python3 -B scripts/test-platform-boot-error.py --image "$PROD" --output "$OUT/bert"
python3 -IB scripts/test-diagnostic-paths.py --image "$PROD" --output "$OUT/prod"
python3 -IB scripts/test-diagnostic-paths.py --replay "$OUT/prod"
python3 -IB scripts/test-diagnostic-serial.py --image "$RX" --output "$OUT/rx"
python3 -IB scripts/test-diagnostic-serial.py --replay "$OUT/rx"
python3 -IB scripts/test-xhci-isolation.py --image "$LAB" --output "$OUT/duas"
for test in boot-error diagnostics boot-workers task-creation-log
do
    python3 -B "scripts/test-$test.py" --output "$OUT/$test"
done
```

Pacote privado `phase10.tar.zst` no diretório da etapa 01. A releitura
após nova extração conferiu os arquivos e repetiu os resultados com as
fontes extraídas. A integração isolada continua reservada à etapa 15.
SHA-256 `84d6a9ac1b7ce54d25681fe70c66e3b04b23efaa5a4883079a2e20415f6bc571`.
Imagem de produção `5f2810a8b74d691b4a59cd1b5f90eda0be219037be6945f497f5c28c3deed511`.
Laboratório local `5470bd858ddb88482c5ee7f9ed78c081e78b61e386513de7799564f6d9603aaa`.
Laboratório com recepção serial `b1747fd0e13dd3c5c1bb542b99a3f15d0d6b9e7d1cf2a64cf93ea9a955e7f5e6`.

## 11 · TASKMAN V2 · execução, espera e identidade

**PASS TOTAL local em `46c44b7`.** Reproduzimos a parada na mesma CPU e
na mesma sequência do piloto mediante um atraso controlado. As duas
derivadas anteriores falharam e as duas execuções elegíveis corrigidas
passaram. A causa específica do primeiro registro truncado permanece
desconhecida. [A comparação final](#como-reproduzimos-a-parada-e-o-que-mudou)
explica a diferença entre a evidência original e a reprodução.

Os resultados a seguir identificam as versões intermediárias. A aceitação
corresponde à repetição na revisão final documentada no fim da seção.

### O que já é possível ver

O [guia do monitor](TASKMAN.md) explica as colunas e os avisos. Em
`5b1a2dc`, a leitura de CPU e a seleção da linha passaram a acompanhar o
par identificador e geração. A versão anterior atribuiu **67,7%** de CPU
a uma tarefa recém-criada em um ensaio com ID reaproveitado. A primeira
leitura de uma nova geração agora mostra `--`. O teste reutiliza o ID em C
hospedado. O gerador de IDs do sistema real continua monotônico.

1. No QEMU/KVM com quatro CPUs e 1 GiB, três boots de laboratório confirmaram
   36 fotografias e 12 retiradas, com 22 alterações rejeitadas por execução.
   A tarefa fixa executou na CPU 1. A móvel trocou de CPU nos dois sentidos
   entre 2 e 3. O leitor confrontou o APIC observado na execução, o tempo de
   CPU, a espera estável em semáforo, a entrega única do despertar, a saída
   e a liberação da pilha.
2. Em produção e no laboratório finais, oito leituras por imagem confrontaram
   o registro real, as células, os caracteres e **3.855.360 pixels** por
   perfil. Houve 39 controles negativos recusados em cada. Em laboratório,
   a tarefa do monitor tinha CPU atual 1 e última CPU 0. Em produção,
   o shell permaneceu bloqueado e o tempo desde a última execução passou
   de 2.275 a 3.025 ms. A verificação usa o início e a base da fatia ativa
   quando ela permanece aberta. Se ela terminou, o total gravado serve como
   limite superior. A versão anterior do leitor recusou uma diferença de
   121.576 ns sem guardar as âncoras necessárias para explicá-la.
3. A prova de `ps` conferiu 52 linhas contra tarefas, amostras e células
   reais. Outra partida validou `accounttest sampler` e `accounttest format`.
   Os leitores recusaram 30 alterações. A versão compilada dos observadores
   passou a exigir a fotografia de versão 6 e o tamanho real dos dois vetores
   de 2.048 posições. A leitura legada de 32 posições fica separada.
4. Uma derivada identificada da imagem de laboratório `5b1a2dc` simulou
   12 recusas e quatro leituras com mudança sinalizada. A tela mostrou
   `STALE`, manteve os dados anteriores, suspendeu o percentual de CPU e
   atualizou a idade. Depois mostrou `CHANGED` e voltou ao normal. O leitor
   confirmou 21 capturas, 10.120.320 pixels e 14 recusas de controle.
   Essa prova avalia a reação da tela a condições injetadas.
5. Em C real, o monitor reutilizou o espaço de coleta por mil atualizações
   estáveis. A navegação e a apresentação passaram em 71 e 118 colunas,
   inclusive com seleções substituídas, afinidade esparsa, CPU 2.047,
   geração de 64 bits e falha de alocação. Os testes incluem execução normal,
   UBSan e ASan. Para 3.584 referências em ordem inversa, a preparação do
   conjunto observado passou de 6.420.736 a 77.951 comparações. Essa medida
   conta comparações do algoritmo. O custo de atualização será medido na 12.

### Carga, falhas e limites

1. Com 257 tarefas extras, a revisão final mostrou 269 tarefas em três páginas.
   Dez quadros completos, 258 retiradas confirmadas e intervalo máximo de
   **104 ms** para um pedido de 50 ms. Na revisão anterior foram 106 ms.
   A carga do notebook variou entre medições e não há conclusão de ganho.
2. Sob criação concorrente de 10.000 tarefas, o resumo de 48 quadros da
   revisão `5b1a2dc` saiu repartido. Um registro de pilha apareceu até entre
   os algarismos 4 e 8. A captura continua recusada. A correção `4e5b841`
   prepara cada linha antes de transmiti-la. Em C normal, UBSan e ASan, a
   linha que exigia 25 chamadas saiu inteira em uma chamada. Os seis textos
   de referência permaneceram idênticos.
3. A repetição registrou 48 quadros, 625 mudanças no registro de tarefas,
   zero violações e 93 ms de intervalo máximo. As 10.002 alocações de pilha
   e suas 10.002 retiradas foram conferidas por posição, geração, endereço,
   tamanho, CRC e confirmação das quatro CPUs. Os dois participantes
   adicionais são o controlador e o monitor.
4. O primeiro piloto `watch-taskmantest-pilot-01` falhou após a sequência 5.
   A última linha identifica a CPU 1 e termina em `cpuid-0b de`. O supervisor
   interrompeu o QEMU ao detectar o início do panic. Faltam o motivo, o vetor
   e a pilha de execução. SHA-256 dos 54.038 bytes originais
   `5d1fb6a0743f8034b48b9b5e13b8cf0e1fccbf8129f1a76feee6fe3197b1c1c9`.
   Até o corte, os dez registros de pilha tinham CRC válido e confirmação das
   quatro CPUs. Não há prova de qual tarefa disparou o panic.
5. O coletor corrigido guarda a cauda por oito segundos na primeira falha e
   interrompe a campanha. Uma parada intencional em outra VM comprovou a
   conservação de `OWNER`, `DUMP_BEGIN`, `REASON` e `DUMP_END`. Quatro
   controles incompletos foram recusados. A causa da primeira parada continua
   desconhecida. A correção de emissão de linhas trata um defeito distinto.

| Imagem de laboratório | Partidas e rodadas por partida | Sessões e retiradas | Quadros completos |
| --- | --- | --- | --- |
| Piloto original, repetição com o coletor corrigido | 2 × 15 | 150 | 420 |
| `5b1a2dc` | 1 × 30 | 150 | 420 |
| `4e5b841` | 3 × 10 | 150 | 420 |

Os seis ensaios acima completaram 90 rodadas sem reproduzir a parada.
O piloto recusado fica fora dos totais. O ciclo de 30 rodadas também
passou em uma extração com acesso aos originais negado ao pai e aos filhos.
Foram verificados separadamente teclado, console, diagnósticos, reinício,
desligamento e integridade das imagens finais. A matriz de boot, firmware,
PCI e isolação USB ficou identificada na revisão anterior. As duas únicas
mudanças de fonte de execução entre as revisões estão nos comandos do
TASKMAN. A COM, a mídia e o i9 continuam reservados à etapa 16.

### Como repetir

Com a imagem de produção em `$PROD`, a de laboratório em `$LAB` e
diretórios de saída novos, executar na raiz. A prova visual precisa da
árvore de compilação junto de cada imagem ou da opção `--source`.

```bash
python3 -IB scripts/test-taskman-live.py --image "$PROD" --output "$OUT/vis-prod"
python3 -IB scripts/test-taskman-live.py --image "$LAB" --output "$OUT/vis-lab"
python3 -B scripts/test-task-monitor.py --image "$LAB" --output "$OUT/scheduler"
python3 -B scripts/test-task-monitor.py --replay "$OUT/scheduler"
for case in task-sampler task-observation-order taskman-observation taskman-records key-navigation
do
    python3 -IB "scripts/test-$case.py" --output "$OUT/$case"
done
```

O pacote de investigação inclui os executores de sessões, as falhas, os
leitores de `ps`, a prova de recusa simulada e o controle de diagnóstico.
Executar `bash "$P/offline11"` com o diretório privado em `P` para conferir
o manifesto e repetir a análise em outra extração.

Pacote privado `phase11a.tar.zst` da revisão `4e5b841`.
SHA-256 `99ba0e13571da8426c8d9a73896a78fe252cd47ebdc31d8e1fa75511004959d1`.
A extração em outro diretório conferiu 47.363 arquivos e reproduziu o
relatório integralmente. As imagens finais têm os seguintes SHA-256.

| Perfil | SHA-256 de `hobbyos.img` |
| --- | --- |
| Produção, transmissão serial | `8364c184137746bd8e922629e5ee8b4ca6458bf4568615677322858d72b5c020` |
| Laboratório, teclado local | `98723a5ef36f814b9f688d7b4918da7e48d515167529d1d05c5b9f5278bd451c` |
| Laboratório, recepção serial explícita | `cc597df815c2914e21721232334e6ab381fd5e065de970329509e41c9bf62ae3` |

O executor geral de sessões foi incorporado depois do pacote. Ele releu as
seis campanhas da tabela e executou duas rodadas adicionais em um novo boot
da imagem final, com dez sessões e 28 quadros. Para repetir a série longa,
usar uma pasta nova. O executor interrompe a campanha na primeira falha.

```bash
python3 -IB scripts/test-taskman-sessions.py --image "$LAB" --rounds 30 --output "$OUT/sessions"
python3 -IB scripts/test-taskman-sessions.py --replay "$OUT/sessions"
```

Se a parada se repetir, preservar `failure.txt`, `remaining.serial`, os
arquivos individuais das sequências e o console completo da VM. Identificar
motivo, CPU, tarefa e último evento confirmado antes de propor uma alteração
no escalonador ou na liberação de recursos. Os testes aqui são locais.

### Como reproduzimos a parada e o que mudou

William, uma conferência do relógio podia passar agora e deixar a próxima
sem uma resposta segura. O HobbyOS lê o relógio da máquina virtual antes e
depois de consultar o contador independente, o HPET. Quanto mais tempo essa
consulta leva, maior a incerteza sobre o instante em que ela ocorreu. A
verificação seguinte também depende dos dois extremos da consulta anterior.

1. **Reprodução.** Mantivemos as cinco chamadas e o teclado USB do piloto.
   Em cópias de laboratório, introduzimos uma única espera na primeira
   comparação da CPU 1 após o laço do quinto comando. O próprio KVM e o HPET
   forneceram as horas. A janela medida ficou em torno de 10,655 ms.
   Tanto a derivada do piloto quanto a de `3135bf5` aceitaram essa janela.
   No segundo seguinte, as quatro tentativas ficaram inconclusivas. Nas
   duas, a CPU 1 entrou em panic logo depois de `seq=5 status=0`, antes
   do registro de liberação da tarefa 22. O motivo completo foi
   `CLOCK: no valid monotonic sample`.
2. **Correção.** Em `46c44b7`, se uma leitura aprovada gastou mais da
   metade da margem de um segundo (5 ms), o núcleo procura uma referência
   mais precisa dentro das quatro tentativas já disponíveis. Preserva a
   referência anterior até concluir. A quarta tentativa continua sujeita à
   regra original. Não há troca de relógio, abono de tempo ou aumento da
   tolerância de 10.000 ppm. Uma divergência continua a interromper a leitura.
3. **Contraprova.** As duas partidas elegíveis com a correção repetiram a
   leitura em 65,942 µs e 46,909 µs. As duas aprovaram a comparação seguinte
   na primeira tentativa e concluíram as cinco retiradas. Duas partidas que
   selecionaram o HPET antes dos comandos ficaram fora deste ensaio de KVM.
   O leitor independente refez as contas com os extremos brutos e rejeitou
   quatro alterações por coleta. As imagens com espera induzida são exclusivas
   do ensaio. A imagem entregue não tem a espera nem as sondas.
4. **Limite do diagnóstico.** Temos um mecanismo demonstrado para a mesma
   parada. O piloto original perdeu o motivo e as amostras. Continua impossível
   afirmar qual caminho aquele boot percorreu. A comparação dos horários
   externos, isoladamente, também não resolve a causa. Nenhuma aprovação foi
   atribuída à tentativa original. `3135bf5` conserva a saída tardia e, no
   executor de sessões, registra separadamente nove áreas da VM em caso de
   panic. A leitura delas ocorre em instantes diferentes. Os controles
   intencionais verificaram o motivo, fim do relatório e CPU proprietária.
   O primeiro leitor de controle presumiu KVM num boot que selecionou HPET.
   Mantivemos sua recusa e conferimos a fonte gravada contra a anunciada no
   boot, inclusive num controle posterior com KVM.
5. **Limite da correção.** Se todas as leituras forem largas, pode continuar
   faltando precisão para a comparação seguinte. No C real, quatro janelas
   de 10,55 ms seguidas puderam produzir esse resultado. A política continua
   recusando observações sem prova. A análise de latência deve manter o
   tempo de todas as tentativas, inclusive as descartadas.

### Outras correções e origem das ideias

1. Em `47720e8` o monitor só mostra o trabalhador depois da publicação
   do identificador e da geração. O encerramento passou a usar um único
   estado para impedir que uma leitura mostre a conclusão antes de sua
   confirmação. Se o dono da sessão mudar entre duas consultas, há uma
   nova conferência. Uma divergência persistente continua sendo erro.
   A implementação antiga reproduziu os três problemas em C com duas
   threads. A nova passou em modo normal, UBSan e ASan.
2. O mesmo commit corrigiu um limite do validador ao observar 32 ou mais
   filas. O caso permite uma única trava de relógio sobre as filas ordenadas
   com interrupções mascaradas. A profundidade comum continua em 32. Houve
   105 observações e 60 recusas em C com até 2.048 filas simuladas. Esse
   defeito é separado do incidente em quatro CPUs.
3. A revisão conceitual abrangeu a repetição de leituras demoradas,
   a estabilidade do relógio, a publicação de conclusões e os ciclos de
   vida da tarefa e da pilha. Distinguiu ainda a CPU responsável pelo
   diagnóstico da CPU em que a falha começou. O código do HobbyOS é
   autoral. O pacote de validação identifica os arquivos consultados.

### Provas da revisão 46c44b7

| Ensaio local | Resultado |
| --- | --- |
| Imagem de laboratório, 3 boots de 10 rodadas | 150 comandos, 150 sessões, 150 retiradas e 420 quadros |
| Quatro novas partidas e um boot com a VM restrita a dois processadores lógicos do host | 35 sessões adicionais, 35 retiradas e 98 quadros |
| Aberturas rápidas e mistas | 1.000 sessões, 1.150 quadros, 1.000 retiradas e 28 alterações recusadas |
| Carga com 257 tarefas extras | 269 tarefas, 3 páginas, 10 quadros, maior intervalo de 89 ms |
| Criação concorrente | 10.000 tarefas, 625 mudanças, 48 quadros, maior intervalo de 59 ms, 10.002 pilhas devolvidas |
| CPU, espera, migração e saída | 3 boots com 36 fotografias, 12 retiradas e 66 alterações recusadas |
| Produção e laboratório | 8 fotografias e 3.855.360 pixels por perfil, 39 recusas por perfil |
| `ps`, amostragem e dados parciais | 52 linhas, 30 recusas e derivada com 21 quadros e 14 recusas |
| Relógio | 1.548 cenários por modo e configuração de medição. As 24 falhas após uma única leitura larga passaram. 72 casos de taxas incompatíveis recusados |
| Leitor de referências | 15 séries válidas e 33 recusas. Os registros antigos permanecem vinculados à versão que os gerou |
| Corte do escalonador, timers e interrupções | 33, 120 e 33 execuções em C, incluindo as variantes que precisam ser rejeitadas |

Nos dois ensaios de carga o intervalo solicitado foi de 50 ms. O valor é uma
medição desta execução. Não há garantia de prazo nem comparação de ganho
entre imagens. A memória viva e o custo de atualização são o assunto da 12.

Para repetir os controles adicionais a partir da raiz, use pastas novas.

```bash
python3 -IB scripts/test-modal-observation.py --output "$OUT/modal"
python3 -IB scripts/test-marker-clock.py --output "$OUT/marker"
python3 -IB scripts/test-clock-reference-window.py --output "$OUT/reference"
python3 -IB scripts/test-clock-reference-reader.py --output "$OUT/reader"
```

O pacote privado `phase11b.tar.zst` complementa o primeiro. Preserva as
falhas, os códigos de teste e as leituras de memória da VM. O roteiro
`inquiry-11/pair.py` documenta a única espera controlada e
`inquiry-11/verify-pair.py` verifica a sequência por CPU. O replay de
`offline11b` em outra extração conferiu 51.551 arquivos e reproduziu o
relatório completo. As regressões incluem boot, UART, ACPI, PCI, energia,
isolação USB, teclado e diagnóstico. A produção continua com a serial só
para transmissão. Nenhuma prova dependeu do i9.

| Identificação | SHA-256 |
| --- | --- |
| Pacote complementar | `080acb3420591cdaacdf7217e864d34d87d24baf5772cc224f3b730895798702` |
| Produção | `6f8f6b8db745ad22f4da1ee23d1eab614096be95c377a0ef948f1a2131595e20` |
| Laboratório local | `e7c8752b320635dd24003d24004cf9c7a76a3cad101424350f11714d71c113eb` |
| Laboratório com RX | `21b68adc0c471d024775c2350ece46f401c4b98792b2397f60319318d0808852` |

## 12. TASKMAN V2 · Memória ao vivo e custo de atualização · PASS TOTAL local

Com `taskman 250`, acompanhe **LIVE** e os detalhes da linha selecionada.
Na revisão `c987b82`, a tarefa de prova tinha custo fixo de 17.368 bytes.
Cada patamar durou dois quadros completos na mesma sessão. O controle
continuou com zero bytes adicionais. [Como interpretar a tela](TASKMAN.md)

| Quadro | Uso vivo | Mudança no primeiro quadro do par | Pico |
| --- | ---: | ---: | ---: |
| 1–2 | 0 | Sem leitura anterior | 0 |
| 3–4 | 64 KiB | +64 KiB | 64 KiB |
| 5–6 | 192 KiB | +128 KiB | 192 KiB |
| 7–8 | 128 KiB | −64 KiB | 192 KiB |
| 9–10 | 0 | −128 KiB | 192 KiB |

1. **O que medimos.** Pedidos ainda vivos, sem alinhamento ou sobra interna.
   Identificador e geração acompanham o bloco até a liberação, inclusive
   por outra tarefa ou CPU. A tabela tem 4.096 posições, uma reservada,
   com busca limitada a 32 sondagens. Quando faltar uma conta, o monitor
   sinaliza a lacuna. O total do heap continua incluindo os blocos.
   Reutilização de identificador e saturação têm provas em C hospedado.
2. **Redimensionamento.** O modelo aloca a área nova antes de devolver a
   anterior. A falha conserva o modelo utilizável e sinaliza a limitação.
   O pico pode incluir as duas áreas. Essa prova cobre o caminho do kernel.
   A futura função `realloc` das aplicações pertence ao trabalho de Ring 3.
3. **Prova visual.** QEMU/KVM local, OVMF, q35, quatro CPUs, xHCI e teclado
   USB. Duas partidas de 1 GiB, em repouso e sob carga, e uma sob carga com
   256 MiB, com 31,1 MiB livres no quinto quadro. O leitor confrontou fonte,
   amostragem, seleção e framebuffer em 23.774.720 pixels de 30 quadros.
   Houve 45 adulterações recusadas e 11 retiradas confirmadas. O teste
   independente de observação conferiu mais 8 quadros e 4.369.408 pixels
   em cada imagem, com 39 recusas por perfil.
4. **Limites.** O heap pode reaproveitar um bloco sem devolver páginas ao
   alocador físico. Reservas, cache livre, DMA, objetos compartilhados e
   estruturas aguardando coleta têm contadores próprios. Não somar esses
   valores à RAM usada. As leituras sucessivas podem observar instantes
   diferentes. No painel compacto, `d` indica variação e `t` o intervalo.

### 12.1. Quanto custa abrir o monitor?

Duas partidas independentes da mesma imagem de laboratório, 1 GiB e quatro
CPUs. A carga repetiu 64 alocações, escritas e devoluções por ciclo, com
pausa solicitada de 1 ms. Em cada partida, o host enviou 100 setas USB
alternadas com 125 ms de esperas programadas por tecla, além do tempo
do QMP. Nenhum outro convidado concorreu nesta medição. O p99 usa a posição
arredondada para cima na lista ordenada. Valores em milissegundos.

| Observação | Fechado p99 | Fechado pior | Aberto p99 | Aberto pior |
| --- | ---: | ---: | ---: | ---: |
| Encaminhamento da tecla até o resultado | 0,187 | 0,195 | 50,295 | 50,337 |
| Intervalo entre ciclos da carga | 2,012 | 2,081 | 2,002 | 10,955 |
| Coleta dos dados | — | — | 0,046 | 0,082 |
| Desenho e conclusão | — | — | 0,532 | 6,638 |
| CPU por quadro | — | — | 0,566 | 6,668 |
| Tempo decorrido por quadro | — | — | 0,566 | 6,672 |
| De uma atualização concluída à seguinte | — | — | 50,444 | 50,907 |

1. **Resultado percebido.** O início foi o encaminhamento após a fila de
   entrada. O fim foi a mudança no histórico do shell ou o desenho da nova
   seleção no monitor. São consumidores diferentes. A espera se aproximou
   do período de 50 ms. A etapa 13 deve localizar a causa desde a origem da
   tecla. O teste não mede quando a luz do painel mudou.
2. **Progresso.** Fechado, 13.403 ciclos em 14,307 s, 936,78 por segundo.
   Aberto, 14.169 em 14,637 s, 968,04 por segundo. O pior intervalo de fundo
   aumentou para 10,955 ms. Esse par isolado não estabelece ganho de vazão.
   O shell gastou 17,071 e 15,198 ms de CPU, e a carga 574,753 e 664,909 ms.
3. **Custo do monitor.** Em 265 quadros, 79,427 ms de CPU entre a primeira
   entrada e a última conclusão, incluindo 76,475 ms no processamento dos
   quadros. Foram 127.540 bytes vivos e o mesmo pico em todos os quadros.
   Nenhuma alocação adicional da tarefa após o aquecimento e nenhum período
   inteiro perdido entre atualizações. Abertura e encerramento ficam fora
   do custo por quadro. Os 23 controles negativos de custo foram recusados.

### 12.2. Regressões e limites da prova

- C real, normal e com sanitizadores. Contabilidade de heap com 33 execuções
  e 14 recusas, memória física com 4 e 8, modelo e apresentação com 15 e 18
  em larguras de 71 a 251 colunas. Alocador por CPU com 123 execuções e
  24 mutações, pilhas com 24 execuções e política com 33 casos.
- A prova adicional de concorrência fez 12.288 rodadas em três perfis,
  com leitor e devolução cruzada. O controle de custo cobriu 1.200 eventos
  e 48 recusas. Aqui CPU, IRQ e tempo têm simulação e o evento modal termina
  diretamente. Os tempos publicados acima vêm dos convidados.
- Os 33 casos de fila e 120 de temporizadores foram reanalisados com os
  verificadores finais. Os 295 e 308 insumos, respectivamente, coincidiram
  com os das execuções de `b4b8e88`. Não houve nova execução desses 153 casos.
- Sob 257 tarefas extras, 269 linhas em três páginas, 10 quadros e 258
  retiradas. Com criação concorrente de 10.000 tarefas, 48 quadros,
  625 mudanças de geração e 10.002 retiradas. O maior intervalo foi de
  **159 ms** no primeiro ensaio e 52 ms no segundo, para pedido de 50 ms.
  O intervalo de 159 ms ultrapassou os 89 ms registrados na etapa 11.
  Esses ensaios de regressão compartilharam o host com outras provas.
- As demais provas incluem o monitor do escalonador, sessões repetidas,
  comandos, teclado com hub, duas controladoras, PS/2 e recuperação USB.
  A imagem de produção conserva os 14 comandos e serial só para transmissão.

**Tentativas preservadas.** O controle do último processador detectou que
a posição da CPU no cache era truncada para um byte. O caso 2.047 passou após
a correção. As mudanças de altura e de estrutura exigiram corrigir os
leitores de comandos e de teclado. A prova com 192 MiB parou no UEFI ao
reservar a região do kernel de laboratório. Ela continua sem aprovação.
Em 256 MiB, um leitor indicou falta de progresso e o registro completo
mostrou avanço. A leitura agora exige a linha inteira antes de usar o
contador. Não foi possível reconstruir o prefixo exato lido na falha.
Também foram mantidos os erros do pós-processamento de imagens somente
leitura e da importação de um módulo Python com isolamento.

Para repetir a prova principal, use diretórios novos e uma imagem criada
com `make -j6 image SELFTEST=1 SELFTEST_AUTORUN=0`.

```bash
for test in cost memory live; do
    python3 -IB "scripts/test-taskman-$test.py" --image hobbyos.img --output "$OUT/$test" || exit 1
    python3 -IB "scripts/test-taskman-$test.py" --replay "$OUT/$test" || exit 1
done
```

O pacote privado `phase12.tar.zst` inclui os fontes, comandos, imagens,
tentativas, registros de C, leituras dos convidados e capturas de tela.
O roteiro `offline12` conferiu os 28.201 arquivos em outra extração e
reproduziu o relatório de `verify12.py` byte a byte. A captura em
`meter-2-memory/loaded/peak.png` mostra o quinto quadro sob carga.
O HobbyOS usa uma implementação própria para atribuir os objetos
às tarefas responsáveis pelas alocações.

| Identificação | SHA-256 |
| --- | --- |
| Pacote | `6f323f36d99280145f0931a8c75aff69d6580244cae9d8e7db692bbd98a6bb00` |
| Produção | `9a037571490fb24a7a6e82db7b0730c0e904d13511a5047943b47e04ac6515dc` |
| Laboratório | `6c87d1af2ec41613233a7dc43fee4e4a353add88bf4d5b080c80c8b931eb6cb6` |

## 13. Resposta ao teclado e recuperação após rajadas · PASS TOTAL

[Tempos de cada cenário, limitações e como reproduzir](RESPOSTA.md)

1. **Causa corrigida.** A seleção modal esperava a próxima coleta. A nova
   espera permite que uma tecla ou o vencimento da amostra acorde a tarefa.
   A inscrição do consumidor e a verificação de fila vazia usam a mesma
   trava. O temporizador recebe um número único. Um retorno tardio não
   consegue acordar outra sessão. A seleção reaproveita a amostra e só
   apresenta as linhas necessárias quando a página e a geometria permitem.
2. **Navegação.** O p99 de 100 setas sob carga com o monitor aberto passou de
   50,740 ms em `c987b82` para 0,428 e 0,493 ms. As duas medições novas
   usaram o mesmo ELF de laboratório. O custo de CPU variou. O pior quadro
   periódico aumentou em B e o p99 da coleta aumentou em A e B. A série
   completa e a concorrência com outros testes estão no relatório.
3. **Entrada.** As dez janelas admitidas reconciliam 409 eventos e recusam
   415 alterações deliberadas. O pior tempo no caminho completo do monitor
   foi 658,292 µs. Em 277.095 intervalos com interrupções desabilitadas,
   615 atingiram ou ultrapassaram 50 µs. Resultado da referência da C16
   **EXCEEDED**. O maior foi 2.681.166 ns durante emissão serial, antes da
   primeira tecla da janela. Esses valores descrevem o laboratório local.
4. **Recuperação.** As duas geometrias de fragmentação passaram com 48
   tarefas curtas, uma tarefa de manutenção, 288 temporizadores, 12 comandos
   de diagnóstico e 42 recusas por partida. O último retorno aos saldos
   iniciais levou 7,174 s no pior caso, sem apressar a limpeza do kernel.
5. **Execução do C.** Normal, UBSan e ASan. Para as filas e origens foram
   108 execuções e 36 mutações recusadas. Para os intervalos foram 48
   execuções, 17 mutações e 29 recusas de registros. Para espera e desenho,
   dois controles em cada perfil e 15 mutações. Para manutenção, dois
   arranjos e 62 recusas por perfil, mais 16 mutações. O teste xHCI
   executou 3.084 casos por perfil e rejeitou 32 mutações.
6. **Imagens.** Os quatro perfis de `80d9747` foram compilados sem avisos e
   a verificação de pilhas passou. Produção preservou 14 comandos e serial
   TX. A política passou seus 33 casos. A verificação de ordem recusou
   27 alterações. Alternar a instrumentação removeu os símbolos e reativá-la
   gerou ELF e EFI idênticos. Seis configurações indevidas foram recusadas.
   Entre as fontes compiladas e `5a9c4be`, só mudou
   `scripts/test-input-timing.py`. A série foi repetida com esse leitor.

### 13.1. Falhas mantidas na evidência

1. A primeira verificação de produção recusou a criação do coletor de
   tarefas na CPU 1 no perfil de rajadas. O verificador agora exige o bloco
   de laboratório no ponto exato após a liberação das pilhas de execução.
   As demais imagens preservam a criação original.
2. Um piloto de navegação expôs uma leitura de prazo que confundia a
   decisão de coletar com a hora de acordar. A prova confere o instante
   da decisão e a grade de 50 ms. O primeiro par de referência com fontes
   de relógio diferentes ficou separado.
3. Dois pilotos aguardaram uma marca que dependia do relógio KVM, após o
   kernel escolher HPET. A seleção é verificada antes de enviar a carga.
   Na série final, duas partidas PS/2 tiveram intervalos de 102.586 e
   181.024 ns na CPU 2, acima de 100.000 ns. As recusas anteriores à
   digitação foram preservadas. Novas partidas cumpriram o limite original.
4. A primeira medição detalhada da fila USB registrou 48 eventos e apenas
   23 apresentações válidas. A tecla 24 ficou sem identificação do aviso.
   A instrumentação retirava a geração e a marca em duas operações. Uma
   intercalação podia deixar o segundo atendimento sem marca. Não foi
   possível reconstruir a ordem física exata daquela falha. O perfil novo
   retira a geração e o índice do aviso na mesma palavra atômica. O controle
   em C intercala dois avisos e também testa a troca de geração.
5. O leitor recusou 194 relatórios HID de setas porque esperava 98 como nas
   letras. O sucessor exige a contagem exata por cenário. Depois, ao comparar
   o JSON, as sequências de CPUs e tempos voltaram como listas e a memória
   do leitor ainda usava tuplas. Corrigimos os tipos na origem, conferimos
   todos os valores antigos e exigimos uma nova série de dez partidas e sua
   reprodução. As duas recusas continuam arquivadas.

### 13.2. Verificações em conjunto

1. O HobbyOS implementa a espera por condição ou prazo na fila modal
   e mantém o processamento adiado de eventos USB por controladora.
   A implementação é autoral. O pacote registra os hashes das fontes
   consultadas para a comparação conceitual.
2. Em produção e em laboratório, a leitura de pixels e a espera modal
   passaram com 46 recusas em cada perfil. A variação de memória
   0 → 64 → 192 → 128 → 0 KiB passou sob carga, em repouso e com 256 MiB
   de RAM. Os 30 quadros somaram 23.774.720 pixels e 51 recusas do leitor.
3. Com 257 tarefas extras, o monitor registrou 269 linhas em três páginas.
   Dez quadros completos e 258 retiradas de pilha. O maior intervalo foi
   de 84 ms para pedido de 50 ms. Na criação e saída de 10.000 tarefas,
   foram 625 mudanças de geração, 48 quadros e 10.002 retiradas. Nesse
   ensaio o maior intervalo foi de 53 ms. Na etapa 12, com outras cargas
   no hospedeiro, os maiores intervalos foram 159 e 52 ms, respectivamente.
   As condições de carga limitam a comparação direta.
4. Os dez comandos de diagnóstico do monitor e dez sessões de abertura e
   encerramento passaram. O monitor do escalonador distinguiu a tarefa fixa
   na CPU 1 da tarefa que executou nas CPUs 3 e 2. As filas passaram com
   100.000 eventos concorrentes. A reprodução cobre hub USB, controladoras
   distintas, PS/2 e diagnóstico após falhas. O ensaio da controladora
   registrou 20 ativações, 15 inícios recusados, duas remoções e 69.632 bytes
   mantidos em quarentena conforme a regra de propriedade de DMA.


O pacote privado `phase13.tar.zst` em `~/.local/state/hobbyos/platform-7d23c02/`
passou na conferência dos 72.306 arquivos, antes e depois da reprodução.
O roteiro `offline13` extraiu outra cópia, com leituras do projeto original
bloqueadas por Landlock no processo principal e em seus filhos. A reprodução
gerou `verify13.log` e `ledger13` idênticos aos originais. Foi uma reanálise
dos registros brutos. A validação em hardware continua na etapa 16.

| Identificação | SHA-256 |
| --- | --- |
| Pacote | `b86d85b4a3ee793900301d57aba972399b662c6c2ff581763c0f1ee7ad2cfd17` |
| Produção | `4cff433b49a54b28c588bd7016eff456b65ab8e85713cddd5b3826ac8489bbec` |
| Laboratório | `99e674aa6a93d1e45d827695ceedab2eb89156c0b11b77c3b7b30db939786041` |
| Tempo de resposta | `5beb0820bad9e635d8741b273cd4d20d402b3a75b6013fc50739283113a98ca4` |
| Rajadas | `bd168e75da045d9192965aecdfc2b5d5324e3cd1f58238541990f05ed4b5daa0` |

## 14. Escala de CPUs, memória e migração · PASS TOTAL local

A [leitura dos resultados](ESCALA.md) separa capacidade instalada, custo de
coordenação, preferência NUMA e retomada de tarefas. O kernel e o carregador
foram congelados em `d171a79`. A revisão `e6617f6` alterou apenas dois
arquivos de validação hospedada da travessia NUMA. As imagens são as mesmas.

1. **24 partidas no notebook.** Doze combinações de CPU, RAM e tarefas,
   quatro geometrias NUMA, dois pares de migração e seis partidas do teste
   de boot de produção. Este último inclui a recusa do carregador antigo,
   da entrada incorreta e do cabeçalho truncado. O ELF do laboratório
   comum ficou idêntico ao da etapa 13. Na produção só mudou o identificador
   de fonte da mensagem de boot, com RX desligado.
2. **Escala.** Foram 3.848 confirmações individuais de invalidação no ciclo
   de vida das pilhas das tarefas de carga. O leitor cruzou endereço virtual,
   geração, raiz ativa, intervalo, operação, emissor, destinatário e APIC,
   incluindo slots acima do 31. Maior pedido de 94,999 ms, limite de 1 s.
   A matriz recusou 804 alterações deliberadas. O trabalho por partida
   permaneceu em 768 publicações e 96 pedidos de pausa, com limites de
   30 s para preparação e 30 s para a carga.
3. **Memória e migração.** Quatro partidas virtuais com 48 combinações
   de CPU e nó, oito rodadas por combinação e duas leituras cronometradas
   por rodada. Distâncias invertidas mudaram o destino de reserva em
   quatro nós. A captura de migração foi verificada por serial e leitura
   da memória do convidado, com 80 retomadas e 16 transferências.
4. **C hospedado.** 45 execuções de capacidade, 115 de estoques em 23
   tamanhos, 84 casos positivos de escala, 54 cenários de migração e
   24 combinações positivas de NUMA incluindo a verificação de endereços.
   As execuções aplicáveis incluem normal, UBSan e ASan. Na escala,
   4.200 alterações de registros, 63 falhas injetadas e 14 variantes de
   código foram recusadas. Em NUMA, 17 variantes foram recusadas e as
   leituras vigiadas coincidiram com as originais. O limite de 2 KiB
   por quadro de pilha passou no laboratório de escala.

### 14.1. Onde houve falha

1. O primeiro piloto chamou o contador local com interrupções habilitadas.
   O contador recusou a amostra. A sonda agora salva e restaura o estado
   de interrupções apenas durante a leitura que exige essa proteção.
2. Em 24 CPUs virtuais o cronômetro global das travas coincidiu com duas
   quarentenas de pilha, uma antes e uma depois da correção da leitura
   local. Os pedidos 28 e 29 falharam com estado de timeout. No primeiro,
   a máscara já estava completa. No segundo, faltavam os slots 22 e 23.
   Em outra partida, quatro tarefas completaram só 488 de 768 publicações
   no prazo. A fonte era HPET e o cronômetro coletava inclusive dentro
   da trava global do validador. Não há identificação causal exclusiva
   do atraso de cada confirmação.
3. O experimento passou a cronometrar diretamente as 768 aquisições da
   carga, preservando as contagens e a validação de dependências de todas
   as classes. A repetição em HPET com 24 CPUs e 4 ou 24 tarefas passou.
   O ensaio não qualifica o uso de cronômetro global de todas as travas
   em HPET com mais CPUs virtuais que CPUs lógicas. Prazos, quarentena,
   política de escalonamento e período de 1 ms permanecem intactos.
4. Os pilotos, os controles que falharam e o erro inicial do lançador
   hospedado ficam no pacote privado. As medições preliminares de estoque
   coincidiram com um piloto. O resultado publicado usa outra execução
   com o QEMU fechado, afinidade fixa e duas ordens de medição.

### 14.2. Como reproduzir

A partir da raiz na revisão dos leitores, use diretórios novos para cada
perfil. O exemplo considera `OUT` absoluto e a imagem de produção em
`$OUT/prod`. O kernel de medição é de uso exclusivo em laboratório.

```bash
mkdir "$OUT/scale"
git archive e6617f6 | tar -xf - -C "$OUT/scale"
make -C "$OUT/scale" -j6 image SELFTEST=1 SELFTEST_AUTORUN=0 SCALING_PROBE=1
for s in cpu-scaling numa-probe migration-probe
do
  python3 -IB "scripts/test-$s.py" --image "$OUT/scale/hobbyos.img" --output "$OUT/$s"
  python3 -IB "scripts/test-$s.py" --replay "$OUT/$s"
done
for s in scaling numa migration
do
  python3 -IB "scripts/test-$s-probe-host.py" --output "$OUT/$s-host"
  python3 -IB "scripts/test-$s-probe-host.py" --replay "$OUT/$s-host"
done
python3 -IB scripts/test-stock-scaling.py --kernel "$OUT/prod/kernel.elf" --output "$OUT/stock"
python3 -IB scripts/test-stock-scaling.py --replay "$OUT/stock" --kernel "$OUT/prod/kernel.elf"
bash scripts/test-capacity-host.sh "$OUT/capacity"
```

O pacote privado `phase14.tar.zst` está em
`~/.local/state/hobbyos/platform-7d23c02/`. O roteiro `offline14`
conferiu 27.522 arquivos em nova extração e reproduziu `verify14.log`
e `ledger14` byte a byte com acesso ao projeto original recusado no
processo principal e nos filhos. É uma nova análise dos registros brutos.
A etapa 16 continua responsável pelo i9 e pela prova física multinó.

| Identificação | SHA-256 |
| --- | --- |
| Pacote | `ab814853c2a517ec9ee3fe0acedc51abbd9bc37f0922e10dcbf69f6456e55f39` |
| Produção | `dd1ff0a77002e319d94e8d51ad432cd19f619d5136fd75eec5d11bd10cfa7aae` |
| Laboratório comum | `45ef98db6ac32abc07e6c3090f436429b8269aebc2c2aebff9cdc8c3ce0940e8` |
| Laboratório de escala | `a1db0db32a29b66c8691931aa7e9eebce5a52029bec8de1cafb0a99676d776ee` |

## 15. Integração e reprodução em software · PASS TOTAL

Em 31/12/2026, a revisão `bcbf2be` passou pela integração com os dois
leitores de recuperação atualizados em `3ed6728`. O código de bootloader
e kernel permaneceu congelado. As [imagens, resultados, ocorrências e
instruções de reprodução](INTEGRACAO.md) identificam o escopo da prova.

1. As seis construções conferiram com 1.612 entradas por árvore. O GRUB
   virtual iniciou as três candidatas e o código lido de volta na memória
   coincidiu byte a byte com o segmento executável da opção escolhida.
2. Os três blocos hospedados passaram em 79 suítes. Nas 108 sessões
   virtuais, a prova incluiu inicialização, ACPI, PCI, energia, USB,
   isolamento, diagnóstico, memória ao vivo, pressão, latência e escala
   até 129 CPUs. A conferência em C chegou a 2.048 posições de CPU.
3. Das 100 setas no monitor, 99 foram atendidas em até 0,469 ms, do
   encaminhamento ao fim do desenho. Em dez sessões separadas, os 409
   eventos de entrada conciliados não tiveram perdas ou duplicações.
   A referência histórica de 50 µs permaneceu **EXCEEDED** em 722 de
   323.151 janelas com interrupções desabilitadas.
4. Uma nova extração conferiu o manifesto de 54.382 arquivos antes e
   depois da releitura. O Landlock recusou acesso ao projeto original
   no processo principal e no filho. Os relatórios `verify15.log` e
   `ledger15` coincidiram byte a byte. O pacote privado `phase15.tar.zst`
   tem SHA-256
   `8c9d170ee3ad3be000573eb179bef2c36340fd23323837fb622c27e6feb88802`.

## 16. Conferência do i9 · Em andamento

William autorizou a etapa física após o aceite em software. As duas MCFG e
a árvore USB observadas no sistema de referência exigiram correções. A [nova integração e
os registros do i9](HARDWARE.md) identificam `cdc50ca`, os testes e a mídia.
A primeira partida de laboratório falhou após o teste ao vivo. A revisão
`ef760f4` corrige a remoção indevida do teclado quando outro hub falha.
O novo perfil de [controle serial](../serial-console.md) automatiza as
consultas de laboratório. Na revisão `157023a`, a nova integração e a
reprodução isolada passaram. As três imagens e as duas sessões extras
pela serial passaram no KVM do i9. A remoção do teclado continua sendo
uma falha física em aberto até a nova prova diretamente no i9. A segunda
partida física parou na [recusa do sexto comando](HARDWARE.md#14-interrupção-no-sexto-comando-do-laboratório)
após retirar o hub. A coleta preservou os dados originais e não liberou
nenhum dos 13 reinícios programados. A consulta de diagnóstico posterior
confirmou a continuidade do teclado. Na partida seguinte o hub começou
desconectado. O [ensaio de conexão](HARDWARE.md#15-reinício-local-e-conexão-com-o-sistema-em-funcionamento)
identificou os três aparelhos. A confirmação do inventário na retirada
e na reconexão veio com a revisão seguinte.

### Nova conferência da recuperação USB no i9

A [retirada do hub](HARDWARE.md#16-o-hub-não-voltou-na-porta-10) passou
com um único evento no teclado. A reconexão falhou. Na mesma porta,
[o sistema de referência também registrou erros](HARDWARE.md#17-o-mesmo-hub-no-sistema-de-referência)
com o hub vazio. A raiz 5 foi escolhida e medida no i9 antes da próxima
rodada. Os resultados da raiz 10 permanecem registrados.

A [revisão af92b05](HARDWARE.md#18-recuperação-limitada-na-porta-raiz)
passou novamente pelos seis perfis, 81 suítes hospedadas, 111 sessões
virtuais e releitura isolada. A [qualificação complementar](HARDWARE.md#19-qualificação-de-software-da-revisão-af92b05)
inclui dez sessões virtuais de controle no notebook e cinco no KVM do i9.
Uma tentativa no KVM parou antes do GRUB e permanece registrada separadamente.

A terceira partida de `af92b05` confirmou o inventário de 11 → 8 → 11,
a entrega de uma seta com o hub ausente, dez quadros de memória ao vivo
e 512 rodadas de carga. A memória da tarefa de controle ficou em zero.
Os nove intervalos entre amostras do monitor variaram de 749,44 a
750,96 ms, com mediana de 750,06 ms. Esse dado mede a frequência de
atualização e não mede o custo de desenhar a tela. O teclado permaneceu
conectado, mas o monitor não registrou a seta exigida. A série parou
antes do primeiro reinício automático. A [evidência parcial](HARDWARE.md#23-o-teclado-no-i9-após-a-reconexão-e-a-carga)
fica separada da aceitação física.

Em outra partida, o [TASKMAN interrompeu a verificação no sexto
quadro](HARDWARE.md#26-por-que-o-taskman-fechou-antes-do-esc). A tarefa
selecionada mudou de 41 para 43. O teclado permaneceu conectado. A
conferência posterior confirmou a tradução de ← na interface ativa.
A sessão interrompida não registrou os códigos das teclas. A captura
fica preservada com zero reinícios automáticos.

**Prova conjunta aprovada no i9.** A [nova partida do laboratório](HARDWARE.md#27-três-entradas-físicas-e-retorno-ao-grub)
confirmou os três eventos físicos, o Esc separado pela COM, a reconexão
do hub, dez quadros do TASKMAN e 512 rodadas sem violação. A releitura
confirmou o primeiro retorno ACPI ao GRUB. Na partida seguinte, o
[terminal recusou o comando](HARDWARE.md#28-o-terminal-recusou-uma-solicitação-de-migração)
antes do início da primeira migração. Essa recusa encerrou a série e
não forneceu amostras de desempenho.

**Retomada e fechamento no i9.** Após uma recuperação local, preservamos
a prova do teclado e o primeiro retorno. William limitou a bateria a três
reinícios automáticos no total. Os [dois ensaios de migração](HARDWARE.md#29-três-reinícios-automáticos-e-duas-medições-no-i9)
somaram 80 amostras de carga e 16 transferências. Cada ensaio terminou
com um retorno automático ao GRUB. Na [produção](HARDWARE.md#30-produção-com-teclado-local),
`mem`, `cpu` e `pci` passaram pelo teclado local com a serial só de saída.
O leitor do notebook guardado em `d51498e` reproduziu as duas medições.

**Limites da etapa 16.** O resultado `PASS_SHORT_I9` cobre as três
transições combinadas. Uma partida SMT e uma P ↔ E não bastam para
comparar os quatro pares com três repetições. O i9 expôs um único nó.
A prova de memória remota exige dois ou mais nós físicos. A etapa
continua sem PASS TOTAL.

## Energia após a bateria reduzida

**Desligamento físico confirmado no i9 pela UEFI.** A
[captura e a observação de William](HARDWARE.md#31-desligamento-no-i9)
confirmam o desligamento na PRIME Z690-A com o kernel `8a98f08`.
O firmware forneceu um registro de reinício válido e o kernel registrou
`s5=incomplete`. O caminho direto de desligamento ACPI continua pendente
nessa placa. Os [três retornos anteriores ao GRUB](HARDWARE.md#29-três-reinícios-automáticos-e-duas-medições-no-i9)
comprovam o reinício da revisão anterior. A revisão nova tem prova de
reinício em VM. Esta correção não repete toda a matriz da etapa 15.

### Como o kernel decide

1. **Atualizar o carregador e o kernel juntos.** A versão 2 do `BootInfo`
   tem 656 bytes. Leva campos selecionados do SMBIOS e os endereços físicos
   das tabelas de serviços e de atributos de memória da UEFI. A versão
   pública vem de [version.h](../../shared/version.h). O bit `0x2` de
   `required_flags` registra a descoberta do protocolo de BIOS legada.
   Os demais bits continuam reservados. Um leitor antigo que só admite
   zero recusa o cabeçalho com esse sinal.
   O carregador verifica a origem dos dados no mapa
   final e respeita o firmware que declara `ResetSystem` indisponível.
2. **Desligar.** Para usar os controles ACPI, o leitor verifica o pacote
   de raiz `_S5` e analisa o caminho de `_TTS(5)` e `_PTS(5)`, quando
   presentes. Só aceita uma preparação sem efeitos externos. O argumento
   5 identifica o estado pedido. Os valores dos registradores vêm da placa.
   Antes da escrita final, o kernel reconfere o modo ACPI e limpa apenas
   `WAK_STS` se os blocos de eventos forem válidos. Um S5 ausente,
   incompleto ou fora do subconjunto aceito permite tentar o desligamento
   UEFI. Uma definição de S5 em conflito causa recusa.
3. **Reiniciar.** A ordem usual é registro ACPI, controlador 8042 anunciado
   e livre, depois reinício a frio pela UEFI. As [38 condições por
   modelo](REINICIO-X86.md) selecionam a preferência por ACPI, 8042, UEFI,
   sequência do chipset CF9 ou BIOS legada. A lista de modelos sozinha
   jamais autoriza uma escrita. Uma falha tripla no processador é a última
   alternativa de reinício após a parada confirmada das demais CPUs.
4. **Chamar a UEFI.** O kernel confere a assinatura, o tamanho, o CRC e o
   endereço de `ResetSystem`. A tabela de atributos de memória (MAT) pode
   separar código e dados dentro da mesma região. O mapa privado da chamada
   mantém a entrada executável e somente para leitura. Páginas graváveis
   ficam sem permissão de execução. A chamada final só ocorre após parar
   USB e DMA, drenar o trabalho pendente e estacionar as demais CPUs.
   Se a chamada preferencial retornar, o kernel verifica se uma rota
   independente ainda pode funcionar. Só chama a UEFI uma vez.
   Um pedido de desligamento nunca se transforma em pedido de reinício.

### Como conferir as regiões protegidas

1. Digite `mem regions` para a primeira página e `mem regions 2` para a
   segunda. O comando percorre o mapa físico guardado no boot, com até
   1.024 descritores. Inclui regiões reservadas, serviços de boot, áreas
   protegidas, memória persistente e tipos desconhecidos. O limite final
   de cada intervalo é exclusivo. O comando lê os descritores sem acessar
   o conteúdo dos endereços exibidos. `mem` continua mostrando o uso atual.
2. `RP` indica proteção de leitura, `RO` somente leitura, `XP` proteção de
   execução e `RT` uso em tempo de execução pelo firmware. Os atributos
   brutos pertencem ao mapa UEFI original. Eles podem diferir das
   permissões do kernel ou das subdivisões mais precisas indicadas na MAT.
3. A linha `[EFI_MAP]` na COM conta todas as regiões e separa os pedidos
   de mapeamento do firmware em código, dados, dispositivos e outros.
   Uma mesma região pode ter várias proteções. As contagens de páginas
   excluem a pilha da chamada e ficam zeradas se a preparação falhar.
   `[POWER_FIRMWARE]` indica o primeiro requisito que falhou. O limite
   de 49.152 entradas finais e 128 tabelas privadas continua explícito.
4. O teste hospedado cobriu 162 casos e 1.128 descritores por perfil
   em quatro perfis. Na VM com GRUB, a captura inicial perdeu dois espaços
   na segunda página. O leitor passou a esvaziar a serial também durante
   o intervalo entre teclas. A conferência seguinte comparou endereços e
   atributos das 137 regiões em 18 páginas com a leitura independente por
   QMP. O teste de energia confere os totais de `[EFI_MAP]` com a memória
   de cada VM UEFI. A [reprodução da geometria do i9](HARDWARE.md#31-desligamento-no-i9)
   usa dados sintéticos para o conteúdo do firmware e confere as páginas
   reais da implementação C, inclusive nos limites de cada intervalo.

### O que foi verificado

1. **C hospedado.** Por compilação, os testes exercitaram 181 casos de
   entrega EFI, 1.333 de seleção por modelo, 246 de preparação da UEFI e
   218 da sequência de energia. Rodaram em modo normal, UBSan e ASan. O
   teste de `WAK_STS` verifica 66.326 casos sintéticos. A repetição com as
   FADT salvas do i9 e do Q35 somou dois casos por modo com escritas
   simuladas. As 38 regras foram verificadas com identidades sintéticas.
2. **QEMU/KVM com OVMF, q35 e teclado USB.** Com uma e quatro CPUs, o QMP
   observou `RESET` seguido de nova partida e `SHUTDOWN` seguido de saída
   normal do processo. As quatro sessões ACPI somaram seis partidas.
   Em duas sessões adicionais, o conflito em S5 e o cancelamento da parada
   das CPUs preservaram comandos pelo teclado.
3. **UEFI.** A primeira tentativa de desligar no OVMF gerou `RESET` e foi
   recusada. A correção passou a distinguir as páginas graváveis dentro
   de uma região de código. O teste relê a MAT, o CRC da tabela e a
   identidade da máquina pela memória da VM. Para cada quantidade de CPUs
   são três sessões, totalizando seis sessões e dez partidas por imagem.

| Pedido | Condição exercitada no QEMU | Evidência esperada |
| --- | --- | --- |
| `shutdown` | Produção com uma SSDT que o leitor estático não resolve | `uefi-shutdown` e desligamento do convidado |
| `restart` | Cópia identificada do kernel com ACPI e 8042 indisponíveis na seleção de reinício | `uefi-reset` e segunda partida |
| `restart` | Produção com SMBIOS simulado do TravelMate X514-51T | Política `acer-x514-51t`, motivo `platform-preference` e segunda partida |

Essa matriz UEFI passou tanto em produção comum quanto com `BOOT_MENU=1`.
O segundo perfil verifica o carregador compilado para o menu. As provas
físicas exigem observar o retorno ao GRUB ou o desligamento da máquina.
Silêncio na COM ou o registro `[POWER_FIRMWARE] reset-system=ready` sozinho
não confirma que a ação ocorreu.

### Como reproduzir em software

Execute na raiz de uma cópia de trabalho dedicada, com Bash, GCC, GNU-EFI,
Python 3, os arquivos de desenvolvimento da zlib, mtools, QEMU, OVMF e
acesso ao KVM. `make production-image` limpa os produtos da compilação
anterior. Os comandos guardam os resultados em um diretório novo e
enviam os pedidos de energia apenas às máquinas virtuais.

```bash
set -eu
OUT=$(mktemp -d)
echo "$OUT"
make deps-check
bash scripts/test-efi-handoff.sh "$OUT/loader"
bash scripts/test-efi-reset.sh "$OUT/efi-reset"
bash scripts/test-efi-runtime-layout.sh "$OUT/mapa-i9"
bash scripts/test-mem-regions.sh "$OUT/regioes"
python3 -I -B scripts/test-memory-page-counts.py
bash scripts/test-power-policy.sh "$OUT/modelos"
bash scripts/test-power-discovery.sh "$OUT/descoberta"
bash scripts/test-power-wake.sh "$OUT/wake"
python3 -I -B scripts/test-acpi-power-plan.py --output "$OUT/plano"
python3 -I -B scripts/test-aml-static.py --output "$OUT/aml"
python3 -I -B scripts/test-power-sequence.py --output "$OUT/sequencia"
python3 -I -B scripts/test-power-smp.py --output "$OUT/smp"

make -j4 production-image
cp hobbyos.img "$OUT/producao.img"
for cpus in 1 4
do
    python3 -I -B scripts/test-platform-power.py --smp "$cpus" \
        --image "$OUT/producao.img" --output "$OUT/acpi-$cpus"
done
python3 -I -B scripts/test-power-refusal.py \
    --image "$OUT/producao.img" --output "$OUT/recusa"
python3 -I -B scripts/test-uefi-power.py \
    --image "$OUT/producao.img" --output "$OUT/uefi"

make -j4 production-image BOOT_MENU=1
python3 -I -B scripts/test-uefi-power.py --boot-menu \
    --image hobbyos.img --output "$OUT/uefi-menu"
```

Os testes virtuais devem produzir `PASS_PLATFORM_POWER` para cada quantidade
de CPUs, `PASS_POWER_REFUSAL` para as duas recusas e `PASS_UEFI_POWER` para
cada perfil UEFI. Confira os registros `receipt.json` dos respectivos
diretórios. O teste UEFI preserva também o arquivo `reset.patch` que
identifica a alteração exclusiva da cópia de teste.

Para repetir as verificações com tabelas salvas, acrescente ao comando
de `test-power-wake.sh` os pares de arquivo e porta esperada
`"$FADT_I9" 0x1800 "$FADT_Q35" 0x600`. O teste de AML aceita
`--qemu-acpi "$CAPTURAS"` quando o diretório contém os cinco arquivos
`dsdt.bin` das sessões `single`, `numa2`, `numa4`, `duplicate` e
`observation`. Assim os 177 casos sintéticos recebem mais cinco entradas
por compilação.

## C17. Compatibilidade de energia

**Conclusão em 31/12/2026.** [Os dois comandos passaram nos três ambientes
combinados](#9-aceite-de-restart-e-shutdown). O resultado cobre as rotas
observadas em cada um.

**Resultado físico anterior à versão 0.5.** Passaram os testes no notebook, as
oito sessões no KVM do i9 e a [prova física na PRIME Z690-A](HARDWARE.md#32-c17-no-i9).
O reinício usou o registro ACPI e o desligamento usou a UEFI.

**William, a primeira frente cobre `shutdown` e `restart`.** Abra `acpi power`
para ver o que a máquina anunciou neste boot. O comando é de consulta.
Não pede reinício, não ativa ACPI e não testa as portas do teclado. Os
testes ao vivo dos dispositivos são feitos na hora de executar o pedido.

### 1. O que muda na decisão

| Condição | Desligamento | Reinício |
| --- | --- | --- |
| ACPI clássico válido | Usa os controles PM1 e os tipos de S5 da placa. | Tenta o registro de reset da FADT, o 8042 se admitido e a UEFI a frio. As [exceções por modelo](REINICIO-X86.md) podem alterar a prioridade. |
| ACPI reduzido | Prefere UEFI. Pode usar um par de registros de 8 bits em portas de E/S ou memória. | Prioriza a UEFI a quente. No perfil QEMU identificado sem 8042, escolhe a frio. Se a UEFI não está disponível, avalia os registros admitidos. |
| Preparação de S5 ausente ou incompleta | Pode usar a UEFI. | O reset independe de S5. |
| Registro em conflito ou tabela alterada | Não escreve no registro recusado. | Confere a origem e os conflitos antes de escolher o método. |
| A primeira escrita não surte efeito | No PM1, mede dez segundos e revalida os controles antes de repetir uma vez. Pode recorrer à UEFI. | Testa as alternativas admitidas. Se o 8042 ficar ocupado depois da parada das outras CPUs, ainda pode chamar a UEFI. |

A validação repete o tamanho mapeado, a assinatura, a soma de verificação
e o plano de registradores antes de agir. O kernel confere as duas formas
de descrever os blocos de controle, eventos, temporizador e GPE. Uma mesma
porta não pode receber comandos incompatíveis. O leitor aceita a declaração
de reset a partir da revisão 2 da FADT, quando o campo existe, o suporte
foi anunciado e o registro passa nas verificações. O 8042 continua exigindo
a declaração própria. O serviço UEFI tem verificações separadas para a
tabela, a entrada de código, suas permissões e os descritores de memória.

Em ACPI reduzido, o HobbyOS prefere o reinício a quente pela UEFI e
tem uma exceção verificada para o
[OVMF sem 8042](REINICIO-X86.md#6-reinício-com-acpi-reduzido). Para desligar,
a 0.5 também prefere a UEFI. Usa o [par de registradores de sono e
estado](../../kernel/src/power/sleep_mmio.c)
se o serviço estiver indisponível ou se a chamada retornar e a alternativa
passar nas verificações. Um firmware que não devolve o controle
pode impedir qualquer tentativa posterior.

### 2. O que o i9 informa

A reprodução local usa as tabelas coletadas na PRIME Z690-A.
O leitor aceita mais formas de [descrever S5](https://uefi.org/specs/ACPI/6.6/07_Power_and_Performance_Mgmt.html#sx-system-states),
inclusive o pacote com os dois tipos em um único inteiro. Também entende
retornos de pacotes, variáveis locais e auxiliares limitados sem efeitos
externos. Uma condição que depende de um nome global mutável não serve
para concluir que um ramo de preparação seja inofensivo.

| Conjunto fornecido ao leitor | Blocos AML aceitos | Blocos sem suporte | Registro de reinício | S5 |
| --- | ---: | ---: | --- | --- |
| DSDT e 12 SSDTs do boot | 5 | 8 | `0xcf9`, valor `0x06` | incompleto |
| Os mesmos blocos e mais oito SSDTs carregadas pelo hospedeiro | 9 | 12 | `0xcf9`, valor `0x06` | incompleto |

A FADT indica PM1a em `0x1804` e não anuncia o 8042. A inclusão dos blocos
dinâmicos é uma experiência com os arquivos na ordem numérica da coleta,
com endereços sintéticos. Não reproduz a execução do firmware. O pacote
`_S5` isolado contém os valores 7 e 0. A DSDT contém uma condição dinâmica
que usa `MPGN` e a preparação `_PTS` depende de operações de hardware.
Usar só os dois valores ignoraria essa preparação. Tanto a [primeira prova
de desligamento](HARDWARE.md#31-desligamento-no-i9) quanto a
[repetição na C17](HARDWARE.md#32-c17-no-i9) usaram a UEFI.

### 3. Evidência local da primeira frente

Identidade das fontes de execução `65b87ac26c6cd789`. O mesmo kernel de
produção foi gerado com o carregador normal e com `BOOT_MENU=1`. SHA-256
do kernel `e7082107fa034473ee5b309d4bb997eb96776206deafbaf7516b8fc78bd22b30`.
A produção manteve a serial só para transmissão.

1. **Leitores e sequência.** Nos modos normal, UBSan e ASan, cada
   compilação passou em 134.753 casos de descoberta, 329 de plano ACPI,
   314 de transição, 1.333 de seleção por modelo, 66.352 de eventos de
   despertar incluindo duas FADTs salvas e 319 de serviços UEFI. Os
   26 defeitos introduzidos deliberadamente na sequência foram detectados.
   O leitor AML passou em 306 casos sintéticos e cinco DSDTs por modo.
   O maior quadro de pilha medido teve 1.136 bytes. O ensaio de parada
   dos processadores completou 30 execuções.
2. **Produção no QEMU/KVM.** Reinício e desligamento clássicos passaram
   com uma e quatro CPUs. As verificações UEFI passaram nas duas builds
   do carregador, seis sessões e dez partidas por build. Uma cópia de teste
   remove as opções de porta para isolar a UEFI. As duas recusas previstas
   por conflito de S5 e cancelamento da parada de CPUs mantiveram a
   recuperação. As provas de boot, placa e inventário ACPI também passaram.
3. **Consulta.** Duas VMs com quatro CPUs, uma com S5 disponível e outra
   com S5 incompleto, executaram duas consultas cada. As tabelas observadas
   permaneceram idênticas, o terminal voltou a aceitar `mem` e não houve
   transição de energia.
4. **Placa simulada.** O [teste do ACPI reduzido](../../scripts/test-reduced-power.py)
   injeta uma FADT em uma cópia da EFI exclusiva para KVM. O kernel de
   produção permanece idêntico. O teste registrou `0x80` no estado e
   `0x20` no controle, nessa ordem. As portas simuladas só gravam os
   bytes. A UEFI concluiu o desligamento, com evento `SHUTDOWN` originado
   pelo convidado. O reinício a frio sem 8042 e o reinício a quente com
   8042 produziram `RESET` e uma segunda partida válida em cada perfil.
5. **Falhas mantidas no histórico.** A primeira tentativa a quente sem
   8042 expirou após entrar no firmware. O diagnóstico registrou `0xfe`
   na porta `0x64` sem evento de reset. O controle positivo com 8042
   motivou a regra específica. Os testes de sobreposição de portas
   detectaram 119 divergências no leitor anterior. A revisão também
   corrigiu a aceitação de um predicado AML mutável e a classificação
   de uma tabela que esgotava o limite de termos. Uma execução de consulta
   com fontes em alteração foi recusada. Os resultados acima usam a árvore
   congelada e uma nova compilação.

### 4. O i9 como hospedeiro

O QEMU 10.2.1 usou KVM, 24 CPUs virtuais, o OVMF do notebook e discos
virtuais temporários. Os oito casos somaram 13 partidas. O i9
continuou ligado. O ensaio não usou o SanDisk nem reiniciou a placa.

| Caso | Resultado observado |
| --- | --- |
| 1 e 2. ACPI clássico | `restart` voltou ao kernel e `shutdown` encerrou o convidado. |
| 3. S5 incompleto | A UEFI desligou o convidado. |
| 4. Portas indisponíveis | A cópia de teste `3132f1efad95fb8a` voltou ao boot pela UEFI. |
| 5. Modelo Acer simulado | A produção preferiu UEFI, reiniciou e completou outra partida. |
| 6. Controle reduzido sem efeito | A VM recebeu os bytes em ordem e desligou pela UEFI. |
| 7 e 8. Reinício com ACPI reduzido | O convidado sem 8042 voltou a frio. O convidado com 8042 voltou a quente. |

Nas cinco primeiras sessões, a EFI foi compilada com `BOOT_MENU=1`.
Nas três últimas, a EFI de teste descreveu os registradores simulados.
O kernel de produção teve o mesmo SHA-256 nas sete sessões em que foi
usado. O cenário 4 alterou só a disponibilidade das rotas de porta na
cópia de teste. A releitura das capturas no i9 e uma segunda releitura
no notebook conferiram com o recibo SHA-256
`ae6c12bd79c8e11fcf199301f811586abe875c4d8bd2b8ba8dec0e1350e1d46e`.

### 5. Mensagens do terminal

Na revisão `e0500a6`, o terminal mostra uma vez `Shutting down...` ou
`Restarting...`. Se o pedido for recusado, a tela informa o motivo e
indica `acpi power`. A COM mantém cada escolha e o motivo da alternativa
UEFI. Depois da parada das CPUs auxiliares, uma falha terminal continua
registrada apenas na serial.

O [teste do código de saída](../../scripts/power-output-host.c) conferiu
20 casos em cada modo normal, UBSan e ASan. A sequência de energia passou
nos 314 casos por modo. A imagem de fontes `10a1c088b9bdf896` passou no
QEMU/KVM em consulta, ACPI clássico com quatro CPUs, ACPI reduzido,
UEFI e recusa com recuperação. A saída do console foi conferida pelo
teste em C. As VMs comprovaram as transições e os registros seriais.

### 6. Verificações do HobbyOS 0.5

As fontes de execução têm a identificação `22e920d78c96b6d4`. Os dois
perfis de carregador geraram o mesmo `kernel.elf` com SHA-256
`dfbb12b2714ffee19d12f3149b012108bb951527f185d3889072d0473703ce9a`.
Conferimos por releitura o kernel e o carregador de cada imagem FAT.
A versão aparece no texto da EFI, na abertura do terminal e no retorno
de `version`. A interface de produção continua com 14 comandos e a
serial permanece apenas de saída.

Os 17 grupos de energia passaram em [46 sessões e 72 partidas](COBERTURA-ENERGIA.md#revisão-integrada-do-hobbyos-05).
A conferência dos registros encontrou `rx=0` em todas as partidas.
Os registros de seis VMs de boot, a imagem da tela de `version` e os
testes específicos de BIOS estão separados dessa contagem. O arquivo
local de evidências `energia-05.tar.zst` tem SHA-256
`abc5296fb688439b5b1c847dca03fd6ff09c1a9f7bf84061b9d00922211235f6`.
As tabelas da placa, os registros brutos e as imagens permanecem locais.

| Área | O que se verificou |
| --- | --- |
| Entrega da UEFI | 185 casos de passagem de dados por compilação, incluindo sinal do módulo legado presente, ausente e incoerente. As 27 execuções de reservas passaram, com 50 cenários do adaptador do kernel. |
| Inventário PCI | 93 casos e 11 recusas isoladas por compilação. A análise das janelas ECAM cobriu 208 conjuntos de tabelas em 624 execuções. O reset PCI passou em 44 cenários por compilação. |
| Descoberta | 134.789 casos por compilação. Endereços completos, campos ausentes, limites de tamanho, espaços de endereço e conflitos. |
| Modelos | 38 condições, 1.333 casos básicos, 258 variantes de identificação e 304 decisões de rota. A política de reinício não muda o pedido de desligamento. |
| Decisão e retorno | 420 cenários por compilação e 43 alterações deliberadas do sequenciador detectadas. O teste das mensagens e do relógio cobre 34 casos por compilação. |
| Parada SMP | 30 execuções e 13 mudanças indevidas recusadas. A BIOS legada também exige comprovar o compromisso de parada no processador de boot. |
| BIOS legada | Quatro casos positivos, 66 recusas e quatro recusas do código de preparação por compilação. A estrutura de compatibilidade deve conter os 83 bytes do formato inicial ou pelo menos os 99 bytes do formato estendido. |
| AML | 365 cenários sintéticos e cinco DSDTs salvas do QEMU em três compilações. Foram 1.110 execuções. O maior quadro de pilha mediu 1.120 bytes. |
| Plano da placa | 335 casos por compilação. As duas reproduções do i9 ainda indicam S5 incompleto. A [observação com regiões simuladas](COBERTURA-ENERGIA.md#4-o-que-falta-para-desligar-o-i9-diretamente-pela-acpi) registra a preparação necessária. |

As três compilações em ambiente hospedado usam modo normal, UBSan e ASan.
A prova de transição para BIOS usa uma ROM de teste, com quatro resultados
positivos e dois controles negativos. A execução de 16 bits é obrigatória
nessa prova. Um reset provocado antes da transição não passa.

**Ocorrências preservadas durante o desenvolvimento**

1. Na primeira versão do leitor, o par nulo de endereços de memória era
   classificado como espaço sem suporte. A implementação passou a distinguir
   endereço inválido. A prova passou a comparar os dois endereços de 64 bits.
2. Uma inicialização simulava o plano já publicado, mas o carregamento
   da ROM precisa ocorrer antes dessa publicação. O teste separa as duas
   etapas e exige que falte autorização até a divulgação do plano.
   Uma revisão adicional passou a conferir o tamanho da tabela de
   compatibilidade mesmo quando a soma de verificação é válida.
3. Na prova de PM1 lento, o leitor esperava que a UEFI apagasse o bit
   `SCI_EN`. O OVMF o preservou. A leitura corrigida confere os dois
   valores exatos escritos pelo firmware.
4. Em uma consulta da revisão `feb77474fc635939`, o coletor encerrou o
   QEMU ao ver o resumo do alocador e cortou a última linha de `mem`.
   O leitor agora espera também o registro de topologia completo. O teste
   recusou os 482 prefixos incompletos de um registro e uma contagem de
   CPUs diferente da esperada.
5. Os dois primeiros processos da prova UEFI de `22e920d78c96b6d4`
   terminaram por sinal 15. As execuções parciais não contam. A repetição
   integral dos dois perfis passou com os mesmos binários.

### 7. Revisão dos caminhos mistos e do PM1 em memória

Na revisão posterior a `4da3c67`, os dois carregadores usam o kernel
de fontes `1b41315413f662ed`. Seu SHA-256 é
`ddfd78f156b86d77455e9e7fbedcefb821570473016c80ae9cb0ffbb4868b0e4`.
A releitura das duas imagens FAT confirmou os binários e a versão 0.5.
O teste de tela produziu a mesma imagem do terminal ao executar `version`.
Uma compilação na raiz do projeto confirmou os mesmos dois binários do
perfil normal. A imagem local iniciou no QEMU, exibiu `HobbyOS 0.5` e
desligou. A imagem FAT inclui metadados de criação próprios.

A [bateria de energia](COBERTURA-ENERGIA.md#nova-prova-com-controles-clássicos-e-mistos)
passou em 54 sessões e 80 partidas. Em separado, passaram os seis
cenários de boot e as seis VMs da ponte de BIOS. Cada cópia de compilação
foi comparada com os 1.684 arquivos de fontes e testes do projeto.
O pacote local `energia-05-final.tar.zst` tem SHA-256
`e65208f6800389bea437c60213c01867a458b22a4c8b3d358cd633847c3dda62`.
Uma nova extração dos registros, binários e fontes reproduziu a mesma
contagem e os mesmos hashes das 54 sessões. Os testes de PM1, despertar
e inventário ACPI foram recompilados e executados nessa cópia. A
reconferência dos registros reutiliza as capturas das VMs originais.

1. **PM1 em memória.** O [teste em C](../../scripts/power-pm1-mmio-host.c)
   executa o leitor de tabelas, o mapeador e a sequência de energia.
   Substitui a instalação de páginas, o barramento e a máquina física.
   Exercita 35 cenários por compilação, incluindo as 15 combinações com
   ao menos um dos quatro registros em memória. A palavra de estado
   recebe somente `0x8000`. O teste verifica a ordem e os valores nos
   dois bancos, a segunda tentativa, a recuperação pela UEFI e a recusa
   se o estado ou o firmware mudar. Sem o banco B, todas as operações
   se limitam ao banco A. O caminho de pânico mantém os controles de
   porta disponíveis quando só os eventos estão em memória.
2. **Endereços e sobreposição.** O teste dos registros de despertar
   cobre 66.363 casos por compilação com a tabela do i9. A descoberta
   de energia cobre 265.871 por compilação. O inventário ACPI passou em
   90 execuções do catálogo, 90 do comportamento histórico das portas
   e 90 da descoberta passiva. A integração da placa passou nos 56 casos.
3. **Sequência de reinício.** São 482 cenários por compilação, 54
   alterações deliberadas recusadas e 52 casos de saída e temporização
   por compilação. A prova separa o intervalo entre leituras do 8042
   ocupado do intervalo entre pulsos de reinício. Perder o relógio não
   autoriza enviar um comando ao controlador ocupado.
4. **AML.** São 444 cenários sintéticos e cinco DSDTs salvas do QEMU
   em três compilações. O maior quadro de pilha mediu 1.312 bytes.
   Os auxiliares inteiros admitem de zero a sete argumentos e um retorno
   simples usado como expressão. O número de passos, os operandos e a
   profundidade continuam limitados. A execução com acesso direto aos
   dispositivos da placa segue pendente.

**Problemas encontrados ao integrar**

1. Um descritor de reset de 32 bits em `0x5fe` poderia ocupar o início
   do bloco de eventos em `0x600`, mesmo recusado pelo leitor de reset.
   Dois testes reproduziram o conflito. A verificação agora considera
   toda a largura, o deslocamento em bits, a unidade de acesso e o
   tamanho mínimo do bloco. Os dois testes passam com a correção.
2. Um evento de 32 bits com início deslocado em um bit alcançava o
   controle vizinho. O teste passou a distinguir a colisão da largura
   inválida isolada, afastando o vizinho apenas no segundo cenário.
3. O inventário esperava recusar qualquer controle em memória. A nova
   prova confere o endereço físico completo, ausência de porta e zero
   acessos durante a descoberta. Um evento que exija acesso de 32 bits
   continua recusado. O kernel só escreve a palavra de estado de 16 bits.
4. O ensaio isolado da placa omitiu o cabeçalho de validação de eventos.
   A lista de arquivos foi corrigida. A prova do sequenciador também
   precisou atualizar a inicialização dos métodos e o ponto de injeção
   de uma falha depois da integração. As primeiras recusas ficaram
   guardadas com a bateria anterior.

### 8. Como repetir a parte nova

Use uma cópia dedicada do repositório e as dependências da
[verificação anterior](#como-reproduzir-em-software). Os testes de VM
precisam do QEMU, do OVMF e de acesso a KVM. A simulação da BIOS executa
também em TCG. Use diretórios de saída novos. Se tiver as tabelas da placa,
defina `ACPI_SALVA` com a pasta de `FACP`, `DSDT`, `SSDT*` e, se existir,
`dynamic/`. A observação externa de AML depende de `acpiexec`.
Se houver uma pasta com as cinco capturas de tabelas do QEMU, use
`ACPI_QEMU` para fornecer esse conjunto ao teste AML. Os números acima
incluem esses arquivos e a reprodução da FADT do i9. Defina `FADT_I9` com
o caminho do arquivo `FACP` salvo nessa placa para repetir a verificação
da porta de eventos `0x1800`.

```bash
set -eu
export HOBBYOS_VALIDATION_CONTRACT=guarded-kernel-stacks
OUT=$(mktemp -d)
for t in efi-handoff boot-reservations power-policy power-discovery power-output \
         power-reset-mmio power-sleep-mmio power-pm1-mmio pci-reset pci-origin \
         efi-reset efi-runtime-layout
do
    bash "scripts/test-$t.sh" "$OUT/$t"
done
for t in power-sequence power-smp legacy-reset legacy-reset-guest \
         board-integration acpi-inventory pci-ecam pci-inventory
do
    python3 -IB "scripts/test-$t.py" --output "$OUT/$t"
done
python3 -IB scripts/test-aml-static.py --output "$OUT/aml" \
    ${ACPI_QEMU:+--qemu-acpi "$ACPI_QEMU"}
python3 -IB scripts/test-acpi-power-plan.py --output "$OUT/plano" \
    ${ACPI_SALVA:+--saved-acpi "$ACPI_SALVA"}
if [ -n "${ACPI_SALVA:-}" ]
then
    python3 -IB scripts/observe-s5-preparation.py --tables "$ACPI_SALVA" --output "$OUT/metodos"
fi
if [ -n "${FADT_I9:-}" ]
then
    bash scripts/test-power-wake.sh "$OUT/eventos" "$FADT_I9" 0x1800
else
    bash scripts/test-power-wake.sh "$OUT/eventos"
fi
make -j4 production-image BOOT_MENU=0
for t in power-status power-refusal uefi-power reduced-power reset-mmio-guest \
         pci-reset-guest firmware-return terminal-reset chipset-restart \
         keyboard-reset no-reset-service restart-retry
do
    python3 -IB "scripts/test-$t.py" --image hobbyos.img --output "$OUT/$t"
done
for n in 1 4
do
    python3 -IB scripts/test-platform-power.py --smp "$n" --image hobbyos.img \
        --output "$OUT/classico-$n"
done
cp kernel.elf "$OUT/normal.elf"
make -j4 production-image BOOT_MENU=1
cmp "$OUT/normal.elf" kernel.elf
for t in uefi-power sleep-retry sleep-mmio-guest pm1-mmio-guest
do
    python3 -IB "scripts/test-$t.py" --boot-menu --image hobbyos.img --output "$OUT/menu-$t"
done
```

### 9. Aceite de `restart` e `shutdown`

**6 de 6 operações aprovadas.** Na revisão `5339ef1`, a [C17](ROADMAP.md#c17-compatibilidade-de-energia-em-x86-64-uefi)
cumpriu o critério que William definiu. Em cada ambiente, o HobbyOS 0.5
reiniciou, voltou ao terminal com todas as CPUs e desligou a partir dessa
segunda partida. Os dois comandos entraram pelo teclado. O kernel de
produção é o da [seção 7](#7-revisão-dos-caminhos-mistos-e-do-pm1-em-memória),
com a serial apenas para saída.

| Ambiente | `restart` e retorno ao terminal | `shutdown` |
| --- | --- | --- |
| QEMU/KVM no notebook | Passou por ACPI, 4/4 CPUs | Passou por ACPI S5 |
| QEMU/KVM no i9 | Passou por ACPI, 24/24 CPUs | Passou por ACPI S5 |
| [i9 diretamente na PRIME Z690-A](HARDWARE.md#33-aceite-da-versão-05) | Passou por ACPI, 24/24 CPUs | Passou pela UEFI, confirmado após 15 segundos |

As duas VMs usaram q35, OVMF e 1 GiB de RAM. Em cada VM, o QEMU
registrou `guest-reset` e depois `guest-shutdown`, ambos solicitados pelo
convidado. Os processos terminaram com código zero. As capturas mostram
o encerramento da xHCI sem buffers DMA restantes e a parada das demais
CPUs antes de cada operação. O reset usou a porta `0xcf9` e o S5, `0x604`.

Essas duas sessões são adicionais às 54 da seção 7. Uma nova extração do
pacote privado `aceite-05-duas-vms.tgz` reproduziu os quatro resultados
pelos registros da serial e do QEMU. O SHA-256 do pacote é
`829e913f01e579c6e8cb43a0daad78c593fca22963ca4259af5a4c86c5f9dfe3`.

Na placa, a COM identificou outra sessão do GRUB no mesmo volume e o
retorno do kernel ao terminal. O S5 direto estava incompleto. A UEFI
desligou o computador e William conferiu que as ventoinhas pararam.

A preparação AML com acesso a dispositivos, as provas das demais rotas
em outras placas, os eventos, os perfis de consumo e a suspensão com
retomada têm critérios próprios.

### 10. Conferência da árvore para o PR

Os identificadores das seções anteriores correspondem às revisões das
coletas, anteriores à consolidação em um commit. A limpeza mudou o texto
de uma opção de diagnóstico de laboratório e os comentários do Makefile.
O identificador calculado sobre as fontes passou de `1b41315413f662ed`
para `0209812afe7e27df`. Ao comparar os dois arquivos `kernel.elf` de
produção, a única diferença estava nesse campo. O carregador EFI normal
permaneceu idêntico.

A imagem recompilada passou pela verificação do perfil de produção e por
um novo ciclo de `restart` e `shutdown` no QEMU/KVM com quatro CPUs. A
prova física da seção 9 continua vinculada à imagem usada no SanDisk.
