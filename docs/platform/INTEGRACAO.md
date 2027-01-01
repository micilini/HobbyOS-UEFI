# Versão integrada para testar no i9

**Etapa 15 · PASS TOTAL em software · 31/12/2026**

William, esta etapa responde a uma pergunta simples. Quando você escolhe
uma opção no GRUB, entra em memória o mesmo kernel que passou nos testes?

**No GRUB virtual, sim.** Fizemos três partidas independentes por teclado
USB. Em cada uma, lemos de volta o trecho executável do kernel na memória
virtual e comparamos todos os bytes com o ELF daquela opção. As três
opções carregaram o código esperado. A conferência incluiu a entrega UEFI
e os comandos `mem`, `cpu` e `pci`.

## 1. O que ficou congelado

1. A revisão `bcbf2be` contém os 1.612 arquivos de entrada verificados nas
   seis construções. O identificador em produção é `f661c905109d67e7`, com
   `rx=0`. Todas usam o mesmo carregador com `BOOT_MENU=1`.
2. O commit `3ed6728` altera dois programas de teste. O leitor da recuperação
   xHCI voltou a receber o tipo de teclado e o número de CPUs do verificador
   comum. Os testes de energia e de recuperação USB ganharam `--boot-menu`
   para usar o mesmo carregador das candidatas. A diferença foi conferida
   arquivo por arquivo. O kernel e o carregador ficaram intactos.
3. O notebook tem 12 CPUs lógicas. Usamos GCC 13.3, binutils 2.42, GNU Make
   4.3, Python 3.12 e QEMU 8.2.2 com KVM, q35 e OVMF. A memória disponível,
   o espaço em disco, os parâmetros e os leitores estão registrados junto
   às coletas.

## 2. O que vimos no terminal

1. **Boot e inventário.** Seis cenários de entrega UEFI, oito de serial,
   cinco de ACPI, cinco de PCI e três de recursos da placa. O verificador
   voltou a ler as cópias do mapa de memória e as tabelas extraídas.
   Confrontou as listas PCI com o inventário do QEMU antes e depois das
   consultas. A comparação das duas MCFG do i9 exige os dados reais.
2. **Energia.** Com uma CPU e com quatro CPUs o QEMU registrou o reinício,
   uma nova partida e o desligamento. Com descrições de suspensão conflitantes,
   o kernel recusou desligar. Em uma cópia de laboratório, cancelamos o
   reinício depois da confirmação dos outros três processadores. Nos dois
   casos, os temporizadores seguiram ativos e o teclado permitiu repetir
   `pci`, `mem` e `cpu`.
3. **USB e diagnóstico.** Repetimos a falha de partida do xHCI em dois
   pontos, a remoção com DMA em quarentena, o isolamento entre duas
   controladoras, o teclado por hub e o PS/2. Exercitamos o diagnóstico
   com disco ausente, sem xHCI, sem teclado e sem a fonte de texto.
   O perfil com recepção serial ficou restrito à prova virtual.
4. **Memória ao vivo.** Em repouso, sob carga e com 256 MiB de RAM, foram
   dez quadros por cenário e 23.774.720 pixels conferidos. A tarefa observada
   foi de 0 para 64, 192 e 128 KiB e voltou a zero. A tarefa de controle
   ficou em zero. O monitor e a contabilidade por proprietário concordaram.

### O custo das setas

| 100 setas por sessão | Mediana | p99 | Pior |
| --- | ---: | ---: | ---: |
| Terminal | 0,084 ms | 0,357 ms | 0,545 ms |
| TASKMAN | 0,254 ms | 0,469 ms | 0,603 ms |

O tempo começa quando a tecla já traduzida é encaminhada e termina quando
o comando conclui o tratamento. No TASKMAN isso inclui o desenho. O monitor
manteve os horários de coleta e não fez alocações após o aquecimento.
A repetição confirma a resposta rápida observada na [etapa 13](RESPOSTA.md).
O notebook também executava conferências de arquivos. Esta sessão não mede
um ganho geral de CPU nem o tempo físico do painel.


## 3. O que ainda custa tempo

