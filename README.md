# Saton

Emulador experimental de Sega Saturn escrito do zero, em C11 puro.

Regra do projeto: nenhum código de emulação pronto. O núcleo é todo próprio e
só precisa do compilador C, da libc e do `make`; nada de núcleos de CPU
prontos, nada de assembler externo (os programas de teste são montados à mão,
em hexadecimal). As partes de plataforma podem usar as bibliotecas do sistema
quando elas ajudam no desempenho, como o Vulkan para mostrar a imagem.

## Estado atual

A lista de compatibilidade, gerada pela varredura automática de todos os
jogos, fica em https://dacolera.github.io/saton/ (gerada por
`tools/compat_page.py` a partir do resultado do `tools/sweep.sh`).

A BIOS original inicializa, autentica o disco e entrega o controle ao jogo. Os
primeiros jogos comerciais já executam seu próprio código e desenham na tela
(Panzer Dragoon e Virtua Fighter 2 entram na primeira fase e na primeira luta,
Burning Rangers entra na missão de treino, com o cenário 3D) e
respondem ao controle em uma janela própria, com o som do SCSP ao vivo, mas
nenhum é jogável ainda: falta boa parte do vídeo.

| Componente | Situação |
|---|---|
| SH-2 (SH7604), interpretador | Conjunto de instruções completo, delay slots, exceções, interrupções, SLEEP, mestre e escravo |
| Internos do SH-2 | DIVU, FRT e DMAC, com interrupções |
| Barramento do Saturn | BIOS, work RAM baixa e alta, backup RAM, VRAMs, espelhos |
| SMPC | Comandos de sistema, INTBACK (status, relógio, um controle digital), SH-2 escravo, troca de clock |
| SCU | Controlador de interrupções, DMA direto e indireto, timer 0, DSP |
| VDP2 | Temporização NTSC, planos NBG0 a NBG3 (células e bitmap), camada de sprites, color RAM, prioridades, back screen, color offset, line scroll, vertical cell scroll, janelas retangulares, por linha (bordas tiradas de uma tabela na VRAM) e de sprite, janela de color calculation, color calculation entre a tela de cima e a de baixo (por proporção ou por soma, por tela inteira, por sprite, por caractere, por código especial do ponto e pelo bit mais alto da cor), prioridade especial (por caractere ou por código especial), sombras de sprite (normal, pelo bit mais alto e transparente), mosaico (nos planos de rotação só na horizontal), color calculation estendido (três telas) e gradação, cor de linha vinda dos coeficientes de rotação, releitura dos valores iniciais da tabela de rotação pelo RPRCTL, entrelaçado de dupla densidade (os dois campos são entrelaçados numa imagem de 448 ou 480 linhas), planos de rotação RBG0 e RBG1 (parâmetros A e B, tabela de coeficientes por linha ou por ponto, troca de parâmetro pelo coeficiente ou pela janela, modos de fora do mapa), tela de cor de linha inserida sob as telas que pedem, para o cálculo de cor |
| VDP1 | Lista de comandos, sprites normais, escalados e distorcidos, polígonos, linhas, clipping, modos de cor, Gouraud, meia transparência, troca de framebuffer, modo de alta resolução (framebuffer de 1024x256 com 8 bits por pixel) e entrelaçado duplo |
| CD block | Emulado no nível dos comandos: status, TOC, play, seek, filtros, partições de buffer, transferência de setores, sistema de arquivos, autenticação |
| Imagens de disco | CHD v5 (descompressores LZMA, deflate e FLAC próprios, verificação por CRC), CUE/BIN e ISO |
| Disassembler SH-2 | Completo, usado pelo `--trace` e pelo `--dasm` |
| 68000 (CPU de som) | Conjunto de instruções completo, exceções, interrupções autovetoradas, STOP |
| SCSP | Registradores, três timers, os dois controladores de interrupção (68000 e CPU principal) e os 32 slots PCM (afinação, laços, envelope, nível, pan) e o DSP de efeitos, mixados e gravados com `--wav`. A vinheta de abertura da BIOS já sai na gravação |
| Janela, teclado e controles | Linux, protocolo X11 falado direto pelo socket (sem Xlib), um controle digital no teclado e nos controles USB ou Bluetooth, lidos direto do kernel (evdev), inclusive ligados com o jogo aberto. A imagem é ampliada na GPU pelo Vulkan (libvulkan e libxcb carregadas ao abrir a janela); sem Vulkan, a ampliação fica com o servidor X (extensão RENDER), ou com o software quando ela não existe |
| Saída de som | Linux, protocolo nativo do PulseAudio falado direto pelo socket (sem libpulse), junto com a janela |
| Áudio de CD | As faixas de áudio tocam em velocidade simples pela entrada externa do SCSP, com repetição |
| Memória de backup | Os 64 KB do endereço 0180000 ficam num arquivo entre uma execução e outra: com `--window`, em `~/.local/share/saton/backup.bin` (ou `$XDG_DATA_HOME/saton`); com `--backup ARQUIVO`, onde for indicado; `--no-backup` desliga. O arquivo é gravado um segundo depois de o jogo terminar de salvar, e ao sair, sempre por inteiro (um arquivo novo que só toma o lugar do antigo quando está completo). Sem janela e sem `--backup` a memória começa sem nenhum jogo salvo, para as imagens geradas não dependerem deles. Uma memória vazia (arquivo novo ou nenhum) começa formatada, como num console que já passou pela configuração inicial; sem isso muitos jogos só pedem para ir ao gerenciador de memória |
| Cartucho | Cartucho de RAM expandida de 4 MB (padrão) ou de 1 MB, escolhido com `--cart ram4m`, `ram1m` ou `none`. O de 4 MB também atende os jogos feitos para o de 1 MB. Cartuchos de ROM (como o do King of Fighters '95) e de dados ainda não |

Simplificações conhecidas: contagem de ciclos aproximada, sem emulação de cache,
sem exceção de erro de endereço, WDT/SCI internos ausentes, DMA do DSP só no caso comum. No VDP2 falta seguir as restrições de banco de VRAM
(ciclos de acesso por banco). No VDP1 faltam os modos de rotação e HDTV do framebuffer e o tratamento exato de end codes. No CD block faltam
subcódigo, placa MPEG e a interrupção para o host. O CUE/BIN e o ISO só
foram exercitados por testes sintéticos. No 68000 não há
exceção de erro de endereço nem modo trace, e o tempo é aproximado em quatro
ciclos por acesso ao barramento. No SCSP faltam FM entre slots, LFOs, DMA, MIDI, e os tempos de envelope seguem a forma da tabela do chip,
não o padrão exato de passos.

## Uso

```
make            # gera build/saton
make test       # roda a suíte de testes e a conferência do núcleo
make deck       # o binário do Steam Deck (Zen 2), em build/deck/saton

build/saton --bios bios.bin --disc jogo.chd --window
build/saton --bios bios.bin --disc jogo.chd --frames 2500 --ppm quadro.ppm
build/saton --bios bios.bin --disc jogo.chd --frames 3000 --pad 2700:FBFF --pad 2710:FFFF --ppm quadro.ppm
build/saton --bios bios.bin --frames 300 --ppm quadro.ppm
build/saton --bios bios.bin --steps 5000000 --trace --verbose
build/saton --disc-info jogo.chd --verify
build/saton --bin programa.bin@06004000
build/saton --dasm programa.bin 06004000
```

O binário padrão exige um processador x86-64 com AVX2 (de 2013 para cá).
A variável `ARCH` troca o conjunto de instruções usado na compilação.

A BIOS e os jogos não acompanham o projeto: use a BIOS do seu próprio console
(imagem de 512 KB) e cópias dos seus próprios discos. Na janela, a imagem fica em 4:3 com faixas
nas laterais de uma tela mais larga (`--aspect fill` estica até ocupar tudo) e é
ampliada primeiro por números inteiros, sem filtro, e só o que sobra é suavizado
(`--scale nearest` usa só o vizinho mais próximo). O `--ppm` grava o último
quadro completo em formato PPM. O `--wav` grava a saída de som (44,1 kHz, 16
bits, estéreo). O `--pad QUADRO:HEX` roteiriza o controle sem
janela (bits ativos em zero, na ordem do Saturn: Direita, Esquerda, Baixo, Cima,
Start, A, C, B, R, X, Y, Z, L). O `--disc-info --verify` confere cada bloco de um
CHD contra o CRC gravado no arquivo.

`--port1 3d` liga na porta 1 o 3D Control Pad em modo analógico, com o
direcional analógico e os gatilhos vindos do primeiro controle. `--port2 pad` ou
`--port2 3d` liga um segundo controle na porta 2. Com algo na porta 2, o
primeiro controle (e o teclado) joga na porta 1 e o segundo na porta 2; sem
isso, todos os controles jogam juntos na porta 1, como antes.

`--cd-rom ARQUIVO` roda o próprio firmware do bloco de CD (o dump de 64 KB da
ROM do SH-1 do seu console) num SH-1 emulado, no lugar do modelo por comandos.
É mais fiel e mais lento. Sem a opção, nada muda. Um estado gravado nesse modo
leva junto o bloco de CD inteiro e só carrega com a mesma ROM; estados do modo
normal e desse modo não se misturam.

Com `--window` o emulador abre uma janela, roda a 59,83 quadros por segundo e
toca o som pelo servidor PulseAudio da sessão (`--volume 0` a `100`; sem servidor
de som, segue mudo). O som do console, a 44,1 kHz, é convertido para a taxa
do dispositivo por um filtro sinc com janela de Kaiser, e a conversão é
acelerada ou freada para manter o buffer do dispositivo no nível que
ele pediu: os relógios do console, da tela e da placa de som nunca batem
exatamente, e assim o som não falha nem se atrasa em relação à imagem. A
diferença dos relógios pede poucos décimos de por cento; até 2% (um terço
de semitom) só por um ou dois segundos, para encher o buffer de novo depois
de uma travada. Ao
sair, o emulador informa quantos quadros atrasaram, quantas vezes o som
faltou, o nível do buffer e a correção aplicada. O som sai na taxa do
dispositivo de saída (consultada no servidor), para não ser convertido duas
vezes, e passa por um filtro que tira o nível contínuo, como o capacitor da
saída de áudio do console. `--latency MS` (20 a 250, padrão 60) troca a
latência pedida: mais é mais seguro numa máquina ocupada. Quando um quadro
usa mais de dois terços do seu tempo, a espera até o próximo é feita
acordada, para o processador não baixar o clock e atrasar o quadro pesado
seguinte; uma sequência de quadros leves volta a dormir.
A imagem vai para a tela pelo Vulkan, ampliada na GPU e sincronizada com a
tela; a primeira linha do log diz qual placa ficou com ela. Sem Vulkan na
máquina, ou com `SATON_VIDEO=x11`, o caminho antigo pelo protocolo X11 assume.
As linhas da imagem são desenhadas em uma thread própria, com resultado
idêntico ao do desenho em linha; `--no-threads` desliga isso.

O código dos dois SH-2 é traduzido para x86-64 em blocos, com o mesmo
resultado do interpretador instrução a instrução; `--no-jit` volta a
interpretar tudo.

As duas CPUs se revezam em fatias de 64 ciclos. `--cpu-slice 0` faz a segunda
acompanhar a principal a cada instrução, como no console, e é mais lento;
com a mesma fatia a execução é sempre a mesma.

Teclas: setas no direcional, Enter no Start, Z X C em A B C, A S D em X Y Z,
Q W em L R, Esc para sair.

Controles: todo controle ligado comanda o controle 1, junto com o teclado. A
disposição segue a do Saturn, com A B C embaixo e X Y Z em cima:

| Controle | Saturn |
|---|---|
| Botões da esquerda, de baixo e da direita | A, B, C |
| Ombro esquerdo, botão de cima, ombro direito | X, Y, Z |
| Gatilhos esquerdo e direito | L, R |
| Start (Options) | Start |
| Direcional ou analógico esquerdo | Direcional |
| Select + Start seguros por 1 segundo | Sai do jogo (como o Esc) |

Um pedido do sistema para encerrar (SIGTERM, SIGINT ou SIGHUP, como o
"Sair do jogo" do menu do Steam) também fecha o emulador em ordem, gravando
a memória de backup; um segundo sinal encerra na hora.

`--fullscreen` faz o mesmo ocupando a tela inteira; a imagem mantém a proporção
4:3. `--autoplay` aperta botões sozinho (A e C alternados, Start de tempos em
tempos e quando a imagem para), junto com o teclado, e `--stall-exit N` encerra
quando a imagem fica N segundos sem mudar. Os dois juntos servem para ver até
onde um jogo chega sem ninguém no controle. Funcionam também sem janela, o
que permite reproduzir um travamento sempre no mesmo quadro.

### Modo de controle

Com `--control DIR` o emulador fica à espera de comandos em `DIR/saton.sock`
e só avança quando recebe um pedido; outro programa (um script de teste, por
exemplo) o conduz pelo jogo. `saton --send DIR COMANDO...` manda os comandos
como um pedido e mostra a resposta:

```
saton --bios BIOS --disc JOGO.chd --window --control /tmp/sat &
saton --send /tmp/sat "speed max" "step 600" "press start" "step 120" "shot"
```

| Comando | Faz |
|---|---|
| `step N` | roda N quadros com os botões seguros |
| `hold BOTÕES` | botões seguros dali em diante (`a+start`, `none`) |
| `press BOTÕES [N]` | segura por N quadros (6) e solta |
| `shot [ARQUIVO]` | o último quadro em PNG (`DIR/screen.png`) |
| `peek ENDEREÇO N` | N bytes da memória, em hexadecimal |
| `poke ENDEREÇO VALOR [TAMANHO]` | escreve na memória (1, 2 ou 4 bytes) |
| `save [ARQUIVO]` | grava a máquina inteira (`DIR/state`) |
| `load [ARQUIVO]` | volta a um estado gravado |
| `speed real` ou `speed max` | ritmo do console ou o mais rápido possível |
| `status` | nada; a resposta sempre traz o estado |
| `quit` | encerra o emulador |

A resposta é um objeto JSON com o quadro, os PCs das CPUs, contagens de
interrupções e de instruções ilegais, o estado do CD, quantos quadros a imagem
está parada e o que os comandos imprimiram. Um vigia confere cada quadro:
instrução ilegal num dos SH-2, a CPU principal executando fora da memória
ou passando 10 segundos sem atender interrupção interrompem o pedido na hora,
gravam `DIR/anomaly.png` e `DIR/anomaly.state` e voltam com `"anomaly"` preenchido (e `--send`
sai com código 2). Com janela, o ritmo padrão é o do console, para quem
estiver assistindo; sem janela, ou com `speed max`, os quadros correm o mais
rápido possível e o som fica mudo. Uma instrução ilegal no 68000 de som
só entra como nota em `"out"`: os jogos reiniciam essa CPU num programa
provisório enquanto carregam o de verdade, e ela pode passar por dados até
o reinício seguinte.

Um estado gravado vale para o mesmo disco e para builds em que a estrutura
da máquina não mudou de tamanho; mudanças só no código são aceitas, o que
permite corrigir um problema, recompilar e voltar ao ponto em que ele
apareceu com `--state ARQUIVO`. Rodar de novo a partir de um estado, com os
mesmos comandos, dá exatamente o mesmo resultado. O estado inclui a memória
de backup: carregar um estado antigo também volta os saves do jogo daquele
momento.

### Varredura de uma biblioteca

`tools/sweep.sh` passa por todas as imagens de disco de uma pasta no modo de
controle, sem janela: cada jogo roda alguns minutos de console com Start e A
apertados de tempos em tempos, com uma imagem a cada 30 segundos.

```
tools/sweep.sh --bios BIOS --out SAIDA [--minutes 3] [--jobs N] [--match TEXTO]
               [--list ARQUIVO] PASTA
```

`--list` roda só os discos listados na primeira coluna do arquivo, no mesmo
formato do `summary.tsv`.

`SAIDA/summary.tsv` traz uma linha por disco com o resultado (`ok`,
`anomaly`, `hang` quando nenhum quadro termina por um minuto, `crash`,
`black`, `frozen` ou `needs`, quando o jogo exige hardware que o emulador
não tem, como o cartucho de ROM que veio com ele), o quadro alcançado e o detalhe da anomalia; cada jogo
tem sua pasta em `SAIDA/games` com as imagens, a última resposta e, nas
anomalias, o estado gravado. Com o ImageMagick instalado saem também folhas
de contato (`sheet-NNN.png`) com a última imagem de cada jogo.

### Linha de base contra regressões

`tests/baseline.tsv` guarda o resultado de cada disco da biblioteca na
última varredura completa aceita, com o commit de onde ela saiu.
`tools/regress.sh` roda de novo só os discos que estavam `ok` e acusa os que
deixaram de estar; cada um passa uma segunda vez antes de contar como
regressão, para separar mudança real de resultado instável. Sai com
código 1 quando há regressão.

```
tools/regress.sh --bios BIOS [--jobs N] [--all] [--update] PASTA
```

`--all` roda a biblioteca inteira e mostra também o que melhorou;
`--all --update` grava o resultado como nova linha de base, depois de uma
mudança conferida e aceita. Sem `tests/baseline.tsv`, `--all --update` cria
a primeira.

Sem `--region`, o código de área vem do próprio disco: América do Norte
quando o disco aceita, senão Japão, senão a primeira região que ele lista.

O slot de cartucho vem com o cartucho de RAM expandida de 4 MB, que muitos
jogos de luta da Capcom e da SNK exigem; `--cart none` deixa o slot vazio.

O núcleo tem perfis internos por jogo (`src/core/gamedb.c`), identificados
pelo número de produto e pela versão no cabeçalho do disco: o cartucho que
o jogo pede e o hardware que ele exige e o emulador não tem. Não são
configurações de quem joga; `--cart` continua valendo acima do perfil.

## Steam Deck

```
tools/deck/install.sh --bios bios.bin
tools/deck/install.sh --bios bios.bin --library usuario@pc:/pasta/dos/jogos
```

O script gera o binário do Deck (`make deck`) e o instala por SSH em `~/saton`
do usuário do Deck (`--deck USUARIO@HOST`, padrão `deck@steamdeck.local`; a
chave deste computador precisa estar no Deck). O comando para abrir um disco em
tela cheia é `~/saton/saton.sh DISCO`, o que se põe num atalho do Steam ou como
emulador de Saturn num front end como o ES-DE. Segurar Select e Start por um
segundo sai do jogo. Argumentos depois do disco vão para o Saton: com `--aspect fill`
a imagem estica até ocupar a tela de 16:10 inteira, em vez de 4:3 com faixas.

Com `--library`, os jogos ficam em outro computador e são lidos pela rede, só
leitura, por SSHFS: a pasta é montada em `~/saton/library` sempre que o usuário
do Deck entra, e um CHD é lido aos poucos, conforme o jogo pede, sem ser copiado.
O Deck ganha uma chave só para isso, e o script mostra a linha a pôr no
`~/.ssh/authorized_keys` do outro computador, presa a ler arquivos por SFTP (o
caminho do `sftp-server` muda conforme a distribuição). Para jogar fora de casa,
o `--proxy` passa a conexão por um túnel, por exemplo `--proxy "tailscale nc %h %p"`
com o Tailscale nas duas pontas.

## Estrutura

O núcleo não fala com o sistema operacional. Tudo o que depende de plataforma
(arquivos, relógio, log, threads, memória executável, vídeo, controle e som)
passa pela HAL, e cada
plataforma tem a sua implementação em `src/platform/NOME`. O `make test`
confere isso: o núcleo só pode depender da HAL e de funções de memória, texto
e formatação da libc.

```
src/core/types.h        tipos e leitura/escrita big-endian
src/core/sh2.c          CPU SH-2 e periféricos internos
src/core/sh2_x64.h      tradutor de blocos do SH-2 para x86-64 (parte de sh2.c)
src/core/sh2_dasm.c     disassembler
src/core/saturn.c       mapa de memória e ligação das duas CPUs
src/core/smpc.c         SMPC
src/core/scu.c          SCU
src/core/vdp1.c         VDP1
src/core/vdp2.c         registradores e temporização do VDP2
src/core/vdp2_render.c  renderização do VDP2
src/core/m68k.c         CPU 68000
src/core/scsp.c         SCSP e ligação do 68000 à RAM de som
src/core/cdblock.c      CD block
src/core/disc.c         imagens de disco (CHD, CUE/BIN, ISO)
src/core/chd.c          leitor de CHD
src/core/inflate.c      descompressor deflate
src/core/lzma.c         descompressor LZMA
src/core/flac.c         decodificador FLAC
src/hal/hal.h           interface entre o núcleo, o front end e a plataforma
src/platform/linux/sys.c    arquivos, relógio e log
src/platform/linux/x11.c    janela e teclado pelo protocolo X11
src/platform/linux/gamepad.c controles pelos dispositivos de evento do kernel
src/platform/linux/vulkan.c imagem na tela pelo Vulkan, na janela aberta pelo x11.c
src/platform/linux/pulse.c  saída de som pelo protocolo do PulseAudio
src/front/sound.c       conversão de taxa e controle do buffer de som, iguais em toda plataforma
src/main.c              linha de comando
tests/                  testes do núcleo e da saída de som
```

## Próximos passos

1. Restante do VDP2 (rotação, janelas, o que falta do color calculation) e do VDP1 (modos de rotação do framebuffer).
2. Backup RAM persistente em arquivo.

## Licença e créditos

Saton é distribuído sob a licença BSD de 3 cláusulas (arquivo `LICENSE`).
Qualquer uso, cópia ou redistribuição, em código-fonte ou em binário, com ou sem
modificações, é obrigado a manter o aviso de copyright e dar crédito ao autor
original, dacolera. O nome do autor não pode ser usado para promover projetos
derivados sem autorização por escrito.
