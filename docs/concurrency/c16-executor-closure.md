# C16 · Encerramento da validação de SMP e NUMA

**PASS_TOTAL_EXECUTOR_C16 em 30/12/2026.** William condicionou o aceite ao
parecer técnico final. As verificações passaram e o parecer é favorável.
Estão encerrados o ciclo de concorrência (13/13) e a extensão SRAT/NUMA (4/4).

## 1. O que o equipamento demonstrou

A [matriz local](c16-a-software.md) completou 19 boots e 253 chamadas de
comando com retorno zero. Houve configurações com até 129 CPUs virtuais,
128 GiB de RAM e quatro nós, em testes distintos. Ao inverter as distâncias
em dois perfis de quatro nós, a alocação mudou o destino remoto de 1 para 2.
O teste do escalonador conferiu a proximidade da pilha em empates.

Os [seis perfis](c16-b-preparation.md) passaram no Linux do i9 em QEMU/KVM
antes da instalação. Os dez boots físicos selecionados foram laboratório,
medição, interrupções, três pares de comparação e produção. Cada retorno
automático ao GRUB dependia da validação da carga anterior. Os seis retornos
passaram. A produção recebeu `mem` e `cpu` pelo teclado local, manteve a
serial somente para saída e entregou as 24 linhas em 1,367 s após o cabeçalho.
O serviço terminou com código zero e liberou a porta.

As dez listagens ACPI continham as mesmas 31 entradas, com duas MCFG,
12 SSDT e nenhuma SRAT ou SLIT. Comparar o conteúdo das duas MCFG continua
útil. A listagem mostra seus endereços e tamanhos. Os cinco boots que
emitiram o resumo NUMA confirmaram um nó de compatibilidade. O i9-12900K
tinha 24 CPUs lógicas, 16 núcleos, um pacote, TSC qualificado a 3.187.200.000 Hz
e LAPIC a cada 1.000 µs. Para medir o benefício de memória local sobre
remota ainda precisamos de equipamento com vários nós físicos.

A produção preservou os 17.014.837.248 bytes de RAM e o mapa de CPUs
da referência 040. O intervalo carregado do kernel aumentou 49.152 bytes,
exatamente as 12 páginas a menos na contagem inicial de páginas livres.
A referência 040 só guardou metadados do mapa EFI. A [análise dos mapas
e dos kernels](c16-b-i9.md) detalha as comparações possíveis.

## 2. O que melhorou e o que ainda exige atenção

Cada par começou com a C12 (`2f8250f144642c1a`) e terminou com a versão
em validação (`387cb14e4a2e01c6`). A tabela mostra a mudança percentual
em relação à C12 dentro de cada par. A última coluna é a mediana dessas
três mudanças. Menos tempo e mais operações por segundo são resultados
favoráveis.

| Medida | Par 1 | Par 2 | Par 3 | Mediana |
| --- | ---: | ---: | ---: | ---: |
| Tempo para concluir os despertares | −29,8% | −27,4% | −27,1% | −27,4% |
| Vazão nos despertares | +42,5% | +37,7% | +37,2% | +37,7% |
| Vazão na carga só de CPU | −1,8% | −2,2% | +4,2% | −1,8% |
| Vazão com prioridades mistas | +42,8% | +58,0% | +66,5% | +58,0% |

1. **Despertares.** Em 6.144 retomadas por execução, o p99 da espera para
   retomar em outra CPU passou de 15,05–19,72 ms para 5,17–6,90 ms. A
   mediana das mudanças foi −71,6%. A quantidade de migrações aumentou
   122,9% na mediana. A espera média pela trava da fila local subiu 57,2%.
2. **Carga mista.** A maior parte do ganho veio dos quatro trabalhadores
   que calculavam sem pausas. Para os outros 24, que alternavam trabalho
   e espera, a mudança de vazão foi de −1,0%, +3,3% e +4,2%. Ainda falta
   medir uma tecla real sob carga.
3. **CPU.** A direção do resultado mudou no terceiro par. Três pares
   descrevem este equipamento e incluem todas as mudanças entre as versões.
   Eles não isolam o efeito da política NUMA.
4. **Interrupções.** A [prova dedicada](c16-b-i9.md#9-prova-de-interrupções-e-memória)
   qualificou 264 combinações. Em 241 delas, o pico atingiu ou superou 50 µs.
   O maior intervalo foi 2.483.164 ns. A classificação continua `EXCEEDED`.
   A dispensa expressa do mantenedor vale para a meta de tempo.

## 3. Como conferir o resultado

As 18 cargas produziram 316.226 eventos, sem perdas nem eventos inválidos.
O leitor conferiu 756 linhas de classes de travas, 432 de CPU, 768 de
trabalhadores, 12.086 contagens de lotes e nove comparações por carga e par.
Nove esperas externas à janela somaram 1.040 ns e ficaram separadas.
A política histórica `task-state-pending-v1` ficou restrita à referência.
O [primeiro corte incompleto da topologia](c16-b-i9.md#5-primeira-tentativa-física)
permanece documentado e sem crédito.

A entrega privada contém os arquivos abaixo. Os caminhos em `backups/`
nos recibos históricos identificam a coleta original, removida na limpeza.
Os pacotes são independentes da árvore publicada. Os identificadores
históricos descrevem as revisões testadas antes da consolidação da branch.

| Pacote | SHA-256 |
| --- | --- |
| `HobbyOS-C16-A-evidencias.zip` | `b7df32f4c4495f30d66d72e19a4c0b50ed006a5391c3d89d48d7cdabff28b7dd` |
| `HobbyOS-C16-B-i9.zip` | `d592d74c98c1c8eeedb150035065be21f51b6b128abdf66a0d930fcd8ade6caa` |

O pacote B tem 231.579.763 bytes e 703 entradas. Duas extrações novas
passaram em `PASS_C16_B_ISOLATED_REPLAY`, incluindo a execução do leitor
retirado do próprio ZIP. Landlock bloqueou a leitura do arquivo de controle
original no processo principal e no filho. O isolamento cobre arquivos.
O relatório físico e os oito CSVs coincidiram byte a byte. O SHA-256 de
`isolated/replay/result.json` foi
`261909d19026e27791fe44850719e8185c08b48ee692c6211eaec5029183e7d1`.
O arquivo `REPRODUZIR.md` acompanha o ZIP. Os recibos automáticos preservam
o estado anterior ao aceite do mantenedor.

A identificação visual **0.4** foi aplicada ao carregador, ao terminal e
ao comando `version` após a campanha. Os binários físicos e seus hashes
permanecem vinculados à versão efetivamente testada.
