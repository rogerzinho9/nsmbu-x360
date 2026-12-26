# Roadmap

Cada estágio só termina quando o critério dele passa.

## 0. Base no console (falta rodar no console)

- [x] Compila e gera `nsmbu.xex`
- [x] Testes da CPU passam no emulador do PC
- [x] Tela verde no X360 Mobile, sem `FAIL`
- [ ] Tela verde no console e `nsmbu.log` sem `FAIL`

Se a reserva de memória falhar, é preciso rever o mapa antes de seguir.

## 1. Código do jogo e medição de memória (PC)

- [x] Extrair o disco e gerar `build/gen` (`tools/decompile.py`)
- [ ] Rodar a versão de PC
- [x] Medir o pico da MEM2 no título, na abertura (276 MB) e no mapa (289 MB)
- [ ] Medir uma fase de cada mundo
- [x] `./build.sh gamecode` e medir o tamanho do código (43,8 MB)

**Critério:** o orçamento de `x360_memory_map.h` fecha com números medidos. Se não fechar, reduzir texturas e arquivos
carregados vem antes de qualquer outro estágio.

## 2. Boot sem vídeo

- [x] `./build.sh cafe` compila o Cafe OS e o GX2 do runtime
- [x] Ligar `cafe` e `gamecode` num `.xex` com o `main` do jogo (`./build.sh nsmbu_game`)
- [x] Constantes de `core/runtime.h` (`kMem2End`, `kMem1`, `kFgBucket`, `kRuntime*`) vindas de `x360_memory_map.h`
- [ ] Três núcleos do jogo em três hardware threads do 360, com a mesma regra de um thread por núcleo
- [x] zlib, arquivos em `game:\` e saves
- [x] Renderer nulo, que descarta os desenhos
- [x] O log mostra quadros sendo entregues no X360 Mobile

**Critério:** o jogo chega ao loop principal e o log mostra quadros sendo entregues. Medir ms por quadro.

## 3. Vídeo

- [x] Backend de `render::Backend` (`gfx/renderer.h`) sobre a GPU do xsdk
- [x] Texturas 2D: converter do tiling do Latte para o do Xenos
- [x] Texturas que não são 2D e o formato 0x823
- [x] Fetch shaders em microcódigo, que os modelos 3D trazem
- [x] Mapa-múndi desenhado
- [x] Folhagem e arcos pretos. O pixel shader com teste de alfa saía com a cor em zero: `write_outputs`, de
      `latte_shader.cpp`, gravava a cor antes do teste e o tradutor a esquecia depois dele. O pacote precisa ser refeito a
      cada mudança no tradutor
- [ ] Quadrados que somem por um quadro em janelas de menu no X360 Mobile
- [x] Shaders traduzidos, com pacote otimizado no PC
- [x] Resolves só do que é lido depois; a cena cabe na eDRAM em 1024x576

**Critério:** a tela de título aparece correta, comparada com a versão de PC.

## 4. Jogável

- [ ] Controle: XInput para VPAD e KPAD, até quatro jogadores
- [ ] Áudio: saída do `hle/ax.cpp` em `xsdk_audio_*` (48 kHz, 6 canais)
- [ ] Funções do GamePad: toque e inclinação no analógico direito

**Critério:** a fase 1-1 do começo ao fim, com som.

## 5. Desempenho

- [x] Título e abertura perto de 30 fps no X360 Mobile
- [ ] Mapa: no X360 Mobile, 62 a 65 ms por quadro no melhor caso; eram 105. O limite agora é a CPU do renderer
- [x] Abrir no console (2026-12-26): título, menus e abertura. A queda no boot era a MEM1 só reservada, sem memória; o
      emulador deixa passar, o console não
- [x] Com memória livre, no console: 60 fps no título e 38 a 39 na abertura; o mapa ainda não foi visto lá
- [ ] Caber na memória do console. Ele caiu ao carregar o mapa, com 0 MB livres, e cada quadro sem memória levava 80 a 200 ms.
      Causas: ao criar as camadas de blocos o jogo zera todas, o que dava memória a 44,5 MB nunca usados
      (`guest_heap_zero` agora pula); texturas e vértices da tela anterior só eram soltos quando algo era desenhado; e uma
      textura sem memória nunca era refeita. O livre que o emulador mostra não conta a MEM2, então só o console confirma.
      O runtime e o foreground bucket (16 MB) usam 1,5 MB, e telas sem uso são soltas: o mapa deve deixar uns 15 MB livres
- [ ] `lfs`/`stfs` em endereço desalinhado também só para no console. `src/fault_log.c` conserta na hora e registra
      `put right`; se aparecer no log, corrigir na origem
- [ ] Medir no console e atacar o maior custo primeiro
- [ ] Um crash visto em 2 de 2 aberturas de uma compilação descartada, logo depois de ler o save (`f_029B3C5C`, leitura
      em 0x874: lista nula). Não voltou a aparecer, mas a causa não foi achada
- [ ] Avaliar a saída do recompilador em assembly (ARQUITETURA.md)