1. **Da entrada à tela.** Os dez cenários reconciliaram 409 eventos, sem
   perda ou duplicação. A repetição automática também foi contada. Para
   48 teclas USB no terminal com o rastreamento completo, a mediana foi
   0,250 ms e o pior tempo foi 0,434 ms. Para as 48 setas do TASKMAN,
   0,308 ms e 0,629 ms. Os percursos começam antes do encaminhamento
   medido na tabela acima e pertencem a outras execuções.
2. **Interrupções desabilitadas.** A referência histórica de 50 µs foi
   atingida ou ultrapassada em 722 de 323.151 intervalos. Resultado
   **EXCEEDED**. Na CPU 1, o maior intervalo durou 3,482 ms. A trava
   `g_serial_lock` esteve ocupada por 3,481 ms dentro dele. O intervalo
   terminou 243 ms antes da primeira tecla daquela rodada. A serial merece
   uma medição no i9. Não há evidência de que essa janela atrasou a tecla.
3. **Recuperação depois da carga.** Em cada execução o sistema liberou os
   recursos de 49 tarefas. A volta à base levou 7,152 s com memória contígua
   e 6,993 s com fragmentação. Com 128 páginas livres na área observada, o
   maior trecho contínuo tinha 128 páginas no primeiro caso e uma no segundo.
   Ao final, voltaram as 256 páginas contíguas e a quantidade inicial de RAM
   livre nos dois casos.
4. **Escala virtual.** As 12 configurações combinaram 1, 4, 24, 33, 65
   e 129 CPUs, de 1 a 48 tarefas e de 512 MiB a 2 GiB de RAM. Os registros
   confirmaram 3.848 respostas entre processadores e 804 adulterações
   detectadas pelo leitor. As 129 CPUs sobre 12 lógicas concluíram a carga
   em 7,429 s. Seis configurações usaram HPET depois da qualificação do
   relógio, inclusive a de quatro CPUs e 2 GiB. Comparar só o tempo bruto
   misturaria o custo do relógio com o da topologia simulada.
5. **Memória e migrações.** Em quatro nós, a primeira alternativa à
   memória local mudou do nó 1 para o 2 quando invertemos as distâncias.
   A seleção acompanhou a topologia. Os testes entre irmãos SMT virtuais
   e entre núcleos virtuais observaram 80 retomadas e 16 migrações.
   Não mudamos pesos do escalonador nem o período do temporizador.

## 4. Como reconhecer as imagens

**Candidatas para o i9.** A seleção foi feita pelo teclado no GRUB virtual.
Em cada caso, o carregador, o kernel, o logotipo e a fonte vêm da pasta
da opção escolhida. O GRUB recebe comandos pela serial antes de iniciar
o HobbyOS. As três imagens usam o teclado local para os comandos.

| Opção | SHA-256 do kernel | SHA-256 do disco FAT |
| --- | --- | --- |
| Produção | `666b67d5ced53e5ad7545712ce1dd88d5e42ef2c1ee8f64cf7834c7afd01e948` | `4cd001dd564c95b3a1c0f343809b07998684ed30452d538977b42fb3a2113713` |
| Laboratório comum | `40375308b6ccae5cce8bbf997f9cd01ca822c7b111e5f16bb709d1662900e497` | `d9a3d7f63949b2f7b5988647f66587caea80baec3b39e6507b6ffc94543936e7` |
| Migração de CPU | `630fae6ca7f6a7d0df5770b9ca97ae730e8f0e57705569e7cec69782800d0cbd` | `ebb6055e7da72d931da576d15913dca0e06c8ac02f75395f298d87b703109b61` |

**Perfis restritos à prova em software.** O perfil de tempo de tecla
depende do relógio aceito em KVM. O de trabalho de fundo mede a recuperação
sob pressão. Só o último recebe comandos pela UART virtual em `0x3f8`.

| Opção | SHA-256 do kernel | SHA-256 do disco FAT |
| --- | --- | --- |
| Tempo de tecla | `fa68829e528c9c0decdbd48debf631750bb87c102753ad748b23dfbbd12250c7` | `d4840dd30a1d24f4a206e1d257e11427f5af322fca3d41e7d5dfe667fda71cd3` |
| Trabalho de fundo | `f6e3e5e8e08393bd1f5d248e7f17818b9f8154862163496848b642b3540e4e98` | `5698ad5d5b2e772341c767637222ede76be6531b7959fe4bc8c5be911eafb2ce` |
| Console serial | `8b6afe30fbdb83b1b3ffab88bbd52eb72fa6206799ef89f769ce1d5f5f2773a8` | `7bc9405c6251c319b9aabb83de3103ea64f6d4142b6efbfad0cfe56e2ae06cfb` |

