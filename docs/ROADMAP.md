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
- [x] Blocos fixos que faltavam nas fases (a ponte do começo da 1-2): o alvo onde o jogo os guarda começava vazio
- [x] Nuvens com o topo cortado: todo shader recebia o tamanho da primeira textura no lugar do tamanho da que pedia
- [ ] Quadrados que somem por um quadro em janelas de menu no X360 Mobile
- [x] Shaders traduzidos, com pacote otimizado no PC
- [x] Resolves só do que é lido depois; a cena cabe na eDRAM em 1024x576

**Critério:** a tela de título aparece correta, comparada com a versão de PC.

## 4. Jogável

- [ ] Controle: XInput para VPAD e KPAD, até quatro jogadores
- [x] Áudio no X360 Mobile, em estéreo: título, menus, abertura e 1-1 com som, lido do disco. No console também (2026-12-26)
- [x] Entrar numa fase no console: a 1-1, pelo mapa (2026-12-26), a 50 a 60 fps com quedas a 12, e uns minutos depois caiu
      sem memória livre
- [ ] Funções do GamePad: toque e inclinação no analógico direito

**Critério:** a fase 1-1 do começo ao fim, com som.

## 5. Desempenho

- [x] Título e abertura perto de 30 fps no X360 Mobile
- [ ] Mapa: no X360 Mobile, 62 a 65 ms por quadro no melhor caso; eram 105. O limite agora é a CPU do renderer
- [x] Abrir no console (2026-12-26): título, menus e abertura. A queda no boot era a MEM1 só reservada, sem memória; o
      emulador deixa passar, o console não
- [x] Com memória livre, no console: 60 fps no título e 28 a 60 na abertura, uns 75 µs de `render` por desenho
- [x] Mapa desenhado no console (2026-12-26), a 6 fps no melhor momento e a 1 depois, sem memória livre
- [ ] Caber na memória do console. O mapa zerou a memória livre e caiu: um buffer de 1280x720 não pôde ser refeito, e o lugar
      dele na MEM1 foi lido como textura. O que ocupava memória sem necessidade: 64 KB para cada uma de 354 texturas pequenas;
      o SPIR-V de cada shader já compilado (7 MB; `vetor = {}` não devolve a memória); e os blocos lidos do arquivo do mapa,
      que ficavam no maior tamanho já visto. Agora também: o que não cabe não é relido a cada quadro, texturas do mapa de
      1024 ou mais usam metade do tamanho, e os 26 shaders que o console compilava na hora entraram no pacote
- [x] Mapa com Mario andando, no console (2026-12-26): de 3 a 13 fps para 27 a 45, com o cache de 16 MB do arquivo. Mas os
      vértices guardados iam a 31 MB, e até 5.592 desenhos em 120 quadros ficavam de fora
- [ ] Conferir no console: cada instância guardava uma cópia do modelo inteiro, e o que era animado e desenhado 3 vezes no
      quadro ganhava uma cópia nova a cada quadro. No X360 Mobile a mesma cena foi de 48 MB para 4 ou 5. O que não couber
      agora é copiado para o quadro em vez de sumir, e uma textura que falhou na primeira leitura é tentada de novo
- [x] O log parava o jogo uns 100 ms a cada 120 quadros; agora outra thread o grava. No console
      (2026-12-26) o pior quadro das fases caiu de uns 100 ms para 17 a 20
- [ ] Conferir no console: na segunda visita ao mapa as cópias de vértices tomavam 30 MB para uns 8 usados, pois uma parte de
      1 MB só voltava quando nada dela era lido; sem lugar, tudo era copiado a cada quadro (9 a 18 fps). Agora as partes
      pouco lidas são desocupadas (`give_up_sparse`)
- [ ] Conferir no console os carregamentos: a newlib lia os arquivos de 1 em 1 KB, e o descompactador do jogo ia byte a byte
      pela memória. Agora cada leitura vai inteira, a próxima é feita enquanto a anterior é descompactada
      (`src/platform/file_reads.cpp`), e o descompactador é nativo (`src/yaz0.c`). O log diz o tempo de cada arquivo
- [x] Conferir no console a fase com a memória nova (2026-12-26: 50 a 60 fps, 19 a 38 MB livres): blocos de 64 KB ou mais só ganham memória no primeiro acesso (na 1-1,
      25 MB nunca são tocados), a fonte do texto fica sem as folhas japonesas (10 MB), as de ícones viram DXT5 (6 MB cada) e
      a tabela de funções é um hash (9 MB). O emulador não falha no primeiro acesso, então essa parte só roda no console
- [ ] `lfs`/`stfs` em endereço desalinhado também só para no console. `src/fault_log.c` conserta na hora e registra
      `put right`; se aparecer no log, corrigir na origem
- [ ] Medir no console e atacar o maior custo primeiro
- [ ] Um crash visto em 2 de 2 aberturas de uma compilação descartada, logo depois de ler o save (`f_029B3C5C`, leitura
      em 0x874: lista nula). Não voltou a aparecer, mas a causa não foi achada
- [ ] Avaliar a saída do recompilador em assembly (ARQUITETURA.md)
