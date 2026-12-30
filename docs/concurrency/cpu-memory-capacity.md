# Capacidade de CPUs e memória em x86-64 UEFI

A mesma imagem de produção aceita um único processador lógico e também
máquinas com vários pacotes, núcleos e threads. A configuração padrão
reserva espaço para até 2048 CPUs lógicas. O sistema calcula a população
durante o boot e usa o mapa de memória do firmware. Uma máquina com 512 MiB
pode executar o kernel x86-64. A quantidade de RAM necessária depende também
do número de CPUs e das reservas de firmware e dispositivos.

## Referência no Linux

No Linux v6.17, [Kconfig para x86](https://github.com/torvalds/linux/blob/v6.17/arch/x86/Kconfig#L918-L972)
define `NR_CPUS` e usa limites dependentes da configuração. O caso x86-64
com `CPUMASK_OFFSTACK` pode chegar a 8192. A
[enumeração da topologia](https://github.com/torvalds/linux/blob/v6.17/arch/x86/kernel/cpu/topology.c#L440-L490)
estabelece a população possível no boot. As
[máscaras](https://github.com/torvalds/linux/blob/v6.17/include/linux/cpumask.h)
usam índices lógicos. A [alocação por CPU](https://github.com/torvalds/linux/blob/v6.17/mm/percpu.c)
organiza o armazenamento de acordo com as CPUs possíveis. O
[mapa de memória x86](https://github.com/torvalds/linux/blob/v6.17/arch/x86/kernel/e820.c)
e o [memblock](https://docs.kernel.org/core-api/boot-time-mm.html) distinguem
regiões disponíveis e reservadas desde o boot. Esses mecanismos orientaram o
desenho do HobbyOS. A implementação local mantém os contratos do projeto
para UEFI, IRQ, escalonamento e duração das referências.

## Admissão de processadores

* `make production-image` usa `MAX_CPUS=2048`. Um valor inteiro entre 32 e
  2048 permite construir uma imagem menor. Por exemplo,
  `make production-image MAX_CPUS=32`. Esse valor é o teto de compilação.
  As duas imagens podem iniciar com uma única CPU. A mudança de configuração
  invalida os objetos do kernel na compilação incremental.
* A MADT fornece entradas habilitadas e valida duplicatas. O índice denso
  identifica estruturas internas. O APIC ID de 32 bits identifica o destino
  físico mesmo em tabelas esparsas. O xAPIC exclui IDs a partir de 255. O
  x2APIC permite IDs maiores. O identificador de difusão é inválido para
  identificar um processador individual.
* O kernel percorre as entradas em ordem de firmware. Se o BSP aparecer
  depois do limite, ocupa a última posição admitida. A ausência do BSP e
  identidades inválidas impedem a inicialização. `[SMP][CAPACITY]` informa
  os totais detectado, admitido, excluído e inalcançável, além do limite.
  `ONLINE` e `CPU_READY` são confirmações distintas para cada CPU. O conjunto
  fica estável até o desligamento. O boot exige todas as CPUs admitidas.
* As máscaras usam palavras de 64 bits. O bootstrap aguarda a saída de
  cada AP da raiz temporária. A conclusão de uma invalidação de TLB exige
  confirmações válidas de todos os alvos, inclusive os de índice acima
  de 31. Uma resposta com APIC incorreto, uma falta ou uma falha de envio
  impede a reutilização. A tabela de IDs do publicador compara os IDs
  completos mesmo quando há colisão de índices.
* O RCU verifica cada participante em cada período de graça. O snapshot
  fornece a máscara completa e a contagem. `taskdiag rcu` inclui registros
  `[RCU][MASK]` em máquinas acima de 32 CPUs. Campos históricos de 32 bits
  mostram a parte baixa. Os leitores, o caminho de espera e a exclusão do
  reclamador conservam os contratos de [RCU](rcu.md).
* A colocação preserva a ordem por domínio, o primeiro membro de cada grupo
  e a afinidade explícita. O corte global de observação usa guardas fora
  da pilha. Apenas a aquisição ordenada das filas com IF limpo pode usar a
  extensão do validador. O ganho de escala não qualifica a duração da seção
  crítica. O período do LAPIC permanece 1000 µs.
* O [lock enfileirado](queued-spinlock.md) usa uma palavra atômica de 64
  bits. Os [timers](per-cpu-timers.md) codificam o dono em 16 bits e
  mantêm contadores de 48 bits sem reutilização após esgotamento.

## Memória e transição UEFI

O carregador mantém os dados de entrega acessíveis na janela inicial de
0 a 4 GiB, inclusive mapa, descritor de vídeo, RSDP, fonte e logo. Usa
`AllocateMaxAddress` e só copia objetos altos quando necessário. O endereço
do framebuffer continua sendo o recurso de vídeo do firmware. A capacidade
alocada do mapa e o comprimento retornado por `GetMemoryMap` são separados.
Se o mapa crescer, o carregador solicita mais páginas, refaz a consulta e usa
a chave atual. Após uma tentativa de
[ExitBootServices](https://uefi.org/specs/UEFI/2.10/07_Services_Boot_Services.html#efi-boot-services-exitbootservices)
só usa serviços de memória para repetir a transição. O formato aceito
comporta até 1024 descritores e passo entre 40 e 256 bytes.

O gerenciador físico trata três quantidades separadamente.

| Medida | Significado |
| --- | --- |
| `ram_bytes` | Soma dos intervalos EFI de RAM reconhecidos, tipos 1 a 7, 9 e 10 |
| `span_bytes` | Fim exclusivo do intervalo de RAM mais alto, incluindo lacunas anteriores |
| `bitmap_bytes` | Espaço das duas máscaras de quadros de 4 KiB, arredondado a páginas |

Uma reserva distante de firmware ou uma janela PCI pode ter endereço muito
alto sem acrescentar RAM. Só a memória convencional elegível fornece quadros
livres. `mem` soma os quadros livres globais e os retidos nos caches por CPU.
O total pode ser menor que o valor indicado nos módulos instalados. O mapa
direto de RAM tem uma reserva virtual de 64 TiB e respeita a largura física,
a classificação de cada região e os intervalos excluídos. O bitmap precisa
de um bloco contíguo alcançável antes da ativação desse mapa. Um espaço
físico muito esparso aumenta o custo do bitmap.

A alocação de tabelas de posicionamento, amostras de carga e áreas do
registro usa o número de CPUs admitidas após a ativação do mapa direto.
Parte dos metadados ainda é dimensionada pelo teto da imagem. Algumas
tabelas de relações entre CPUs crescem quadraticamente. Cada AP também
precisa de pilhas e estruturas locais. Falta de memória, recursos obrigatórios
ausentes e firmwares incompatíveis continuam sendo limites reais.

O perfil opcional `IRQ_LATENCY=1` prepara os registros de medição e as
janelas de calibração para as CPUs admitidas quando o diagnóstico é
solicitado. A preparação ocorre com interrupções habilitadas, antes de
publicar os gravadores para uso em IRQ. O teste hospedado exercita o
mesmo caminho de alocação do kernel para 65 CPUs e injeta falhas em onze
pontos de alocação. O perfil tem uma verificação de compilação separada.

```bash
make stack-check JOBS=8 SELFTEST=1 DEBUG_ASSERT=1 IRQ_LATENCY=1
```

## Validação reproduzível

Na raiz do projeto, com GCC, GNU-EFI, QEMU e OVMF disponíveis, use diretórios
novos para cada execução. O script de VM cria um disco privado e encerra a VM
pelo monitor. Execute uma VM por vez.

```bash
make deps-check
bash scripts/test-capacity-host.sh /tmp/hobbyos-capacity-host
make kernel-check JOBS=8 SELFTEST=0 DEBUG_ASSERT=0
make -j8 production-image
make stack-check JOBS=8 SELFTEST=0 DEBUG_ASSERT=0
python3 -B scripts/test-capacity-qemu.py --cpus 1 --mib 512 \
  --runtime /tmp/hobbyos-small --output /tmp/hobbyos-small-record
python3 -B scripts/test-capacity-qemu.py --cpus 65 --mib 8192 \
  --runtime /tmp/hobbyos-wide --output /tmp/hobbyos-wide-record
python3 -B scripts/test-capacity-qemu.py --verify --output /tmp/hobbyos-wide-record
```

O teste hospedado usa o C do kernel e do carregador com serviços de firmware
e instruções privilegiadas substituídos. Cobre configurações 32, 65 e 2048,
entradas esparsas, BSP tardio, máscaras com lacunas, afinidade, respostas
duplicadas, ausentes e inválidas, colisões de IDs, bootstrap, ordem das
filas, limites do mapa e integridade do PMM. Os testes com 2048 índices
não executam 2048 processadores simultâneos.

Para exercitar pacotes e SMT, `--smt` usa dois sockets com duas threads
por núcleo. O teste compara as contagens do kernel com a geometria solicitada
e, quando há lacunas, exige IDs APIC fora do intervalo dos índices lógicos.

Em laboratório, `--high` exige uma imagem `SELFTEST=1` e RAM acessível acima
de 4 GiB. Confere a alocação, a tradução inversa, escrita e leitura nas duas
extremidades de três páginas, uma tabela de páginas, liberação e realocação.
Confere também a soma dos descritores e a integridade do fluxo debugcon.
Para convidados a partir de 16 GiB o QEMU usa alocação sob demanda. O teste
valida o mapa e acessos selecionados. Não percorre todo byte da RAM.

O roteiro serial aceita `--with-wide` para acrescentar o papel SMP65 aos
quatro originais. O H2 segue limitado a 1 MiB por resposta e detecta perdas.
Alguns testes especializados conservam formatos de 32 ou 64 bits e recusam
populações maiores. A auditoria de laboratório de invalidações retém no
máximo 8192 transações e 262144 amostras de destino com indicação explícita
de esgotamento. Esses limites de diagnóstico não governam a população do
kernel em produção. A matriz de software não certifica hardware físico,
desempenho, latência, hotplug, NUMA ou compatibilidade com qualquer PC.

## Cobertura da fase de capacidade

A rodada local de 24 de dezembro de 2026 incluiu 13 inicializações de
capacidade Q35/KVM. Com o mesmo ELF e a mesma imagem de produção, os
pares de CPUs lógicas e RAM abaixo chegaram ao shell com todos os
processadores admitidos prontos e os testes de integridade aprovados.

| CPUs lógicas | RAM da VM |
| ---: | ---: |
| 1 | 512 MiB |
| 2 | 1 GiB |
| 4 | 2 GiB |
| 33 | 4 GiB |
| 65 | 8 GiB |
| 129 | 12 GiB |
| 68 | 16 GiB |
| 2 | 32 GiB |
| 2 | 64 GiB |
| 2 | 128 GiB |

O caso de 68 CPUs confirmou 34 núcleos em dois pacotes, duas threads
por núcleo e IDs APIC de 0 a 33 e de 64 a 97. A compilação compacta
admitiu 32 das 33 CPUs apresentadas com 2 GiB. Duas inicializações de
laboratório confirmaram o uso de páginas acima de 4 GiB em 8 e 128 GiB.

O máximo de 2048 foi exercitado nos testes em C com CPUs simuladas.
A maior inicialização em QEMU teve 129 CPUs lógicas. O host oferecia 12.
A validação desta fase é funcional. A medição de desempenho e a ligação
serial física permanecem reservadas para a C12 no i9-12900K.