O SHA-256 do `BOOTX64.EFI` do HobbyOS é
`315b943fa9f5e61b6d629614c308eb34e0b10a337a0e7d0d67f9869df2ebb58c`.
Esse hash identifica o carregador chamado pelo GRUB. A comunicação pela UART PCI
do i9 depende de confirmar a porta e o dispositivo no sistema hospedeiro. O disco virtual
usado aqui fica exclusivamente no QEMU.

## 5. O que ainda depende do hardware

O i9, a COM e a mídia física ficaram fora da campanha original da etapa 15.
William autorizou a etapa 16 depois desta integração. A coleta no i9
motivou uma nova revisão. Consulte a [conferência do i9](HARDWARE.md)
para identificar as imagens atuais e as provas ainda pendentes.

1. **Primeiro, o inventário do i9.** Conferir as duas MCFG completas, as faixas PCI,
   a origem da serial e a relação entre CPUs, núcleos, irmãos e memória.
   Repetir em KVM no próprio i9 antes da partida direta.
2. **Recuperação e monitor.** Para isolar uma controladora USB precisamos
   de outra controladora em operação com teclado independente. Duas portas
   do mesmo controlador não bastam. Confirmar a posição dos teclados antes
   de testar. No laboratório comum, `taskmantest live load` mostra o consumo
   durante a carga. Aguardar `LIVE_READY`, sair com `Esc` e conferir a liberação.
3. **Pares de CPUs.** Escolher os números de CPU pela topologia observada.
   A sonda `taskmantest migration A B` aceita um par por partida. O leitor
   `scripts/test-migration-probe.py --serial LOG --pair A B` confere o registro.
   Intercalar as repetições e registrar temperatura, frequência, afinidade
   e relógio. Manter o período de 1 ms e os pesos do escalonador.
4. **Encerramento.** Na produção, confirmar por teclado local `mem`,
   `cpu` e `pci`. A serial do kernel só transmite. Se o i9 expuser um único
   nó, a prova física de memória remota continua pendente. A sonda NUMA
   virtual exige quatro CPUs e dois ou quatro nós. A comparação física
   exige hardware com memória efetivamente local e remota.

## 6. Como conferir a prova

1. Foram 108 sessões virtuais em QEMU, incluindo nove partidas de diagnóstico
   UEFI. Duas sessões observaram ainda a nova partida após `restart`.
   Os três conjuntos hospedados cobriram 34, 18 e 27 suítes de código C,
   verificações de registros e controles negativos. As provas adicionais de
   escala incluíram os 45 testes de capacidade. O limite de 2.048 posições
   foi exercitado em C, em modo normal e com ASan e UBSan.
2. O pacote privado está em
   `~/.local/state/hobbyos/platform-7d23c02/phase15.tar.zst`. O arquivo
   `guide15` descreve a leitura. O manifesto cobre **54.382 arquivos**.
   O SHA-256 do pacote é
   `8c9d170ee3ad3be000573eb179bef2c36340fd23323837fb622c27e6feb88802`.
3. Em uma extração nova, o processo principal e o filho tiveram a leitura
   do projeto original recusada pelo Landlock. O pacote ficou disponível
   para leitura e os novos relatórios foram escritos fora dele.
   `verify15.log` e `ledger15` coincidiram byte a byte com os originais.
   O manifesto foi verificado antes e depois. A repetição isolada recalculou
   os resultados dos arquivos brutos, sem abrir o QEMU de novo.
4. **Ocorrências conservadas.** A validação sintática do GRUB precisou de
   uma chamada à função no arquivo de verificação. A execução isolada
   de um teste de inicialização não localizou o módulo Python do projeto
   com `-IB` e passou com o `-B` previsto para ele. A primeira configuração
   de isolamento de um leitor impedia a carga do próprio Python.
   A conferência parcial também detectou um caminho preso à pasta de
   coleta. O leitor passou a localizar o arquivo dentro da nova extração.
   As tentativas recusadas e os controles permanecem no pacote.
