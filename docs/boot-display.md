# Entrada gráfica

A última operação gráfica da UEFI limpa a tela e usa o GOP para exibir o primeiro quadro antes da obtenção final do mapa de memória. O kernel só volta a desenhar com o mapeamento do framebuffer validado. O texto de diagnóstico continua na serial. Durante a inicialização, a área de 56 × 56 pixels fica na horizontal central e a cinco sextos da altura da tela.

O fluxo de bootstrap desenha em pontos de progresso e durante a espera por CPU e pela tarefa de dispositivos. O indicador não cria tarefas nem espera por quadros. Ele pula quadros atrasados e também funciona com uma CPU. A atualização é cooperativa. Uma operação longa sem ponto de atualização pode deixar o indicador momentaneamente parado. Os campos de intervalo em milissegundos medem o período com relógio disponível, dividido pela liberação das interrupções do BSP. O firmware e o período sem relógio ficam fora dessa medição.

Antes da animação da logo o kernel apaga a área inteira do indicador. A proteção de cadência da splash compara os ticks globais com o tempo transcorrido desde CPU_RELEASE, quando o BSP ainda estava com interrupções mascaradas. Permanecem os limites de tempo, a política de cadência, a detecção de estagnação e a retomada da console nas saídas de erro.

## Reprodução

Compile e execute o ensaio de desenho, incluindo os casos de inicialização longa e de cadência realmente baixa.

```sh
gcc -std=gnu11 -O2 -Wall -Wextra -Werror -no-pie -ffunction-sections -fdata-sections -Wl,--gc-sections scripts/boot-display-host.c -o /tmp/hobbyos-display-host
/tmp/hobbyos-display-host
```

Em cada VM grave o log integral em qemu-serial.log. Use screendump pelo HMP para obter start.ppm, aps.ppm, time.ppm e pci.ppm durante o indicador, logo.ppm durante HOLD e terminal.ppm ao receber SHELL_READY. Preserve o tamanho original. O leitor confere a região desenhada, a mudança entre quadros, a ausência do indicador na apresentação da logo e a ordem até a prontidão.

```sh
python3 -B scripts/verify-boot-display.py "$diretorio" --cpus 1
python3 -B scripts/verify-boot-display.py "$diretorio24" --cpus 24
```
