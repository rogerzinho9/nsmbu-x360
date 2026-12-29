# Arquitetura

```
RPX do jogo ──recomp.py (PC)──> C ──xsdk-gcc──> libgamecode.a ─┐
nsmbu-recomp/runtime (HLE do Cafe OS e do GX2) ────────────────┼──> nsmbu.xex
nsmbu-x360 (memória, threads, vídeo, áudio, controle) ─────────┘
shaders do jogo ──make_shader_pack.py (PC)──> microcódigo Xenos otimizado ──> shaders.bin ao lado do .xex
```

## Decisões

**A memória do jogo usa os próprios endereços.** Wii U e 360 são PowerPC big-endian. Com a base em 0, um load do jogo
vira um `lwz`, sem soma nem troca de bytes. Para isso, o heap do newlib tem limite de 31 MB (`xsdk_sbrk_max_bytes`);
sem o limite, ele reservaria a faixa da MEM2. O `.text` do jogo fica só reservado, sem ocupar memória: o código usa os
endereços dele, mas nunca lê o conteúdo.

**MEM1 e foreground bucket mudam de lugar.** No Wii U ficam em `0xF4000000` e `0xE0000000`. No 360 essas faixas são
visões da memória física. Os novos endereços estão em `x360_memory_map.h`.

**Tudo abaixo de `0x30000000`.** O X360 Mobile recusa reservas a partir dali (`0xC000000D`). Não se sabe se o console
também recusa.

**Dois ajustes existem só por causa do Xenia.** Ele traduz cada função inteira num buffer de tamanho fixo. Quando uma
função termina saltando para outra mais à frente, ele junta as duas e estoura o buffer. `tools/tail_branches.py` passa
esses saltos por trampolins, no `.xex` já ligado. `tools/post_recomp.py` também divide as funções com mais de 800 linhas
de C. O console roda o código com ou sem isso.

**O `post_recomp.py` também corrige um erro do recompilador.** Em 125 funções, a entrada por tabela de saltos pulava a
carga dos registradores.

**Um `float` vai da memória ao registrador com `lfs`, sem passar por inteiro.** O GCC 15.3 para `-mcpu=cell` compila
errado parte das conversões de `uint32_t` para `float` por `memcpy`: grava 4 bytes e lê 8, e o número vira outro. As
matrizes de câmera saíam zeradas e nada aparecia na tela. O `stage.py` troca essas funções do `ppc.h` por `lfs` e `stfs`,
as mesmas instruções do Wii U, e o `post_recomp.py` faz o mesmo no código do jogo. Evite esse `memcpy` em código novo.

