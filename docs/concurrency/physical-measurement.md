# Medições físicas em x86_64

O plano é opt-in. O alvo desta campanha tem 24 CPUs lógicas. O limite de
compilação continua em 2048 e a descoberta no boot continua ativa. O plano
recusa uma população diferente antes do primeiro comando. O boot comum
e o carregamento gráfico funcionam também com uma única CPU.

Para a C16-B, use a [variante TX do plano de 24 operações](c16-b-preparation.md).
O comando histórico abaixo aplicado diretamente à revisão da C16-A para
em `alloctest cache`. A variante permite à mesma tarefa adiar e conferir a
saída dentro da captura da operação. Somente o plano de medição usa essa
derivação. Preserve as outras imagens e os leitores históricos.

O perfil histórico usa a mesma fonte do bootloader e do kernel de produção. Cada
papel tem seu próprio ELF e sua própria imagem FAT. Gere-os em árvores
limpas separadas ou registre a troca completa das opções de compilação.

```bash
flags=(SELFTEST=1 DEBUG_ASSERT=1 LOCK_VALIDATOR=1 CONCURRENCY_MEASURE=1 MEASUREMENT_PLAN=1 SERIAL_CONSOLE=0 SERIAL_PROOF_DIAGNOSTIC=0 MAX_CPUS=2048)
make deps-check
make kernel-check "${flags[@]}"
make image "${flags[@]}"
make stack-check "${flags[@]}"
python3 -B scripts/serial-build-id.py
```

Use `make production-image` para produção. Esse perfil não tem entrada
serial de comandos nem os testes de laboratório. O verificador espera
`mem` e depois `cpu` pelo teclado local, após a prontidão. A prova de
interrupções tem uma imagem e um leitor separados, descritos em
[physical-serial-diagnostic.md](../memory/physical-serial-diagnostic.md).

## Plano fixo

A shell aguarda uma liberação após o boot e executa uma passagem pela
tabela de 24 operações em `measurement_plan.c`. Os comandos passam pelo
registro de SELFTEST original. A geração da tarefa, o relógio, a ordem,
o código de retorno, o tamanho e o CRC32 do fluxo serial com CRLF vinculam
cada operação ao boot. Qualquer falha encerra o plano. A serial permanece
somente para saída. Preserve o arquivo integral do picocom.

Os primeiros comandos verificam IRQ, memória, topologia e relógio.
O teste de progresso executa 24 trabalhadores com 2000 aquisições cada.
A checagem de GS vem depois de uma oportunidade de despacho em todos os
núcleos. O plano verifica também alocadores, RCU e a saúde das tarefas.

Cada trabalhador das três cargas aquece com 8192 operações a partir da
semente `0x6a09e667f3bcc909 + índice` antes da barreira. A carga de
despertares executa 96 trabalhadores de 64 ciclos, com esperas de 1 a 4 ms.
A carga de CPU executa quatro trabalhadores normais por 3000 ms. A mista
acrescenta 24 interativos com esperas de 5 a 8 ms, pelo mesmo período.
Cada lote registra a CPU observada ao final. Essas contagens não medem
tempo residente. As migrações usam transferências de execução concluídas.

O registro reserva 65536 eventos e 65536 intervalos de contabilidade por
CPU participante. Uma carga mista de três segundos pode exceder o limite
histórico de 32768 eventos. A reserva por CPU ocorre antes de abrir a janela.
A liberação depende da saída dos escritores. Perdas, amostras inválidas do
registrador e coortes incompletas invalidam a coleta.

As contagens de locks são contínuas. A janela de tempos abrange a liberação
da barreira até a conclusão dos trabalhadores, sem incluir a preparação, o
reap final e a exportação. Com TSC qualificado ou relógio KVM, cada tentativa
é elegível. Com HPET, os seis bits superiores da sequência multiplicada por
`0x9e3779b97f4a7c15` em 64 bits selecionam uma fração nominal de 1/64
quando valem zero. A escolha é comum aos três pontos da operação.
Totais e máximos em nanossegundos descrevem somente as amostras válidas.
Os campos de amostras inválidas e indisponíveis permanecem separados.
O leitor confere classes, contadores e a geração entre duas consultas de
`lockdiag stats`. O tempo de posse de um lock e a latência de uma
interrupção são métricas distintas.

### Esperas publicadas depois da janela

Entre dois `lockdiag stats` o plano tira duas cópias dos contadores, uma
antes de habilitar os tempos e outra depois de desabilitá-los. O número
de sequência das consultas externas avança três posições. A carga usa
exclusivamente a diferença entre as cópias internas.

