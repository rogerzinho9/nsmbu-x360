# nsmbu-x360

Camada de Xbox 360 para o [nsmbu-recomp](https://github.com/nsmbu-recomp/nsmbu-recomp): o recompilador e o runtime vêm de lá, e aqui fica só o que é
do console. O alvo é um 360 com RGH ou JTAG.

**Estado:** num Xbox 360 o jogo roda título, menus, mapa e fases com som: cerca de 58 fps nas fases e 55 no mapa
(medianas da última partida no console). Nela o castelo do primeiro mundo abriu todas as vezes, mas o mapa parou por até
2,7 segundos e um quadro se perdeu por falta de memória. As correções passaram nos testes do PC, e a do mapa também
no X360 Mobile; nenhuma rodou ainda num console.

| | |
|---|---|
| ![Tela de título](docs/capturas/titulo.jpg) | ![Primeira fase](docs/capturas/fase.jpg) |
| ![Mapa do primeiro mundo](docs/capturas/mapa.jpg) | ![Navios do Bowser no castelo da Peach](docs/capturas/castelo.jpg) |
| ![Boom Boom na torre](docs/capturas/torre.jpg) | ![Castelo do primeiro mundo, com o deserto ao fundo](docs/capturas/mundos.jpg) |
| ![Mario pula sobre um Goomba](docs/capturas/jogo-goomba.jpg) | ![Mario pega moedas no ar](docs/capturas/jogo-moedas.jpg) |
| ![Mario diante de um Koopa, com uma moeda estrela ao alto](docs/capturas/jogo-koopa.jpg) | ![Mario corre na ponte sobre as plantas piranha](docs/capturas/jogo-ponte.jpg) |
| ![Mario salta para os canos verdes](docs/capturas/jogo-canos.jpg) | ![Mario na neve, diante de uma estrela gigante](docs/capturas/jogo-neve.jpg) |

Capturas feitas no X360 Mobile. Os textos em português do Brasil são uma tradução à parte, que não vem neste repositório.

O idioma é o do console, se o disco tiver: o europeu tem inglês, francês, alemão, italiano, espanhol, holandês, russo e o
português de Portugal, o único que a Nintendo fez. Os outros idiomas ficam em inglês.

Este projeto não contém código nem dados do jogo. Use a sua própria cópia. O `nsmbu_game.xex` contém o código
recompilado dela e o `shaders.bin`, os shaders dela, portanto não os distribua.

## O disco com New Super Luigi U

O disco que junta os dois jogos também serve, e é o recomendado: um botão verde no menu troca de New Super Mario Bros. U para
New Super Luigi U e volta, cada um com os seus três saves. `tools/decompile.py` reconhece esse disco pelo nome do arquivo e
usa pastas à parte, terminadas em `-nslu`; `NSLU=1 ./build.sh nsmbu_game` compila esse jogo em `build-nslu`.

Num console, esse disco já rodou os menus, o mapa e algumas fases dos dois jogos. No X360 Mobile, uma área de cada fase principal dos nove mundos, nos dois
jogos, abriu sem objetos nem texturas faltando; nem todas as áreas secundárias e fases secretas foram vistas. Os Desafios e a
Corrida Turbo rodam; a Batalha de Moedas pede dois controles e não foi jogada.

Os Vídeos Extras desse disco não tocam: são arquivos H.264, e não há decodificador aqui. A lista abre, e escolher um vídeo
volta a ela. A pasta `Common/mp4`, de vários gigabytes, não precisa ir para o console.

## Controles

Como no port de New Super Mario Bros. Wii para o Xbox 360:

| Botão | Na fase | No mapa e nos menus |
|---|---|---|
| A | pular | confirmar |
| B | bolha (vários jogadores) | voltar; no mapa, abre os itens |
| X | correr, bola de fogo | o mesmo que B |
| Y | correr, bola de fogo | |
| LB | girar | no mapa, "Ver Mapa": a visão de cima |
| RB | girar | |
| LT, RT, analógico direito | inclinar | |
| Start | pausar | menu; no "Ver Mapa", zoom |
| Back | | no "Ver Mapa", zoom |

Só o controle do 360 é usado: o jogo não pergunta mais se é com Wii Remote ou GamePad, nem espera pelo aviso sobre eles na
abertura. Os ícones do controle dentro do jogo ficam nos arquivos do jogo, que não vêm neste repositório.

## Agradecimentos

Ao [port de New Super Mario Bros. Wii para o Xbox 360](https://github.com/Matherzinho/NSMBW---Xbox-360-Port), de
Matherzinho (GPL-3.0). Ele foi a referência para tirar deste jogo o que era do Wii U, a escolha de controle, os avisos e os
ícones do Wii Remote e do GamePad, e para pôr no lugar os botões e os desenhos do controle do 360. A vibração
também segue a dele.

## Painel de depuração

Começa desligado. Apertar os dois analógicos juntos (LS+RS) mostra no canto da tela os quadros por segundo, os milissegundos
por quadro e estatísticas do renderer e da memória; apertar de novo deixa só o FPS, e mais uma vez desliga. A cada 5 segundos os mesmos números vão para o
`default.log`, ao lado do `.xex`.

O tempo do quadro se divide em `render` (CPU montando os comandos), `GPU/tela` (espera pela GPU e pela TV) e `espera o jogo`
(o renderer parado até a lógica do jogo mandar mais). O maior dos três é o gargalo. As duas linhas seguintes dividem o
`render` em etapas; `espera GPU` e `disco` já estão contados dentro delas.

## O que é preciso ao lado

As pastas ficam uma ao lado da outra: `nsmbu-recomp` (clonada do endereço acima, na revisão `f6d85dab`) e
esta. O xsdk e o xsdk-gcc, usados para compilar para o 360, não vêm aqui; veja "Compilar". `tools/stage.py` cita trechos do
nsmbu-recomp, que é MPL 2.0.

## Decompilar o jogo

Ponha as chaves em `../nsmbu-recomp/game/keys.txt`:

```
common = <chave comum do Wii U, 32 dígitos hexadecimais>
0005000010101e00 = <chave do disco europeu>
```

Depois rode `tools/decompile.py`. Ele extrai o `.wux`, traduz `red-pro2.rpx` para C em `../nsmbu-recomp/build/gen` e lista
seções, funções e dependências em `../nsmbu-recomp/build/analysis`. Leva cerca de 3 minutos e ocupa 2 GB.

## Compilar

```
./build.sh              # build/nsmbu.xex
./build.sh gamecode     # o código do jogo
./build.sh cafe         # a camada de compatibilidade (Cafe OS, GX2, áudio, controle, texturas)
./build.sh nsmbu_game   # build/nsmbu_game.xex: o jogo ligado à camada
```

O script usa `~/Ports/tools/xsdk` e `~/Ports/tools/xsdk-gcc`. Para outros caminhos, defina `XSDK_ROOT` e `XSDK_GCC`.

## Otimizar os shaders

`tools/make_shader_pack.py PASTA_DO_JOGO shaders.bin` compila e otimiza no PC os shaders da sua cópia. Ponha o
`shaders.bin` ao lado do `.xex`. Sem ele o jogo também abre: cada shader é compilado na hora, sem otimização.

Quando falta uma variante, o log do jogo ganha uma linha `shader variant`. Rode de novo com o log no fim do comando para
incluí-la.

## Reduzir os recursos

`tools/shrink_assets.py PASTA/content SAIDA/content` faz versões menores dos arquivos do jogo. Copie a saída por cima da
pasta `content` que vai para o console; a cópia original não muda. **O mapa-múndi precisa deste passo:** ele grava em
`Common/course_select/worlds.gpu` os modelos e texturas dos nove mundos, 125 MB que o jogo passa a ler aos poucos, e ao
lado `worlds.gpu.sum`, com que o jogo confere o que leu. O
resto é o código-fonte dos shaders, que o jogo carrega e não usa.

## Testar

| Onde | Como | O que cobre |
|---|---|---|
| PC | `tools/run_selftest.py` | semântica da CPU em `include/ppc.h` |
| PC | `tools/run_texture_test.sh` | conversão das texturas do Wii U |
| PC | `tests/host/latte_shader_test.py` | shaders traduzidos dão o mesmo resultado que os originais |
| PC | `tests/host/post_recomp_test.py PASTA` | funções divididas iguais às originais; PASTA é a saída do `recomp.py` antes do `post_recomp.py` |
| PC | `tests/host/lean_calls_test.py PASTA` | funções com chamadas baratas iguais às originais; PASTA é a de `code_*.c` |
| PC | `tests/host/sound_stream_test.cpp ARQUIVO.bfsar` | os sons lidos do disco são iguais aos do arquivo; compile como diz o começo do teste |
| PC | `tests/host/guest_memory_test.c` | o que é escrito em páginas que só ganham memória ao ser tocadas não se perde |
| PC | `tests/host/streamed_data_test.cpp ARQUIVO` | o que o cache do mapa devolve é o que está no arquivo; ARQUIVO é criado pelo teste |
| PC | `tests/host/vertex_stream_test.cpp` | os vértices guardados continuam lá até a GPU os ler, sem encher a memória |
| PC | `tests/host/file_reads_test.cpp PASTA` | o que foi lido adiantado é o que está no arquivo; os arquivos são criados em PASTA |
| PC | `tests/host/content_index_test.cpp PASTA` | o índice das pastas responde o mesmo que o disco |
| PC | `tests/host/text_run_test.cpp` | medir um texto por palavras dá o mesmo que byte a byte |
| PC | `tests/host/rumble_hold_test.cpp` | a vibração liga, continua e para quando o jogo pede |
| PC | `tests/host/yaz0_test.c` | o descompactador nativo faz o mesmo que o do jogo, onde quer que o arquivo seja cortado |
| PC | `tests/host/shader_pack_test.cpp LISTA PACOTE` | o pacote de shaders dá o mesmo que traduzir cada um na hora; compile como diz o começo do teste |
| PC | `tests/host/dxt5_test.cpp` | o erro da compressão das fontes é pequeno |
| PC | `tools/check_upstream.sh` | quais arquivos do runtime já compilam para o 360 |
| Console | copie `build/nsmbu.xex` e abra pelo Aurora | endereços de memória, CPU e vídeo |

No console, tela **verde** significa que tudo passou e **vermelha** que algo falhou. Back encerra. O resultado de cada
teste fica em `nsmbu.log`, ao lado do `.xex`.

### No X360 Mobile (Android)

1. Copie para `Android/media/emu.x360mobile.com/nsmbu/` o `nsmbu_game.xex`, renomeado para `default.xex`, e a pasta
   `game` com `code`, `content` e `meta`. Nesse lugar o app lê os arquivos direto, sem a cópia temporária de 1,8 GB.
2. Crie ao lado um `dbgprint.txt` não vazio: o log do jogo aparece no `adb logcat`, em linhas com `(DbgPrint)`.
3. No app, adicione a pasta e, em Opções de jogo, mude `enable_early_precompilation` para `false`. Com ela ligada, o app
   traduz as 84 mil funções na abertura, e o Android o encerra por falta de memória.

O app se apresenta como um console em inglês. Um `language.txt` ao lado do `.xex` com o número do idioma (`9` é português)
vale no lugar dele.

4. No mesmo lugar, mude `submit_on_primary_buffer_end` para `false`. Com ele ligado, um desenho some por um quadro em cerca de
   um a cada sete: o relógio da fase pisca em preto, por exemplo.

Antes de mover ou apagar a pasta, remova o jogo da lista do app: com a pasta ausente, o app fecha ao abrir.

## Pastas

```
include/x360_memory_map.h     endereços e orçamento de memória
src/main.c                    estágio 0
src/guest_memory.c            reserva a memória do jogo
src/world_cache.c             carrega cada mundo quando o mapa o pede
src/selftest.c                testes da CPU
src/render/                   API no estilo D3D9 sobre a GPU do xsdk, desenhos, shaders e texturas do GX2
src/platform/                 áudio e controle
tools/decompile.py            do .wux ao C
tools/post_recomp.py          ajusta o C gerado; o decompile.py já o chama
tools/memory_patches.py       reduz as reservas de memória do jogo; o decompile.py já o chama
tools/lean_calls.py           barateia as chamadas do C gerado; o CMake já o chama
tools/tail_branches.py        ajusta os saltos do .xex para o Xenia; a compilação já o chama
tools/make_shader_pack.py     otimiza os shaders
tools/shrink_assets.py        reduz os arquivos do jogo e separa os dados do mapa
tools/msbt.py                 lê e grava os textos do jogo (.msbt)
tools/stage.py                copia o runtime para build/stage e troca o que é de PC
tools/                        análise do executável e testes que rodam no PC
docs/ARQUITETURA.md           decisões técnicas e riscos
docs/ROADMAP.md               estágios e critério de conclusão de cada um
```
