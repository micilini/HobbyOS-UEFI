# C16 — integração SRAT/NUMA

William aceitou C15 e autorizou esta fase na mesma branch. C16-A vem antes
de C16-B. O ponto de partida é `e52fae8e0a66578dc17d60eb236eb5bc1abb88f9`;
a revisão de runtime e os candidatos serão congelados antes da campanha.
Evidências: `backups/c12-i9-12900k/c16-001-20261229/`.

## Preparação limitada do teste de alocadores

William autorizou a separação recomendada dos prazos após a preparação de
129 CPUs exceder os dez segundos originais. A revisão
`07898b5b5641ac952890854052d8f7542600c11e` usa o perfil explícito
`split-preparation-v1`: trinta segundos para criar e preparar todas as tarefas,
dez segundos para as barreiras da carga, trinta para liberação e o mesmo
observador de 180 segundos. Cada pedido de sincronização de memória mantém
um segundo. Permanecem uma tarefa por CPU admitida, afinidade, 1024 rodadas,
trocas entre CPUs, pressão, censos e os mesmos contadores de operações.

As tarefas bloqueiam no semáforo privado até o início da janela. Uma
preparação atrasada não ganha um novo prazo. O perfil SELFTEST acumula os
diagnósticos comuns em memória e os exporta depois, com contagem de bytes e
CRC independentes; falha de porta, estouro ou exportação incompleta recusam
o comando. Pânico conserva a saída imediata. Produção não inclui esse buffer.
Os tempos de preparação, última barreira de cada tarefa e liberação são
exportados e conferidos por um leitor que exige a seleção explícita do perfil.
O leitor histórico continua recusando esse formato sem a seleção nova.

A rodada focal `allocator-startup09` completou 129 tarefas e todas as rodadas:
15,284 s de preparação, 6,300 s de barreiras e 13,987 s de liberação. Seu
comando retornou zero em 144,725 s, incluindo a exportação. O leitor recusou
23 corrupções. O C real passou 60 casos e 24 mutantes para a preparação,
além de 30 casos e 18 mutantes para a exportação. Isso não substitui a matriz
integrada, os testes de produção, o replay nem a futura validação física.
A experiência de IPI conjunto permanece arquivada e não integra esse runtime.
As tentativas anteriores conservam seus próprios critérios e falhas.

## Preparação simultânea de leitores e liberação de pilhas

A campanha sobre `07898b5b` parou em `qemu27`. A criação da pilha de um
leitor RCU entrou em pânico na geração 295. O registro do pedido conserva
a palavra baixa sem o bit 15. O estado completo no instante da falha e
a causa inicial permanecem desconhecidos.

Os diagnósticos com 129 CPUs usaram boots distintos e estão em
`rcu-preparation02` a `rcu-preparation04`. O segundo preserva a recusa de
um cast no GDB e o pânico ao liberar uma pilha no alocador. No terceiro,
o leitor corrigido usa o layout real com LOCK_VALIDATOR. O primeiro cálculo
ignorava 16 bytes de cada semáforo e fica descartado. Antes da largada,
havia 129 leitores prontos, 129 marcas de falha, zero entradas e 56,728 s
desde o início. As 129 invalidações concluídas consumiram, em soma, 23,490 s.
No quarto, uma liberação do alocador expirou com 128 confirmações em 129
e relógio crescente. A parada posterior do depurador já mostrava as 129.
Essas duas observações não são simultâneas. Não se conclui perda de IPI.

A revisão `1f4691b2051b21583c7cdec045986dc2445a1030` mantém o prazo de 15 s
desde antes do preparo até o encontro de todos os leitores com a interrupção
aninhada. O criador SELFTEST mapeia pilhas privadas com os guardas originais.
Uma única invalidação cobre do menor início ao maior fim. Cada CPU admitida
deve confirmar o pedido em menos de 1 s. Uma conclusão incerta põe o conjunto
em quarentena. O criador confere cada mapeamento e a geração antes de entregar
a pilha à criação da tarefa, fora dos locks do escalonador. Pilhas sem uso
voltam pelo descarte habitual. A liberação após a saída é individual.

Os leitores bloqueiam em semáforo durante a criação. A abertura ocorre depois
de todos os sinais, com a população completa e o relógio verificado. O leitor
de evidência liga cada tarefa à sua pilha e geração, verifica os instantes de
liberação e encontro, os 33 callbacks e a confirmação de cada retirada.
Os diagnósticos de ciclo de vida usam a segunda sessão de transmissão adiada
da matriz. O teste de leitor retido usa o caminho anterior.

