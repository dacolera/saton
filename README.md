# Saton

Emulador experimental de Sega Saturn escrito do zero, em C11 puro.

Regra do projeto: nenhuma dependência de terceiros. Só o compilador C, a libc e o
`make`. Nada de SDL, nada de núcleos de CPU prontos, nada de assembler externo
(os programas de teste são montados à mão, em hexadecimal).

## Estado atual

| Componente | Situação |
|---|---|
| SH-2 (SH7604), interpretador | Conjunto de instruções completo, delay slots, exceções, interrupções, SLEEP |
| DIVU (divisor interno) | 32/32 e 64/32, flag e interrupção de overflow |
| FRT (timer interno) | Contador, OVF, OCFA/OCFB, input capture, interrupções |
| Barramento do Saturn | BIOS, work RAM baixa e alta, backup RAM, VRAMs, espelhos |
| Disassembler SH-2 | Completo, usado pelo `--trace` e pelo `--dasm` |
| SMPC, SCU, VDP1, VDP2, SCSP | Só armazenamento de registradores (stub) |
| CD block, cartucho, SH-2 escravo ligado, vídeo, áudio, controle | Ainda não |

Simplificações conhecidas no SH-2: contagem de ciclos aproximada, sem emulação de
cache, sem exceção de erro de endereço, conteúdo de DVDNTH após overflow do DIVU
não modelado, DMAC/WDT/SCI internos ausentes.

## Uso

```
make            # gera build/saton
make test       # roda a suíte de testes

build/saton --bios bios.bin --steps 5000000 --trace --verbose
build/saton --bin programa.bin@06004000
build/saton --dasm programa.bin 06004000
```

A BIOS não acompanha o projeto: é preciso extrair a do seu próprio console
(imagem de 512 KB). Com os chips ainda em stub, a BIOS trava cedo esperando o
SMPC; o `--trace` mostra exatamente onde.

## Estrutura

```
src/types.h      tipos e leitura/escrita big-endian
src/sh2.c        CPU SH-2 e periféricos internos
src/sh2_dasm.c   disassembler
src/saturn.c     mapa de memória e ligação das duas CPUs
src/main.c       linha de comando
tests/           testes do núcleo
```

## Próximos passos

1. SMPC (comandos de reset, relógio, liga/desliga do SH-2 escravo, região) para a BIOS avançar.
2. SCU: controlador de interrupções, timers e DMA.
3. Temporização de vídeo (VBLANK/HBLANK) e VDP2 em modo bitmap e tiles, com saída em arquivo PPM.
4. Janela própria falando o protocolo X11 direto pelo socket, sem Xlib.
5. VDP1 (sprites e polígonos), depois CD block e leitura de imagem de disco, depois SCSP e 68000.

## Licença e créditos

Saton é distribuído sob a licença BSD de 3 cláusulas (arquivo `LICENSE`).
Qualquer uso, cópia ou redistribuição, em código-fonte ou em binário, com ou sem
modificações, é obrigado a manter o aviso de copyright e dar crédito ao autor
original, dacolera. O nome do autor não pode ser usado para promover projetos
derivados sem autorização por escrito.