Na aquisição, a CPU pode obter as duas marcas de tempo em `spinlock.c`
e ainda aguardar a entrada em `lock_graph_acquired` quando outra CPU
tira a cópia final. A espera aparece então apenas no total externo.
Na liberação, o grafo já está protegido quando a CPU obtém a marca final.
O leitor exige igualdade das contagens de posse válidas e das amostras
inválidas entre as duas diferenças.

O campo opcional `window.outside_waits` separa a quantidade e o tempo
dessas esperas por classe. O leitor confere os totais de aquisições,
liberações, contenções, amostras indisponíveis e os máximos acumulados.
O perfil legado só admite excedentes para o lock único do escalonador e as filas por CPU.
Cada espera requer uma instância distinta e uma CPU diferente daquela
que tira a cópia. A diferença é compatível com uma publicação tardia.
O log agregado não identifica a ordem exata nem a CPU de cada publicação.

O adaptador explícito `verify-workload-pending.py`, com
`--pending-wait-policy task-state-pending-v1`, também qualifica `task-state`
nas três árvores W1 congeladas `2f8250f144642c1a`, `eb230ce3b76bfce2` e
`cb70096e2ef0a5a0`. A escolha não é inferida dos valores do log: o leitor
confere o hash completo das fontes de runtime, antes e depois do replay.
Nessas fontes, a entrada de T exige IF=0 e a aquisição física fixa a preempção.
Cada CPU pode estar publicando uma única aquisição. O grafo limita T a 32
entradas por CPU; a exceção de capacidade do marcador atual só admite Q.
Assim, T tem o limite conservador de 24 × 32 entradas simultâneas, ainda
sujeito ao limite global de no máximo 23 publicações pendentes entre todas
as classes. Os outros limites e todas as igualdades permanecem em vigor.

O controle em C bloqueia 23 threads após as marcas reais de aquisição e antes
da publicação no grafo original, copia os contadores e só então libera a
publicação. Outro caso recusa a 33ª entrada T de uma CPU; a entrada real de
`task_state.c` recusa IF habilitado antes de tocar no spinlock. Os controles
normal, UBSan e ASan usam cada uma das três árvores exatas, com mutações que
removem essas obrigações e alteram a amostragem. Esses ensaios demonstram a
semântica dos contadores, sem atribuir ao hardware a duração hospedada.

Na terceira Current física, o replay original recusou uma amostra externa de
85 ns. O adaptador aprovado pelos controles aceita a captura original e
registra a amostra em `outside_waits`; não a soma aos tempos internos. A recusa
anterior é preservada. As saídas dos leitores legados continuam idênticas.

O teste com quatro threads usa o grafo do kernel e bloqueia a publicação
até que a cópia interna termine. Execute os controles na raiz do projeto.

```bash
python3 -B scripts/test-lock-window.py
tmp=$(mktemp -d)
gcc -std=gnu11 -O2 -Wall -Wextra -Werror -pthread \
    -DHOBBYOS_MEASUREMENT_PLAN=1 -DHOBBYOS_MAX_CPUS=2048u \
    scripts/measurement-lock-window-host.c kernel/src/core/lock_graph.c -o "$tmp/test"
"$tmp/test"
```

## Conferência offline

O diretório do candidato contém `candidate.json`, `SHA256SUMS` e os dois
subdiretórios `production` e `selftest`. Cada um inclui ELF, EFI, imagem e
`payload-manifest.txt` com os cinco arquivos da FAT. Confira o manifesto
contra o recibo congelado. Obtenha o ID de fonte a partir dessa versão
congelada, fora do log em análise.

```bash
id=$(python3 -B scripts/serial-build-id.py)
v=(--schema-version 2 --source-id "$id")
python3 -B scripts/verify-bare-metal.py candidate "$dir" "${v[@]}"
python3 -B scripts/verify-bare-metal.py log production "$prod" --environment physical "${v[@]}"
python3 -B scripts/verify-bare-metal.py log selftest "$lab" --environment physical "${v[@]}"
python3 -B scripts/test-bare-metal-v2.py "$qemu_prod" "$qemu_lab" --source-id "$id"
python3 -B scripts/verify-bare-metal.py fixtures
```

Use `--environment qemu` para os logs de ensaio virtual. O modo padrão
continua lendo o formato histórico. O campo HPET em `irq check` informa
disponibilidade. A escolha efetiva vem da qualificação de boot e dos dois
`clockdiag check` no plano. A rodada física exige TSC qualificado e
topologia híbrida de oito P com dois threads e oito E com um thread.
O LAPIC permanece em 1000 µs. Nenhuma rodada virtual concede aprovação
de latência ou substitui os pares físicos de comparação.