O validador examina faixas curtas de até 1.024 bytes usando a mesma função
hash da tabela de instâncias. Só omite as duas varreduras quando prova a
ausência de chaves sob a mesma exclusão. Uma posição aposentada não encerra
a busca. Qualquer encontro ou esgotamento de 256 sondagens volta ao algoritmo
completo. Os controles de criação, liberação e busca passaram 66 execuções
e recusaram 39 mutantes. A suíte adicional do grafo preserva a primeira
falha de localização de um trecho antigo. As duas mutações ajustadas ao
acessor de posições mantêm suas causas de recusa. A repetição passou em
três modos com 47 casos e 4.096 grafos por modo e recusou 22 mutantes.

Em `rcu-preparation05`, a largada ocorreu em 10,060 s e o último encontro
em 10,757 s. O pedido inicial durou 117.329.700 ns e as 129 pilhas foram
retiradas. O comando anterior completou as 1.024 rodadas do alocador.
O mesmo boot falhou na etapa seguinte de TLB. Os diagnósticos não recebem
crédito de campanha integrada.

## Nomenclatura técnica

A pedido de William, os fontes do kernel e bootloader usam nomes técnicos,
sem rótulos das fases. A revisão `4decffd7832338f4fde970a9688782d7c280c1a8`
renomeia 17 ocorrências em seis arquivos: comentários, seletor da API de
captura com lock, tarefa, comando e registros do diagnóstico de contenção.
`taskdiag registry-contention` mantém as operações, populações e prazos.
O leitor Python preserva o formato antigo somente para evidências históricas.
Uma captura antiga de oito CPUs passou novamente com 27 registros e 40
retirements; isso comprova compatibilidade do leitor, sem fornecer crédito
de execução para o novo binário. O perfil single-4 executou o comando novo
com retorno zero, quinze registros e vinte retirements.

Os dezessete comandos dessa primeira captura terminaram com retorno zero.
A leitura inicial recusou os identificadores de timers: o leitor histórico
esperava capacidade 32 e tags de oito bits, enquanto o runtime atual usa
capacidade 2048 e tags de dezesseis bits. O adaptador seleciona explicitamente
o formato correspondente aos fontes; não o deduz dos dados recebidos. O
formato histórico permanece como padrão do leitor antigo. A captura original
passou na leitura corrigida, com 47 controles de recusa atuais e três capturas
históricas verificadas. A recusa inicial permanece preservada e a continuação
tem recibo próprio, sem novo boot ou alteração dos bytes coletados.

A campanha hospedada inicial foi encerrada na fronteira entre suítes, depois
da conclusão de reschedule, para congelar a revisão com os novos nomes.
As evidências anteriores permanecem vinculadas aos seus próprios fontes.
Placement teve uma falha interna do assembler; a repetição identificada
passou sem alterar seu roteiro. Remote encontrou um snapshot de 32 bits no
teste para um lock de 64 bits; o diagnóstico e a suíte completa passaram
com a largura correta. Não houve alteração do scheduler nessa correção.
Os testes dos fontes atuais e o fechamento integrado continuam pendentes.

## Observador compartilhado entre comandos

Depois dos perfis single-4, up-512, up-1024 e single-2, a primeira captura
pair-default passou na alocação NUMA e nos onze cenários do escalonador, mas
`taskdiag load-balance` retornou erro 16. A segunda linha do observador ainda
continha uma entrega do comando NUMA anterior. O controle em C real reproduziu
o contador antigo. A revisão `07ce4a605c1e1b3dd765ab9c554429a5748c525a`
inicializa a linha selecionada ao armar o observador SELFTEST, sob o mesmo lock
de coordenação. Desarmar conserva o resultado para validação e exportação.
Três execuções positivas e três mutantes causais passaram com normal, UBSan e
ASan. A regra de uma entrega, os sujeitos e os prazos permanecem iguais.
As capturas anteriores ficam vinculadas ao checkpoint de nomenclatura; a
campanha integrada deve usar o novo runtime congelado.

O novo runtime passou nos dez primeiros perfis. O perfil com 33 CPUs concluiu
seus quatorze comandos com retorno zero, mas o leitor CPUID histórico recusou
a população acima de 32. A continuação identificada seleciona capacidade
2048 explicitamente e reconstrói todas as palavras das máscaras a partir das
consultas CPUID, vinculando APIC, BSP e geometria ao boot declarado. Dezessete
controles de corrupção foram recusados, o padrão histórico de 32 slots foi
preservado e os dez resultados anteriores permaneceram iguais. A captura de
33 CPUs passou sem novo boot nem alteração dos registros; sua recusa inicial
permanece preservada. A captura de 65 CPUs tem a continuação descrita abaixo;
o perfil de 129 CPUs ainda precisa de sua captura e controles das palavras superiores.

