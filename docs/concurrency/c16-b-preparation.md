# C16-B · Preparação local do i9

Em 29/12/2026, a [C16-A](c16-a-software.md) passou. A preparação adicional
da C16-B chegou a `PASS_LOCAL_PREPARATION_CHECKS_ONLY`. O próximo passo
é iniciar as verificações no i9 após William confirmar que o hospedeiro
está pronto. A COM fica desconectada por enquanto. O aceite segue em 3/4.

A pasta desta preparação é `backups/c12-i9-12900k/c16-b-001-20261229/`.
A pasta da C16-A permanece em `backups/c12-i9-12900k/c16-001-20261229/`.
Depois do replay completo, a cópia extraída redundante da C16-A foi
retirada após conferir a reconstrução de 31.802 arquivos. O ZIP original
e os resultados do replay passaram na releitura. Ver
`delivery01/extraction-retirement01/result.json`.

## 1. Escolher os seis perfis corretos

O menu em `menu-preparation03/menu` tem identidade
`ae410b9e0826a1e7d5b122ddfcb155830c2f32a7236afed1cc248d332a72de31`.
O arquivo `receipt.json` identifica fontes, opções, imagens e cada caminho.
Os 35 arquivos foram relidos nas duas imagens virtuais. A configuração
`HobbyOS/serial.cfg` é a única diferença de conteúdo entre os arquivos
instalados. O perfil PCI ainda usa a descrição histórica do i9.

| Papel | Fonte serial | O que foi verificado nesta preparação |
| --- | --- | --- |
| laboratory | `387cb14e4a2e01c6` | ELF idêntico ao laboratório da C16-A. GRUB, H2 e seis comandos em SMP4 |
| measurement | `58c054ad194b7da4` | Variante TX do plano fixo. 24 operações e replay em SMP24 |
| irq | `387cb14e4a2e01c6` | Build da prova controlada com identificador `751acdbf6a12fdde` |
| baseline | `2f8250f144642c1a` | Referência W1 da C12, papel Current preservado em `036-lock-windows-20261228/current01` |
| current | `387cb14e4a2e01c6` | Novo W1, mesmas opções e controles hospedados das janelas de locks |
| production | `387cb14e4a2e01c6` | ELF idêntico à produção da C16-A. GRUB e prontidão SMP4 com RX desligado |

Os novos papéis têm builds limpos pelo Makefile, verificação de pilha e
releitura FAT. A abertura de diretório pelo menu usa `BOOT_MENU=1`, com
EFI distinto dos boots diretos. A produção mantém o kernel somente TX.
Preservar `software01` para laboratório, IRQ, W1 e produção e
`software02/measurement` para o plano automático. Não selecionar o plano
antigo de `software01`. A imagem de arquivo `physical.img` serve à conferência
do conteúdo. Não a gravar como imagem bruta no dispositivo.

## 2. Por que o plano automático exigiu uma variante

A captura original `menu-probe04/measurement/boot.log` mostrou nove
operações concluídas. A décima, `alloctest cache`, devolveu 1 com zero bytes.
O plano já estava calculando o CRC da operação quando o teste pediu para
adiar sua saída serial. O driver recusava qualquer sobreposição. O caso
em C reproduz essa recusa. O SHA-256 do log original é
`7086f94eb38705419d7e375c3cace42d25ad824350d1a9eb1e37a5a106cc352e`.

O perfil explícito `measurement-deferred-v1` permite uma sessão interna
por operação síncrona, da mesma tarefa e geração. Impede fechar a operação
antes do fim da exportação. O CRC externo conta os bytes na transmissão
e o interno protege o conteúdo da fila. W1 continua recusando a sobreposição.
As 24 operações, todos os trabalhadores, as 1.024 rodadas e os prazos
permanecem iguais. A fila, o algoritmo do alocador, o relógio e a política
do escalonador foram preservados.

A correção é uma derivação isolada de `kernel/src/drivers/serial.c`.
O comando comum de build sobre a árvore congelada ainda reproduz o conflito
nesse plano específico. Para refazer **somente o plano** use uma nova pasta
de trabalho com o mesmo Git e o adaptador abaixo. A identidade esperada do
ELF selecionado em `software02` é
`8ae4114e3a95c1b122633b4af67ac1fdf9efe8b4b539256041aa56cd218005d7`.
Uma reconstrução sozinha não dá crédito aos seus binários.