**Os saves ficam num pacote de conteúdo.** `game:\` pode ser só leitura, então `src/platform/save_x360.cpp` abre o pacote
`nsmbu` como a unidade `save:`.

**Os objetos `thread_local` são destruídos antes da memória deles.** `src/platform/thread_exit_order.cpp` garante essa
ordem; sem ele, uma thread que terminava podia derrubar o jogo.

**Chamar uma função do jogo ficou barato.** O `recomp.py` começa cada uma das 81 mil funções perguntando se uma thread mais
importante quer o núcleo. Isso era um quarto do código, e dava uma pilha a funções de três instruções. O
`tools/lean_calls.py` faz uma cópia do C gerado, em `build/lean`, que é a compilada: quem não chama ninguém não pergunta, um
laço que só chama funções assim pergunta a cada volta, e as funções de até 20 instruções são escritas dentro de quem as chama.
Os argumentos (r1, r3 a r8) e o resultado vão em registradores, e r1 e r14 a r31 só são relidos depois de uma chamada quando não
se prova que a função os devolve como estavam. O que é gravado na memória e lido logo em seguida para a CPU do console por uns 40
ciclos. `tests/host/lean_calls_test.py` compara as duas versões, função por função, com entradas sorteadas. O tamanho poupado paga o `-O2`.
Chamadas por endereço passam por `src/dispatch_recent.cpp`, uma tabela de 8 KB na frente da de 2 MB do runtime.

**Um comando gráfico não pega travas do sistema.** São uns dez mil por quadro. Cada um passava por um `std::call_once`, que nesta
biblioteca de C++ trava sempre, por uma `thread_local`, que é uma chamada ao kernel, e por um mutex. O `stage.py` põe no lugar
uma variável e uma trava de poucas instruções (`ShortLock`). Evite `call_once` e `thread_local` onde se passa muitas vezes.

**O jogo reserva menos memória.** `tools/memory_patches.py` muda constantes do código para encolher reservas pensadas para
o Wii U, como o cache do mapa (180 para 64 MB).

**O mapa e o som ficam fora da MEM2.** Os dois heaps são criados no boot e nunca saem, e o que eles deixam da MEM2 é onde as
fases são montadas: sem isso, a 1-1 não tinha endereços livres e o jogo fechava ao entrar nela. `guest_memory.c`
(`guest_heap_low`) põe o cache do mapa logo abaixo da MEM2 e os sons em 0x40000000, a faixa de páginas de 64 KB.

**Os sons são lidos do disco enquanto tocam.** No menu, o jogo carrega o arquivo de som inteiro, 228 MB, e o que não cabe fica
mudo. Aqui ele recebe os endereços, sem memória por trás, e só o que ele mesmo lê: os índices e o começo de cada som, uns
8 MB. O mixer pega as amostras do arquivo por um cache de 3 MB (`src/platform/sound_stream.cpp`). Um som que ainda não chegou
espera, sem ruído. Se o console recusar a faixa em 0x40000000, sobram 78 MB de endereços e parte das músicas não toca; o log
avisa.

**Uma página só tem memória enquanto um heap a usa.** Os 496 MB de endereços da MEM2 são só reservados. `guest_memory.c`
dá memória a uma página quando um heap entrega o bloco e a retoma quando falta. Os 288 MB são uma meta: acima deles o jogo
continua, e o log avisa.

**O disco com New Super Luigi U.** O executável é outro: as mesmas funções ficam em outros endereços, e `memory_patches.py`
acha cada uma pela distância (`NSLU_SHIFTS`). O bss tem 4 MB a mais, quase todos dos dois arrays do player de vídeo, que só
ganham memória se alguém os tocar (`X360_STATIC_IDLE_BEGIN`). Como não há decodificador H.264, a cena de vídeo é dada por
terminada (`NSLU_OWN_HOOKS`); antes, ela esperava para sempre numa tela preta.

**O driver de som é feito por uma thread só.** O jogo cria esse objeto quando alguém o pede pela primeira vez, e o marca como
pronto antes de terminar. No Wii U a ordem das threads escondia isso; aqui, em cerca de uma abertura a cada 25, uma segunda
thread usava listas ainda vazias e o jogo fechava. `sound_driver.cpp` faz as outras esperarem.

**Texturas pequenas dividem páginas.** O kernel dá no mínimo 64 KB por alocação, e o mapa tem mais de 350 texturas de uns 3 KB:
sozinhas, ocupavam 22 MB. `gpu_pool.cpp` divide cada página em blocos de 4 KB, o alinhamento que a GPU pede.

**Sem memória, a imagem para.** O jogo descompacta uma fase inteira, até 61 MB, com o mapa ainda na tela, e cada quadro do
mapa tomava de volta o que o renderer tinha soltado. Quando a espera por espaço passa de 100 ms, a última imagem fica na
tela, nada é desenhado e o renderer solta tudo o que pode refazer (`guest_memory_picture_held`), até a próxima cena
ou até o jogo passar 1 s pedindo menos de 1 MB.

**No console, um bloco grande só ganha memória onde é tocado.** O jogo zera ou nem usa boa parte do que pede. A falha do
primeiro acesso chega a `src/fault_log.c`, e `guest_memory_touch` dá memória a até 64 KB em volta. O kernel não falha assim,
ele devolve erro: antes de passar memória do jogo a ele, chame `guest_heap_commit`. O X360 Mobile não tem esse gancho, e nele
os blocos ganham memória inteiros; `tests/host/guest_memory_test.c` testa isso no PC, com falhas de verdade.

**Uma textura em camadas ocupa pelo menos 4.** É o que o Xenos reserva para uma 3D. As fontes de ícones, de uma camada, viram
DXT5 ao carregar (`dxt5.cpp`), e da fonte do texto só ficam as folhas com letras ocidentais (`latte_kept_slices`).

**Uma textura não fica duas vezes na memória.** Depois de alguns quadros de uso, a cópia do jogo de uma textura comprimida
devolve a memória e só a da GPU fica (`texture_cache.cpp`, `guest_memory_take`).
Se uma alocação falha, isso é feito na hora. O primeiro quadro de uma cena é o de maior aperto: por isso os alvos da cena
anterior saem antes de os novos serem feitos (`targets_get`), 6 MB entre o mapa e uma fase.

**Os mundos do mapa são lidos do disco.** O mapa mantém os nove mundos carregados, 130 MB. `shrink_assets.py` separa os dados
da GPU, que são 95% deles, em `worlds.gpu`. Os endereços de 0x30000000 a 0x40000000 são nomes para os bytes desse arquivo
(`streamed_data.cpp`). Uma thread lê todos, na ordem: o que um desenho espera, o que a última visita ao mapa usou primeiro
(a leitura começa quando a cena do mapa é criada), a geometria do mundo atual, a dos outros já vistos. Depois da abertura, um
desenho cujos dados ainda não chegaram fica para um quadro seguinte, em vez de parar a imagem. Nenhum quadro espera o disco,
por mais que a vista ande: passeando pelos outros mundos, um que esperava por tudo parava a imagem por até 2 s.
O que o mapa usa primeiro fica em `worlds.gpu.first`, ao lado do arquivo, para a primeira visita depois de ligar o jogo. Pode
ser apagado: o jogo o refaz.
Enquanto o mapa carrega, o renderizador não tem quase nada a fazer. `map_textures_step` usa esse tempo para fazer as texturas
com que a última visita começou, que antes paravam o primeiro quadro por mais de um segundo.
O disco escreve num bloco à parte (`g_landing`), copiado depois. A cópia de um bloco pede à memória linhas à frente, já do
bloco seguinte, e uma pedida enquanto o disco o escrevia podia ficar no cache da CPU com o que havia antes. Depois de cada
leitura o cache desse trecho é limpo, e cada bloco é conferido com a soma de `worlds.gpu.sum`, que `shrink_assets.py` faz:
um bloco errado é lido de novo e vai para o log. Sem esse arquivo, nada é conferido.

**Uma cópia abandonada ainda é desenhada.** Para juntar os vértices espalhados, partes da memória deles são abandonadas, e o
que ainda está na tela é copiado de novo. No mapa isso vem do disco: até chegar, vale a cópia antiga (`kept_still`,
`draw_leaving`). Antes, a peça sumia da tela. `tests/host/vertex_stream_test.cpp` testa isso.

**A chave dos vértices guardados** (`vertex_streams_make`) leva o primeiro vértice e a quantidade numa palavra só. Misturados
um depois do outro, 250 vértices a partir do 62 e 246 a partir do 50 tinham a mesma chave, e uma peça do mapa era desenhada
com os vértices de outra. Vértices do arquivo não têm conteúdo para comparar: só a chave os separa.

**Páginas mudam de dono com o cache limpo.** A CPU escreve na memória da GPU sem passar pelo cache. Antes de uma página da
MEM2 ser devolvida, `x360_flush_cache` escreve o que o cache ainda tinha dela, para não cair por cima do que vier depois.

**O controle é lido a cada 8 ms, fora do passo do jogo** (`input_x360.cpp`). Um toque mais curto que um quadro lento fica
guardado até o próximo passo.

**A vibração segue o port do New Super Mario Bros. Wii** (`rumble_hold.h`). O jogo liga e desliga o motor do Wii Remote a cada
quadro ou dois, e os motores do 360, mais pesados, não chegam a girar em 16 ms. Cada "liga" os mantém girando por 150 ms, com a
força que aquele port usa. Eles param quando o jogo sai ou fecha com erro.

**A cena é desenhada em 1024x576**, para caber na eDRAM de uma vez, e os blocos comuns a todas as fases em 1024x256. O desfoque do fundo, o FXAA e a
imagem do GamePad não são feitos.

**O que não mudou custa pouco para conferir.** Quando o jogo avisa que toda a memória pode ter mudado, cada textura em uso é
comparada por 16 palavras uma vez por quadro, e inteira a cada 8 (`written` em `texture_cache.cpp`). As texturas são
desembaralhadas por blocos de 8x8 (`copy_tiled`), e os números dos vértices, convertidos por tabelas (`quick_attribute`).

**As constantes vão direto para os comandos da GPU, e só as que ela não tem.** O mapa manda umas 26 mil por quadro. Uma única
passada em VMX (`copy_quads`) lê do bloco do jogo, troca os bytes e grava no pacote; os shaders que fazem conta com inteiros, 90%
do total, convertem 4 valores por vez. `g_held` guarda de que endereço veio cada grupo de 4: se é o mesmo do desenho anterior, não
é mandado, o que corta quase metade. Isso é esquecido a cada quadro, passagem ou espera, e por endereço no `GX2Invalidate`.
Os estados de desenho também só são refeitos quando os registradores deles mudam (`latte_state_key`).

**Os shaders não são relidos sem motivo.** O jogo avisa umas seis vezes por quadro que toda a memória pode ter mudado. O microcódigo
usado é conferido então por amostra, no máximo uma vez por quadro, e inteiro a cada 16. A tabela dos últimos usados tem 4 vagas por
lugar, pois o mesmo microcódigo é usado com vários números de ossos. A linha `[panel] partes` do log mostra o tempo de cada parte.

**Os mapas de luz são refeitos em rodízio.** São cerca de 50 texturas de 48x48, uma passagem cada. As que não mudam são
aproveitadas; com a câmera girando, cada uma é refeita a cada 4 quadros (`light_can_wait`).

**`GX2CopySurface` também copia de memória para memória.** O jogo monta na CPU as duas tabelas que geram os mapas de luz e pede
essa cópia uma vez, ao abrir. Sem ela, a cena perde a luz direta e fica azulada.

**O runtime é copiado, não alterado.** `tools/stage.py` copia o runtime e o Cemu para `build/stage` e troca ali o que é de
PC: anula os byteswaps, refaz o `mfcr` e muda a memória e as threads. Se um arquivo novo trocar bytes por conta própria, o
script para. O `nsmbu-recomp` continua atualizável por `git pull`.

**C primeiro, assembly depois.** O recompilador já gera C, o que basta para o primeiro boot. Espresso e Xenon têm quase
o mesmo conjunto de instruções, então traduzir direto para assembly reduziria tamanho e custo. As instruções
paired-single são a exceção. Só vale fazer isso se as medições do estágio 2 pedirem.

**Shaders: Latte → SPIR-V → Xenos.** `src/render/latte_shader.cpp` gera o SPIR-V e o xsc, o microcódigo. O mesmo código
roda no PC, para o `shaders.bin`, e no 360, para o que faltar nele. Otimizar corta mais da metade do tamanho numa
amostra, mas é lento demais para fazer durante o jogo.

**Um shader por número de ossos.** O Xenos tem 64 registradores por shader, e 199 vertex shaders do jogo passavam disso.
Todos desviam conforme o número de ossos, que é constante no desenho. Com uma versão para cada valor, cabem e ficam com
cerca de um terço do tamanho.

**Campos de bits saem da CPU.** O Xenos não tem ALU inteira e um float guarda 24 bits. Quando um shader extrai bits de uma
constante, o tradutor registra o campo (`LatteShader::bit_fields`) e `latte_draw.cpp` envia o valor pronto.

**Alvos que começam com o que está na memória.** O conjunto de blocos comum a todas as fases (2048x512) é carregado pela CPU
no endereço de um alvo, e a GPU desenha por cima só os blocos que se mexem. Por isso o primeiro desenho num alvo parte do que
a memória do jogo tem lá (`draw_memory`, em `render_targets.cpp`). Pelo mesmo motivo, quando a CPU escreve no lugar de um
alvo, a imagem dele é esquecida (`look_at_memory`): na fase seguinte pode haver uma textura ali.

**Vários alvos no mesmo endereço.** O jogo reusa a MEM1 dentro do quadro: o mesmo endereço é cor de 1280x720, depois de
640x360, depois profundidade. `render_targets.cpp` guarda uma textura para cada uso; a primeira da lista é a atual.

**Cada envio de comandos fecha a página de uploads.** O X360 Mobile perde o que a CPU escreve numa página que a GPU já leu.
Quando o xsdk envia comandos, `gpu_upload_take` passa à página seguinte (`PAGE_BYTES`).

**No X360 Mobile, uma passagem só para a tela.** Quando um desenho sem teste de profundidade vem antes de um com teste, ele
troca de passagem sem esperar a anterior, e botões e textos somem por um quadro. Por isso, só nele, os desenhos sem teste ganham
um em que sempre passam (`latte_draw.cpp`). Ele também fecha a passagem quando o xsdk envia comandos no meio dela, e o último
desenho some; nenhuma cópia a mais da tela resolve isso, e cada uma custa 2 FPS. O que resolve é a opção
`submit_on_primary_buffer_end` do app em `false`: numa fase, os quadros com o relógio preto foram de 15% a nenhum.

**Só o controle.** O jogo não pergunta mais se é com Wii Remote ou GamePad: `memory_patches.py` deixa o estado dessa tela
passar direto com a primeira opção, e o "voltar" da tela seguinte pula por cima dela.

**O que é desenhado uma vez só é guardado.** No fim do quadro, a imagem de um buffer sai da eDRAM só se o quadro seguinte
costuma lê-la. Mas um buffer que não foi desenhado no quadro anterior não é dos que se refazem sempre: a última imagem do mapa,
que aparece dentro do círculo ao entrar na fase, é desenhada uma vez. Esse sempre sai para a textura (`targets_present`).

**O que toma a imagem de volta fica de fora.** O fundo desfocado das fases não é feito, pois tiraria a imagem da eDRAM várias
vezes. Quem desenharia a partir dele também sai (`draws_blur`): no deserto, o ar tremendo pintava o céu de preto. Nas
fases com lava, a mesma memória guarda depois o relevo dos objetos, e o do quadro anterior passava pelo desfoque: o fundo saía
todo azul. Por isso, `targets_forget` esvazia essa imagem onde o desfoque seria feito.

**Na fase, o jogo não espera a GPU acabar.** `GX2DrawDone` volta logo quando só falta mostrar o quadro, e a espera passa para o
quadro seguinte. Assim a CPU do jogo e a da GPU trabalham juntas. Nos menus continua como no Wii U, e no mapa também: lá
a lógica escreve por cima de vértices que ainda serão lidos, e a sobreposição só rendia 0,6 FPS.

**Ler e descompactar ao mesmo tempo.** Um arquivo Yaz0 grande volta para o jogo depois dos primeiros 64 KB; o resto é lido por
outra thread enquanto `yaz0.c` descompacta, e ele espera quando alcança a leitura (`file_reads_ready`).

**As pastas do disco ficam na memória.** O jogo pergunta por milhares de arquivos ao abrir o mapa, muitos inexistentes.
`content_index.cpp` responde sem ir ao disco.

**Laços do código recompilado que medem textos** andam uma palavra por vez, não um byte: `add_text_runs`, em
`tools/memory_patches.py`, troca os 655 que têm essa forma por `src/text_run.c`.

**Traduções previstas no `shaders.bin`.** Os shaders que mudam com o número de ossos são traduzidos uma vez só para saber disso.
O gerador faz essa tradução para os tamanhos de bloco que o jogo usa; o que ainda faltar aparece no log, para a próxima vez.

Para examinar um quadro, compile com `X360_TRACE_FRAME=480`: um quadro a cada 480 vai inteiro para o log, desenho por desenho.

## Riscos, do maior para o menor

1. **Memória.** O Wii U dá 1 GB ao jogo. O 360 deixa 480 MB para tudo, inclusive o executável, e o mapa reserva 288 MB
   para a MEM2. Medido no emulador: 276 MB na abertura e 289 MB no mapa. Pelas medidas do resto, cabem uns 336 MB num
   console, mas isso é conta, não teste. As fases ainda não foram medidas. `-DX360_MEASURE_MEMORY=ON` tira a meta de
   288 MB; **isso só serve para o emulador**.
2. **Shaders.** São 2.676 diferentes. Dois pixel shaders conhecidos (1413 e 1419 do teste) dão resultado errado em
   operações inteiras bit a bit.
3. **Tamanho do executável.** São 81.493 funções na versão europeia original (`eu_v0`). O `.xex` tem 48 MB,
   dentro do orçamento de 64 MB. A tabela de despacho ocupa cerca de 10,7 MB e pode ser compactada.
4. **eDRAM de 10 MB.** Alvos grandes ou múltiplos precisam de tiling, e cada leitura de um alvo exige um resolve.
5. **CPU.** O Xenon executa em ordem e sofre com o C gerado, que guarda registradores do jogo na memória entre chamadas.

## Cuidado com a ordem dos bytes

Compilar não basta. O código em `runtime/src` e `vendor/cemu` foi escrito para host little-endian. Procure por
`__builtin_bswap*`, `_swapEndian*`, `betype.h` e por `memcpy` entre memória do jogo e structs do host. O `ppc.h` daqui
resolve apenas os acessos feitos por `ld*` e `st*`.
