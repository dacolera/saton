# Saton

Emulador experimental de Sega Saturn escrito do zero, em C11 puro.

Regra do projeto: nenhuma dependência de terceiros. Só o compilador C, a libc e o
`make`. Nada de SDL, nada de núcleos de CPU prontos, nada de assembler externo
(os programas de teste são montados à mão, em hexadecimal).

## Estado atual

A BIOS original já inicializa e mostra a tela do logo do console, com os planos
de fundo do VDP2 e os sprites do VDP1.

| Componente | Situação |
|---|---|
| SH-2 (SH7604), interpretador | Conjunto de instruções completo, delay slots, exceções, interrupções, SLEEP |
| DIVU e FRT (internos do SH-2) | Divisão 32/32 e 64/32, timer, input capture, interrupções |
| Barramento do Saturn | BIOS, work RAM baixa e alta, backup RAM, VRAMs, espelhos |
| SMPC | Comandos de sistema, INTBACK (status, relógio, um controle digital), liga e desliga do SH-2 escravo, troca de clock |
| SCU | Controlador de interrupções, DMA direto, timer 0 |
| VDP2 | Temporização de vídeo NTSC, planos NBG0 a NBG3 (células e bitmap), camada de sprites, color RAM, prioridades, back screen, color offset |
| VDP1 | Lista de comandos, sprites normais, escalados e distorcidos, polígonos, linhas, clipping, todos os modos de cor, Gouraud, meia transparência, troca e limpeza de framebuffer |
| Disassembler SH-2 | Completo, usado pelo `--trace` e pelo `--dasm` |
| SCSP | Só armazenamento de registradores (stub) |
| CD block, cartucho, janela, áudio, entrada de controle | Ainda não |

Simplificações conhecidas: contagem de ciclos aproximada, sem emulação de cache,
sem exceção de erro de endereço, DMAC/WDT/SCI internos ausentes, DMA indireto e
DSP da SCU ausentes. No VDP2 faltam planos de rotação, janelas, color
calculation, sombra de sprite, line scroll, mosaico e entrelaçado. No VDP1 faltam
framebuffer de 8 bits e de alta resolução e o tratamento exato de end codes.

## Uso

```
make            # gera build/saton
make test       # roda a suíte de testes

build/saton --bios bios.bin --frames 300 --ppm quadro.ppm
build/saton --bios bios.bin --steps 5000000 --trace --verbose
build/saton --bin programa.bin@06004000
build/saton --dasm programa.bin 06004000
```

A BIOS não acompanha o projeto: é preciso extrair a do seu próprio console
(imagem de 512 KB). O `--ppm` grava o último quadro completo em formato PPM.

## Estrutura

```
src/types.h      tipos e leitura/escrita big-endian
src/sh2.c        CPU SH-2 e periféricos internos
src/sh2_dasm.c   disassembler
src/saturn.c     mapa de memória e ligação das duas CPUs
src/smpc.c       SMPC
src/scu.c        SCU
src/vdp1.c       VDP1
src/vdp2.c       registradores e temporização do VDP2
src/vdp2_render.c  renderização do VDP2
src/main.c       linha de comando
tests/           testes do núcleo
```

## Próximos passos

1. CD block e leitura de imagem de disco (ISO e CUE/BIN), para a BIOS carregar um jogo.
2. Janela própria falando o protocolo X11 direto pelo socket, sem Xlib, com entrada de controle.
3. Restante do VDP2 (rotação, janelas, color calculation) e da SCU (DSP, DMA indireto).
4. SCSP e 68000 para o áudio.

## Licença e créditos

Saton é distribuído sob a licença BSD de 3 cláusulas (arquivo `LICENSE`).
Qualquer uso, cópia ou redistribuição, em código-fonte ou em binário, com ou sem
modificações, é obrigado a manter o aviso de copyright e dar crédito ao autor
original, dacolera. O nome do autor não pode ser usado para promover projetos
derivados sem autorização por escrito.