O perfil de 65 CPUs também concluiu os quatorze comandos. Sua leitura original
recusou uma operação TLB com 65 notificações, 65 confirmações e 3.820.750 ns:
o leitor exigia 64 notificações. O serviço existente permite migração da tarefa
iniciadora entre iterações com IRQs habilitadas; cada alvo é executado localmente
ou notificado uma vez. A contagem correta pode variar de zero à população
completa (zero em UP). O ensaio do C real qualifica os quatro padrões de
iniciador em 1, 4, 33, 65, 129 e 2048 slots: 72 positivos e nove mutantes
causais passaram com normal/UBSan/ASan. Operações privilegiadas e entrega IRQ
são substituídas nesse ensaio, sem crédito de execução física simultânea.
O leitor atual fica vinculado ao runtime congelado, conserva a população,
respostas por CPU, ausência de falhas e prazo de um segundo. A ordem exata das
migrações da captura virtual não foi registrada. Sua recusa e seus bytes
originais permanecem preservados; os controles e a continuação têm recibos
próprios. Nenhum código do kernel mudou nesta correção do leitor.

## Matriz local fixa

Os perfis estão em `scripts/numa_profiles.py`. Todos usam Q35 e um objeto de
memória por nó declarado, sem pré-alocação. KVM fornece evidência funcional;
o notebook tem 12 CPUs lógicas. A RAM sob demanda não demonstra leitura de
todos os bytes nem desempenho de hardware equivalente.

| Perfis C16 | CPUs / sockets / cores por socket | RAM MiB | Nós / distâncias |
| --- | --- | ---: | --- |
| up-512, up-1024 | 1 / 1 / 1 | 512, 1024 | SRAT ausente; compatibilidade |
| single-2 | 2 / 1 / 2 | 2048 | 1 nó declarado |
| single-4 | 4 / 1 / 4 | 4096 | 1 nó declarado |
| single-24 | 24 / 1 / 24 | 16384 | 1 nó declarado |
| pair-default, pair-slit | 4 / 1 / 4 | 128 + 384 | 2 nós, sem/com SLIT dirigida |
| four-default, four-slit, four-inverted | 4 / 1 / 4 | 128 + 256 + 384 + 256 | 4 nós, padrão/SLIT/inversão |
| wide-33 | 33 / 3 / 11 | 4096 | compatibilidade; APICs esparsos |
| wide-65 | 65 / 5 / 13 | 8192 | compatibilidade; APICs esparsos |
| wide-129 | 129 / 3 / 43 | 12288 | compatibilidade; APICs esparsos |
| ram-32, ram-64, ram-128 | 2 / 1 / 2 | 32768, 65536, 131072 | 1 nó declarado |

Todas as geometrias acima têm uma thread por núcleo. Os perfis com SRAT e
mais de 2 GiB fixam `max-ram-below-4g=2048M`: o leitor verifica separadamente
o buraco PCI, a memória remapeada e a partição EFI/SRAT. Os perfis antigos
C13–C15 conservam seus argumentos. Produção repete up-512, four-slit e
wide-129 com RX desligado. Serial acrescenta seus cinco papéis originais
incluindo SMP65, com os transportes e imagens próprios registrados.

Cada boot de laboratório confere capacidade, topologia, alocação/liberação,
RCU, TLB, relógio, IRQ e integridade. Nos perfis multinó há pressão local,
fallback por distância e execução real das tarefas com pilhas em nós
diferentes. Colocação e timers usam os consumidores existentes com 1, 4 e
24 CPUs; seus cenários SMP exigem dois ou três pares e recusam 2 CPUs.
os casos largos exigem toda a população na prontidão, nos leitores RCU e
nas confirmações de TLB. Há acesso e realocação acima de 4 GiB nos perfis
de RAM a partir de 4 GiB. A prova TLB integral existente permanece no perfil
pair-slit; o ensaio de capacidade adicional não a substitui.

A primeira tentativa de 129 CPUs iniciou toda a população, mas a consulta
`cpu topology` ultrapassou os 180 segundos do observador enquanto ainda
exportava o slot 50. Essa captura permanece incompleta e sem crédito. A
repetição usa o opt-in `wide-topology-export-v1`: somente essa consulta no
laboratório de 129 CPUs recebe os 900 segundos já usados pelo cliente serial
para topologia. Um observador adicional exige progresso em menos de 15
segundos e limita a exportação a 4 MiB, preservando suas amostras. Quatro
processos reais qualificaram progresso, parada, excesso de bytes e falha do
observador; doze controles de recusa passaram. Os demais comandos conservam
180 segundos, o boot conserva 300 e o serviço TLB conserva um segundo.
Este ajuste é do orçamento de exportação no host, sem alterar a população,
o runtime ou os oráculos funcionais. A repetição integral continua obrigatória.