```bash
set -e
work="$(mktemp -d)"
git archive cf3439745eef31fd22c8b1a6fb8d4e3c2901d1f3 -o "$work/source.tar"
mkdir "$work/src"
tar -xf "$work/source.tar" -C "$work/src"
python3 -B scripts/measurement_plan_profile.py "$work/src"
python3 -B scripts/test-measurement-plan-deferred.py "$work/src" "$work/host"
(
  cd "$work/src"
  flags=(SELFTEST=1 DEBUG_ASSERT=1 LOCK_VALIDATOR=1 CONCURRENCY_MEASURE=1
         MEASUREMENT_PLAN=1 CONCURRENCY_WAKE_BATCHES=1 SERIAL_CONSOLE=0
         SERIAL_PROOF_DIAGNOSTIC=0 MAX_CPUS=2048 BOOT_MENU=1)
  make deps-check
  make kernel-check JOBS=3 "${flags[@]}"
  make stack-check JOBS=3 "${flags[@]}"
  make image "${flags[@]}"
  python3 -B scripts/serial-build-id.py
)
```

## 3. Evidência e limites

1. O controle do driver real em `tx-plan-host01` passou em modo normal,
   UBSan e ASan. São nove execuções de controle e doze mutantes recusados
   por identidade, geração, fechamento prematuro e reutilização.
2. `menu-probe05` executou Q35/KVM, 24 vCPUs, 16 GiB sob demanda e PS/2
   desligado. As 12 CPUs disponíveis no notebook limitam a conclusão ao
   funcionamento. Os 8.881.315 bytes originais têm SHA-256
   `ca82b64c51f584f03e719865ee99c7aa2d670589bae82ed97d1e6816bb6f6ae2`.
   As 24 operações passaram. A preparação, as barreiras e a liberação do
   alocador duraram respectivamente 19.354.330, 721.856.810 e 43.312.550 ns.
   O leitor conferiu a exportação de 13.357 bytes, os dois censos de memória,
   as 149 linhas de topologia, um nó de compatibilidade sem SRAT e as três
   cargas. A autoridade de comparação de desempenho continua pendente.
3. `tx-plan-replay03` validou a captura completa. `tx-plan-controls02` passou
   em 19 recusas esperadas, inclusive no leitor antigo. `tx-plan-reference01`
   releu a produção física da C12 com TSC qualificado, 24 CPUs, 16 núcleos,
   17.014.837.248 bytes de RAM EFI e limite físico de 19.327.352.832 bytes.
4. `menu-probe06` repetiu no menu selecionado os dois boots SMP4 com
   2 GiB. O laboratório confirmou H2, `mem`, `ps`, `cpu topology`, `irq check`,
   `taskdiag check` e `taskdiag rcu`. Produção iniciou sem receptor de comandos.
   `firmware01` guarda os controles de GRUB e PCI em dispositivos emulados.
5. `local-check02/readback.json` conferiu 15.078 arquivos. O SHA-256 do
   manifesto é `15b80617117118c49a964f00c732e9c4f0eb45ef1db52a9298c3679e30481835`.
   O primeiro índice incluiu o próprio log ainda aberto. A comparação
   detectou apenas esse caminho e o primeiro índice ficou sem crédito.

Preservar as recusas iniciais de sintaxe da biblioteca GRUB sem o chamador,
o envio incompleto no editor, o campo de ritmo ausente no primeiro resumo H2,
a primeira expressão do leitor que não abrangia os campos de heap e a
primeira expectativa de erro de truncamento. Os registros originais continuam
no diretório de preparação. O adaptador de leitura preserva os leitores
históricos e valida o orçamento do alocador separadamente.

```bash
b=backups/c12-i9-12900k/c16-b-001-20261229
python3 -B scripts/verify-measurement-plan.py "$b/menu-probe05/measurement/boot.log" \
  "$b/software02/measurement/source" --qemu
```

## 4. Próxima verificação no i9

1. Quando William confirmar que o hospedeiro está pronto, executar
   `preflight.py` do pacote privado no modo de conferência do hospedeiro.
   Até aqui houve apenas conferência local do alias, da chave pública conhecida
   e do plano. A coleta inicial dispensa o pendrive. Conferir placa, firmware,
   CPUs, RAM, KVM e espaço. Registrar eventuais tabelas ACPI indisponíveis.
2. Validar os seis papéis exatos em QEMU no i9. Guardar parâmetros, hashes,
   leituras, retornos e encerramentos. Usar o mesmo menu, 24 CPUs disponíveis,
   16 GiB, teclado USB e os leitores próprios de cada papel. A versão de
   cinco papéis da C12 não seleciona o novo menu.
3. Só depois da confirmação da identidade física da porta e da mídia,
   preservar a imagem anterior e verificar a mídia preparada por releitura.
   Pedir a COM a William em etapa separada. Seguir a
   [validação completa no i9](c16-b-i9.md).
4. Conferir a topologia física, TSC qualificado, LAPIC de 1.000 µs, memória,
   afinidade, RCU, TLB, IRQ e três pares intercalados por carga. Se o
   firmware apresentar SRAT, verificar a descrição real antes de prosseguir.
   A referência de compatibilidade não atribui ganho físico multinó.
   Manter a faixa térmica aceita, a dispensa de 50 µs e os valores medidos.
   Restaurar produção, confirmar teclado, entregar a reprodução portátil e
   apresentar os resultados a William.