## Prova adicional de TLB

`tlbtest capacity` é SELFTEST e usa debugcon no QEMU. Reutiliza a preparação,
troca real de PTEs, leitura remota, invalidação e liberação já existentes.
Executa duas passagens por 1, 2, 63, 64 e 65 páginas e uma troca diferida.
O serviço conserva o prazo de 1 segundo; o ensaio tem orçamento de 120
segundos. A liberação requer a confirmação da invalidação final. Uma falha
preserva a quarentena e os frames cuja reutilização não foi comprovada.

O registro adicional inclui contagens de toda a população e uma resposta
real por slot/APIC. A palavra baixa histórica continua sendo uma conferência
adicional, sem representar os CPUs restantes. CRC por linha, tamanho,
quantidade e FNV vinculam o debugcon à resposta serial. O perfil antigo,
seus esquemas e a prova física com controle de recepção não são alterados.

Nos diagnósticos `rcu-preparation05` e `rcu-preparation06`, a exportação
individual terminou com quarentena após 32 e 28 operações, respectivamente.
Os registros completos têm CRC e FNV válidos. Todos os pedidos publicados
nessas capturas foram confirmados, com soma de tempos de serviço inferior
a dois segundos por captura. Os comandos levaram mais de 133 segundos.
O avanço observado da escrita é compatível com o esgotamento do orçamento
antes do ciclo seguinte. A experiência com `rep outsb` fica arquivada.

A revisão `1f4691b2` usa o esquema 2 no diagnóstico de capacidade. Cada
linha CAPSET contém até 16 pares de slot e APIC observados. A geração pertence
ao pedido. Só há compartilhamento de valor, raiz, número de leituras e
sucesso após comparar todos esses campos em cada resposta. Uma divergência
inicia outra linha. O leitor expande os pares antes de validar população,
ordem, identificadores, marcadores lidos e conclusão. O esquema 1 permanece
vinculado à fonte anterior. Uma reprodução do perfil `qemu26` gerou o mesmo
resultado. O teste hospedado com até 2.048 posições passou 15 execuções,
90 recusas de contagens ou estado e 27 mutantes, inclusive divergências no
interior do grupo. No diagnóstico `rcu-preparation07`, o comando retornou
zero em 32,947 s. Foram 465 linhas, 92.378 bytes, 45 operações e 5.805
respostas, com duas páginas liberadas e nenhuma em quarentena.

## Matriz de capacidade concluída na revisão de 29 de dezembro

A campanha `qemu-current-plan06.json` executou 16 perfis de laboratório
e três de produção com as imagens `candidate-lab04` e
`candidate-production03`. Os 253 comandos retornaram zero. As capturas
de `qemu45` a `qemu63` passaram por nova leitura em `record-campaign01`.
Os perfis de quatro nós com SLIT e SLIT invertida usaram 2.805 páginas
locais antes de selecionar, respectivamente, os nós 1 e 2. Os perfis de
32, 64 e 128 GiB exercitaram memória sob demanda. A população virtual acima
da capacidade simultânea do notebook fornece evidência funcional.

Na captura integrada de 129 CPUs, `qemu46`, a preparação do alocador levou
16,409 s, as barreiras 8,836 s e a liberação 17,044 s. A preparação de
leitores usou o pedido 260 em 38.124.990 ns. A largada ocorreu em 10,480 s
e o encontro final em 11,034 s. O leitor conferiu as 129 retiradas, as 45
operações de TLB e suas 5.805 respostas. O comando de TLB levou 30,75 s.

Os controles de registros recusaram 25 alterações dos leitores e 26 dos
prazos do alocador por perfil de uma e 129 CPUs. O verificador de capacidade
TLB recusou 31 alterações por perfil de 65 e 129 CPUs, inclusive adulteração
do último APIC, grupo excedente, mistura de esquemas e fonte incompatível.
Também passaram os controles de descoberta, alocação, escalonamento,
topologia, exportação, timers e registro de tarefas. A matriz de capacidade
é uma das etapas para o fechamento local.

## Leitura da sessão serial

O coletor do teste interativo em `serial-qemu03/human` usava o prompt da
tela como sinal para ler o arquivo da UART. O segundo comando, `mem`,
foi recusado com cinco bytes visíveis nesse arquivo. Os registros do
picocom e da ponte mostram o último trecho da resposta em observações
separadas por 14.737.129 ns. O conteúdo integral de 1.330 bytes é igual
nos dois fluxos. A primeira tentativa ficou incompleta, com saída 1 do
picocom durante o encerramento.

O coletor agora exige o prompt após os dois deslocamentos de início,
na mesma espera de 60 s por comando. A regra vale também para o primeiro
prompt, ainda dentro dos 180 s de boot. O controle de arquivos preservados
recusou cinco cortes incompletos e o esgotamento da espera. O verificador
independente conservou os testes de conteúdo, ordem, retorno, rejeição de
caractere inválido e contagem real na memória da shell.

As mesmas imagens de `serial-candidates03` passaram nos cinco perfis de
`serial-qemu04`, com nova conferência a partir dos registros. Foram sete
despachos no interativo, dez no automático, quatro em cada perfil SMP24
e SMP65 e um local em produção. A entrada serial em produção permaneceu
sem despachos. Todos os testes usaram dispositivos virtuais.

## Observação de vídeo e execução dos testes permanentes

A primeira campanha de interrupções, em `permanent-interrupts01`, parou
após os cinco negativos e os seis cenários comuns. Os quadros de entrada
e de suposta limpeza eram idênticos. A espera pelo texto serial permitia
que o kernel já tivesse redesenhado o indicador do firmware. O teste focado
`display-focus01` usa o mesmo ELF e a mesma imagem e distingue os instantes.
O controle C de `gate-display-tile01` comparou os três canais de cada pixel
com `boot_spinner_frame(tile, 0)` em ambas as entradas. Só 324 dos 4.194.304
pixels estavam acesos. Mesmo a tela inteiramente preta reprova o antigo
mínimo de 4.194 diferenças nessa transição. As duas recusas ficam preservadas.

No perfil explícito `c16-v1`, a prova `sparse-gop-v1` exige duas paradas
de hardware em endereços conferidos no ELF. Em `_start` o quadro RGB inteiro
deve coincidir com o indicador de entrada. Em `boot_activity_begin`, após
`EARLY_CLEAR` e antes de `LOADING`, todos os pixels devem estar pretos, com
exatamente 324 mudanças. A captura adicional do logo completo fica contida
entre HOLD e FADE_OUT. Os prefixos seriais precisam pertencer ao mesmo boot.
A diferença visual mínima antiga passa a ser medida de entrada a HOLD e
de HOLD à shell pelo leitor original, além da verificação de avanço da tela
preta à shell. O replay relê os quatro PPM sem recorte, o ELF, os registros
do GDB e a saída serial. Os 17 controles de `gate-display-controls01` incluem
um só canal residual, troca de quadro e capturas fora de ordem. A primeira
tentativa não fornece aprovação de campanha. O leitor histórico segue intacto.

O transporte valida a geometria completa do argumento `-smp` e compara a
população numérica com a coluna do registro nativo. A comparação literal
anterior entre número e argumento inteiro recusaria as onze linhas iniciais.
Os 16 lançamentos foram conferidos com 128 perturbações recusadas em
`gate-launch-controls01`. A preparação dos timers também começou sem ELF
após `make clean` em `timer-static02`. O perfil integrado passa a construir
e registrar o SELFTEST antes da primeira linha. O novo preparo reproduziu
o ELF dos testes de interrupção byte a byte em `timer-static03`.

## Fechamento local em 29/12/2026

A C16-A completou a matriz e a reprodução integral em uma extração nova.
O [registro das evidências](c16-a-software.md) identifica revisões, binários,
geometrias, resultados, falhas preservadas e o escopo da reprodução.
A C16-B e o aceite do mantenedor permanecem abertos.

Suítes C reais, sanitizadores, mutações causais, comandos com retorno exato,
conferência independente dos registros e reprodução de extração nova são
obrigatórios. Falhas ficam preservadas. Um caso obrigatório bloqueado mantém
C16-A pendente. A admissão de recursos precede builds, testes e cada boot;
VMs não se sobrepõem a compilação, produtores hospedados ou retenção.

C16-B valida os candidatos exatos no Linux do i9 e em bare metal, com backup
e releitura do SanDisk, GRUB controlado por serial, provas de integridade e
três pares intercalados por carga. A dispensa do alvo universal de 50 us
da C12 permanece registrada. Um i9 com um só nó não demonstra ganho físico
NUMA. O aceite final permanece com William.
