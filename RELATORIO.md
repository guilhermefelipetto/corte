# Corte: relatório

## 2026-12-11, sessão 11: versão Linux (Ubuntu 24.04) + GitHub

- **Código separado em comum + plataforma.** `src/` é igual nos dois sistemas (editor, timeline, motor,
  exportação, testes). `src/win/` é o que já existia (Direct3D 11, Media Foundation, NVENC, XAudio2),
  sem mudar comportamento: selftest 65/65 e mesmos números. `src/sdl/` é o Linux: OpenGL 3.3, FFmpeg
  (decodifica por CUDA / VA-API / software; exporta com h264_nvenc, senão x264) e SDL2 pra janela e som.
  `src/posix/`: arquivos, diálogos (zenity/kdialog) e fonte (FreeType).
- A versão Linux também compila no Windows (`build_gl.bat`) só pra teste: passou **64/64** no selftest
  (o teste "GPU direto pro encoder" só existe no Windows), 4 rodadas seguidas, usando decodificação CUDA.
  Também passa com decodificação só por software, que é o que o GitHub usa.
- Dois engasgos achados e corrigidos na versão Linux: fechar o encoder NVENC (25-150 ms) e fechar um
  decodificador CUDA (40-100 ms) agora acontecem em segundo plano.
- Os efeitos `.hlsl` funcionam nos dois: no Linux são traduzidos pra GLSL (escreva `float3(0, 0, 0)`, não `0`).
- **GitHub:** github.com/guilhermefelipetto/corte (MIT). O Actions compila Windows e Ubuntu 24.04 a cada
  push, roda o selftest no Ubuntu (sem GPU: limites de tempo só informativos) e gera `corte-windows-x64.zip`
  e `Corte-x86_64.AppImage`. Uma tag `v*` publica uma release com os dois.

## 2026-11-08, sessão 10: dia a dia + desempenho

### Dia a dia
- **Salvamento automático.** A cada 20 s, se tiver mudança não salva, o projeto é gravado em
  `%LOCALAPPDATA%\Corte\autosave\`. Se o Corte fechar normal, o arquivo é apagado. Se travar ou a luz cair,
  da próxima vez que abrir ele pergunta "Recuperar o projeto?" (com data/hora e nome). O projeto recuperado
  continua "não salvo" até você dar Ctrl+S. Com duas janelas do Corte abertas, uma não mexe no da outra.
- **J / K / L.** L toca pra frente; L de novo acelera (2x, 4x, 8x). J faz o mesmo de trás pra frente. K pausa.
  Espaço continua tocando em 1x. Fora do 1x não tem som, e a prévia mostra o que já está pronto (igual o
  scrub), pra nunca travar. A velocidade aparece do lado do play ("<< 2x").
- **Marcadores (M).** M marca (ou desmarca) o ponto da agulha: bandeirinha laranja na régua + linha fina
  nas trilhas. As setas cima/baixo também pulam pros marcadores, a agulha e os clipes grudam neles, e o
  menu do botão direito tem "Adicionar/Remover marcador". Salvos no projeto.
- **Congelar frame.** Botão "Congelar frame" no inspetor ou no menu do clipe: divide no playhead, insere
  2 s daquele frame parado e empurra o resto da trilha. Puxe a borda direita do congelado pra mudar a duração.
  Sem som.
- **Inverter (tocar ao contrário).** Botão "Inverter" no inspetor/menu. Imagem e som de trás pra frente.
  Pra não pesar, ele decodifica blocos de 24 frames pra frente e mostra de trás pra frente, já preparando o
  bloco seguinte em segundo plano: em 1080p60 o pior frame ficou em 0,5 ms (antes dessa otimização: 126 ms
  a cada 24 frames). Usa ~150 MB de memória de vídeo em 1080p só enquanto um clipe invertido está tocando,
  e libera 15 s depois.

### Desempenho
- **Play de 4K: medido, não precisou mexer.** Clipe 4K60 de 20 s, 2 passadas: 0,2 ms (H.264) e 0,4 ms (HEVC)
  por frame em média, nenhum frame atrasado na segunda passada. A RTX 3090 decodifica 4K com folga; uma
  thread extra só aumentaria o consumo.
- **Proxy.** Pra vídeos acima de 1440p (configurável no painel Projeto: Desligado / > 1440p / Todos), o
  Corte faz em segundo plano uma cópia leve em 540p com keyframe a cada 0,25 s. A prévia usa a cópia; o
  export **sempre usa o original**. Fica em `%LOCALAPPDATA%\Corte\proxies` (o mesmo arquivo nunca é refeito;
  proxies sem uso há 30 dias são apagados ao abrir). Aparece "proxy NN%" / "proxy pronto" na lista de mídia.

  | 4K HEVC | sem proxy | com proxy |
  |---|---|---|
  | clique na régua até o frame exato | 268 ms (pior 490) | **10 ms** (pior 17) |
  | soltar depois de arrastar | 354 ms | **4 ms** |
  | custo | - | 5 s pra fazer (20 s de vídeo), 7 MB |

  Seus clipes de 1440p ficam de fora no modo padrão (já são rápidos); dá pra ligar "Todos".
- **Efeitos em shader.** Pasta `effects\` do lado do `corte.exe`: cada `.hlsl` vira um botão no inspetor
  do clipe ("Efeito"), com slider de intensidade. Vêm 3: **nitidez**, **vinheta**, **aberração cromática**.
  O arquivo `nitidez.hlsl` explica como escrever um (uma função `effect(cor, posição)`). Editou e salvou,
  o Corte recarrega em 1 s; se tiver erro, aparece em vermelho no inspetor. Clipe sem efeito não paga nada.
  Exporta junto.

Export conferido: 1440p a 271 fps (mesmo de antes). Selftest 65/65. Ainda não testado ao vivo.

## 2026-11-08, sessão 9: áudio sai da RAM

Antes, o áudio de cada arquivo importado era decodificado inteiro pra RAM (~23 MB por minuto, e durante a
importação o dobro). Agora ele vai pra um **arquivo temporário em 16 bits** que o Corte enxerga como se fosse
memória: o Windows só carrega o trecho que está tocando/exportando e devolve a RAM quando precisa. O arquivo
fica na pasta Temp (`corte_audio_*.pcm`) e é apagado sozinho quando o Corte fecha (até se ele travar).
O áudio esticado da velocidade (manter o tom) usa o mesmo esquema.

Medido com 1 hora de áudio (`corte.exe --bench <arquivo> <pasta> audio`):

| | antes | agora |
|---|---|---|
| RAM do Corte depois de importar | ~1.320 MB (pico ~2.600 MB importando) | **+7 MB** (60 -> 67 MB; pico 71 MB) |
| Disco temporário | 0 | 659 MB (apagado ao fechar) |
| Tempo pra decodificar 1 h | - | 8,2 s, em segundo plano |
| Mixar 100 ms num ponto aleatório | - | 0,02 ms (pior 0,18 ms) |
| 10 min em 0,5x mantendo o tom | - | esticado em 5,2 s, RAM sem mudar |

16 bits é a mesma qualidade do áudio dos vídeos (o AAC exportado também sai em 16 bits). Selftest 55/55.

## 2026-11-08, sessão 8: M2 (velocidade, transição, separar áudio, filmstrip)

Tudo aparece no inspetor (clique no clipe) e no menu do botão direito em cima do clipe.

- **Velocidade do clipe, de 0,25x a 4x.** No inspetor tem botões 0.25x / 0.5x / 1x / 2x / 4x e um ajuste
  fino (duplo clique volta pra 1x); no menu do botão direito tem a mesma fileira. O clipe estica ou encolhe
  na timeline e mostra um selo laranja "0.5x". Se crescer por cima do clipe vizinho, apaga a parte coberta
  (igual a soltar um clipe em cima de outro); Ctrl+Z desfaz.
  - **Áudio:** por padrão **mantém o tom** (slow motion sem a voz grossa). O áudio é esticado em segundo
    plano (2 s de áudio em ~16 ms). O botão "Manter tom do áudio: não" deixa o som acompanhar a velocidade
    (fica grave no lento, fino no rápido).
  - Vídeo em câmera lenta repete frames (0,5x de um vídeo 60 fps = cada frame aparece 2 vezes). Com clipe
    gravado em 120 fps, o 0,5x fica liso num projeto de 60 fps.
- **Transição (crossfade).** Entre dois clipes encostados na mesma trilha. Slider "Transição" no inspetor
  do clipe da direita (até 2 s), ou no menu "Transição com o anterior (0,5 s)". A transição fica centrada no
  corte: metade antes, metade depois, sem mudar a duração do vídeo. Imagem e som se misturam juntos. Se um
  dos clipes não tiver sobra de gravação além do corte, ele segura o último (ou o primeiro) frame e o som
  daquele lado some antes. Aparece um "X" laranja em cima do corte na timeline.
- **Separar áudio do vídeo.** O botão "Separar áudio do vídeo" (inspetor ou menu) cria um clipe só de áudio
  (verde, "· áudio") numa trilha livre, de preferência abaixo; se não houver, cria uma trilha. Depois disso
  dá pra mover, cortar ou apagar o som e a imagem independentes (ex.: trocar a música, apagar o som do jogo).
- **Miniaturas ao longo do clipe (filmstrip).** Os clipes de vídeo na timeline mostram uma tira de frames,
  1 a cada 0,5 s (no máximo ~150 por arquivo). É feita em segundo plano (um vídeo de 6 s em ~0,5 s) sem
  travar a janela. Com áudio, a tira fica em cima e a onda sonora embaixo.
- O inspetor agora **rola com a roda do mouse** (ficou comprido com as opções novas).
- Projetos salvos guardam velocidade, tom, transição e áudio separado. Projetos antigos abrem normal.

Selftest 55/55, com testes novos:
- velocidade cai no frame certo (0,5x em 0,5 s mostra o frame 15; 2x em 0,25 s mostra o 30);
- tom: um som de 220 Hz em 0,5x continua 220 Hz, e sem manter o tom vira 108 Hz;
- crossfade de vídeo mistura na proporção certa (no meio: 29,5 de 29,5 esperado);
- crossfade de áudio entre dois sons diferentes funciona, e entre pedaços do mesmo som não muda nada;
- separar o áudio deixa imagem e som idênticos;
- o projeto salvo guarda tudo;
- o filmstrip não trava a UI (pior 1,5 ms).

Print: `tests\out\ui_m2.png`. Ainda não testado ao vivo na janela.

## 2026-11-07, sessão 7: botão direito na timeline → exportar frame

Botão direito em qualquer lugar da timeline (trilhas ou régua) abre um menu no lugar do mouse:
- **Clipe** (só aparece se clicou em cima de um clipe, que fica selecionado): Dividir no playhead (S),
  Excluir (Del), Excluir e fechar o buraco (Shift+Del).
- **Frame** (mostra o timecode do playhead): **Exportar frame (PNG/JPG)...** abre o "Salvar como" com nome
  sugerido tipo `corte - frame 00-04-02.png`. Escolhe PNG (sem perda) ou JPG (qualidade 95) no tipo do arquivo.
  O frame sai no tamanho do projeto (ex.: 1920x1080), com tudo composto (trilhas, efeitos), e é o frame
  exato: renderiza de novo de forma síncrona, não pega a prévia aproximada que o scrub mostra.

O frame exportado é o do **playhead** (a agulha laranja), não o ponto onde você clicou; o cabeçalho
"Frame" mostra qual é. Fecha com Esc, clique fora (esse clique só fecha, não mexe na timeline) ou
escolhendo um item. Botão direito em outro lugar reabre ali.

Selftest 46/46: o menu abre no clipe, fecha com clique fora/Esc/item, e o PNG e o JPG exportados
têm 1920x1080 e o mesmo brilho médio do preview (127,2 vs 127,2). Print: `tests\out\ui_menu.png`.
Ainda não testado na janela ao vivo (o diálogo de salvar só aparece lá).

## 2026-11-07, sessão 6: playhead gruda nos cortes

Ao arrastar a agulha laranja na régua, ela **gruda** quando passa a menos de 8 pixels de:
- um corte;
- o começo ou o fim de qualquer clipe (em qualquer trilha);
- o começo ou o fim da timeline.

Se você continua arrastando, ela solta. Ela não trava no lugar.
- Quando está grudada, a agulha fica mais grossa, pra você sentir o "clique".
- Os 8 pixels valem em qualquer zoom: com zoom alto ela gruda só bem perto, com zoom baixo de mais longe.
- Segue o botão **Encaixe** (tecla N). Segurando **Alt**, arrasta solto.
- As setas Cima/Baixo continuam pulando de corte em corte.

Selftest: **44/44**. O teste novo confere que, num corte em 4,000 s:
- a 5 px a agulha gruda em 4,000;
- a 20 px fica solta em 4,117;
- com Alt fica solta em 4,033.

## 2026-11-07, sessão 5: tamanho estimado antes de exportar

No painel **Projeto → Exportação** agora aparece **"Tamanho estimado: ~X MB"**.
- **Como funciona:** com qualidade constante o tamanho depende do conteúdo, então não dá pra calcular por conta. O Corte codifica 8 amostras de 1 s espalhadas pela timeline, com o mesmo encoder e as mesmas configurações do export, e projeta pro vídeo inteiro (+ áudio de 192 kbps).
- **Quando recalcula:** sozinho, ~0,4 s depois de você mexer na timeline, na resolução ou no fps. Enquanto isso mostra "calculando...". Leva de 1 a 4 s, sem travar a janela: o encoder é criado numa thread separada e os saltos entre amostras usam a busca em segundo plano do preview.
- **Quando não roda:** durante o play e durante o export. Cada uma tem sua própria engine, então o preview não perde posição.

Medido com `corte.exe --bench <video> <pasta> export` (estimativa contra o arquivo exportado de verdade):

| Clipe | Estimado | Real | Erro |
|---|---|---|---|
| Valorant DM 21/09 (2min28, 1680x1050) | 257,2 MB | 263,9 MB | -3% |
| KovaaK's Floatswitch (1min12, 1080p) | 7,3 MB | 7,2 MB | +2% |
| Valorant placar 07/11 (21 s) | 3,8 MB | 3,8 MB | -2% |
| Teste sintético 1440p60 (90 s) | 341,3 MB | 339,8 MB | 0% |

- A janela segura no máximo 12–27 ms num frame enquanto calcula (1 ou 2 frames perdidos, uma vez).
- Selftest: **43/43**. Os 3 testes novos conferem:
  - a estimativa não trava a janela;
  - o painel mostra o valor;
  - o valor fica a menos de 25% do arquivo real (deu 9,86 contra 9,79 MB).

## 2026-11-07, sessão 4: HEVC? Não. Qualidade constante? Sim.

**HEVC não compensa no NVENC da 3090.** Medi com VMAF em trechos de 20 s dos seus clipes:
- No gameplay de Valorant (DM de 21/09), na qualidade alta, o HEVC saiu do mesmo tamanho ou até 6% maior.
- Ele só ganha de 5 a 10% quando você aceita perder qualidade.
- Ainda tem o problema de compatibilidade (navegador, celular antigo).

**O desperdício era o bitrate fixo.** O export agora usa **qualidade constante** (nível 80): cada cena recebe só os bits de que precisa.

| Trecho de 20 s | Antes (bitrate fixo) | Agora (qualidade 80) |
|---|---|---|
| Valorant DM, 1680x1050 | 17,1 Mbps, VMAF 98,2 | **15,5 Mbps**, VMAF 98,0 (9% menor, mesma qualidade) |
| KovaaK's Floatswitch, 1080p | 9,3 Mbps, VMAF 99,7 | **0,77 Mbps**, VMAF 99,2 (**12x menor**) |
| Ruído em tela cheia (pior caso) | 20,5 Mbps | 44,7 Mbps (sem o limitador seriam 322) |

**Limitador:** no modo qualidade o encoder ignora o teto de bitrate. Então o próprio Corte faz esse papel:
- A cada meio segundo ele mede quanto está saindo.
- Se passar de 1,5x o bitrate antigo, ele abaixa a qualidade na hora.
- Quando a cena acalma, a qualidade volta.
- Na prática: cena com muita chuva, granulação ou partícula não estoura o arquivo.

**Detalhes:**
- Se o encoder de algum PC não tiver modo qualidade, o export volta sozinho pro bitrate fixo. Pra comparar com o antigo: `CORTE_CBR=1`.
- O log do export agora mostra quantos Mbps o arquivo final ficou com e se a qualidade precisou baixar.
- Custo: em clipes leves o export ficou ~13% mais lento (1080p: 538 → 465 fps). Em 1440p a diferença é de 3% (274 → 267 fps).
- Selftest: **40/40**.
- Investiguei uma suspeita de frame trocado no export. Era erro da minha ferramenta de comparação, não do Corte: conferi pelo contador de frames do padrão de teste.

## 2026-11-07, sessão 3: export mais rápido (feito enquanto você dormia)

**Onde ia o tempo:** medi cada etapa do export num clipe de 90 s em 1440p60.
- Ler o vídeo e montar o frame: quase nada (0,07 ms por frame).
- Trazer o frame da GPU pra RAM: 1,4 ms.
- Copiar o frame na RAM: 0,8 ms.
- Esperar o encoder NVENC: 2,2 ms. Ele estava recebendo os frames pela RAM e tendo que mandar de volta pra GPU.
- Teto do hardware, medido com o ffmpeg mandando direto GPU→NVENC no mesmo clipe: 202 fps no preset padrão, 281 fps no mais rápido.

**O que mudei:**
1. **O frame não passa mais pela RAM.** A conversão pra NV12 grava direto numa textura que o encoder lê na própria GPU.
   - São até 16 texturas em rodízio. Cada uma só é reaproveitada quando o encoder solta a anterior.
   - O vídeo sai idêntico ao do método antigo (mesmo tamanho de arquivo, mesmo PSNR contra o original).
   - Se algum PC não aceitar esse modo, o export volta sozinho pro caminho antigo pela RAM. Tem teste pra esse caminho reserva também.
2. **Preset mais rápido do encoder.** Mais 6% de velocidade por 0,01 dB de PSNR, uma diferença invisível.
   - Detalhe que descobri: esse ajuste só funciona passado na hora de configurar o encoder. Depois disso ele aceita o valor mas ignora.

| | Antes | Agora |
|---|---|---|
| Export 1440p60, 90 s | 215 fps (25,1 s) | **274 fps (19,7 s)**, +27% |
| Export 1080p60 (selftest) | 346 fps | **552 fps**, +60% |
| Finalizar depois do 100% | 600 ms | 64 ms |
| Pico de memória | 1,3 GB | 520 MB |
| Qualidade (PSNR vs original) | 34,807 dB | 34,799 dB |

Em 1440p o limite agora é o próprio chip NVENC: o ffmpeg fazendo o mesmo trabalho só GPU chega a 281 fps no preset mais rápido.
Selftest: **40/40**. Os testes novos conferem:
- que o export vai direto da GPU;
- que o caminho reserva pela RAM ainda gera o frame certo.

Pra comparar com o método antigo: rodar com a variável de ambiente `CORTE_SYSMEM=1`.
Pra medir só o export: `corte.exe --bench <video> <pasta> export`.

## 2026-11-07, sessão 2: barra do playhead e travada no fim do export

Feedback do primeiro teste real: o export saiu 71 MB (o CapCut faria ~80 MB), mas tinha dois problemas.

**1. A barra laranja (playhead) era lenta, com "input lag".**
- Causa: cada movimento do mouse decodificava o frame na mesma thread da janela. Um seek precisa decodificar
  desde o último keyframe; em 1440p com keyframe a cada 4 s, isso levava 165 ms por frame em média e até 650 ms.
  Enquanto isso a janela não desenhava, e a linha ficava pra trás do mouse.
- Correção: com o vídeo pausado, o seek roda numa thread separada. A janela continua desenhando a cada refresh
  e mostra o frame mais próximo que já chegou; o frame exato aparece assim que fica pronto. Se o mouse
  continua andando, a mesma thread só muda de alvo e não recomeça do zero.
- Também: a fila do swap chain caiu de 3 frames (padrão do Windows) pra 1, então a tela responde no refresh seguinte.

**2. No 100% do export a janela ficava "Não respondendo".**
- Causa: o export mandava os frames sem esperar o encoder. Os frames ficavam crus na RAM (**12,4 GB** num vídeo
  de 90 s em 1440p60), a barra chegava a 100% antes da hora e o `Finalize` travava a janela enquanto
  codificava tudo que estava na fila.
- Correção: agora o export espera o encoder, então a barra mostra o progresso real e a memória fica estável.
  A finalização (fechar o MP4) roda em segundo plano, e a janela mostra "finalizando o arquivo…".

**Medido** com `corte.exe --bench tests\bench\long1440.mp4 tests\bench\out` (clipe de 90 s, 1440p60, NVENC, keyframe a cada 4 s):

| | Antes | Agora |
|---|---|---|
| Frame da janela enquanto arrasta o playhead | 165 ms média, 647 ms pior | **0,05 ms** média |
| Clique na régua: janela congelada | até 614 ms | 0,4 ms (o frame exato chega ~350 ms depois) |
| Pico de memória no export | 12,4 GB | 1,3 GB |
| Espera depois do 100% | 9,8 s com a janela travada | 0,6 s com a janela viva |
| Velocidade do export | 219 fps | 213 fps |

Selftest: **38/38**. Os 2 testes novos conferem:
- o scrub nunca segura a janela mais que 15 ms e termina no frame exato, inclusive depois de um arrasto;
- o export nunca segura a janela mais que 250 ms.

O `--bench` serve pra medir qualquer clipe: `corte.exe --bench <video> <pasta>` gera um `bench.log`.

## 2026-11-07, sessão 1: M1 pronto

**O que é:** editor de vídeo nativo em C++ (Win32 + Direct3D 11 + Media Foundation + XAudio2).
Nenhuma dependência baixada. O executável tem **564 KB**. São ~3.900 linhas em `src\`.

### Como usar
- Abrir: `corte.exe` (pode arrastar arquivos em cima do .exe ou da janela)
- Recompilar: `build.bat`
- Teste automático (não abre janela): `tests\make_media.bat` uma vez, depois
  `corte.exe --selftest tests\media tests\out` (log em `tests\out\selftest.log`)

### O que já funciona
- Importar vídeo (mp4/mov/mkv/avi/wmv), áudio (mp3/wav/m4a/flac) e imagem (png/jpg/...)
  pelo botão, Ctrl+I ou arrastando pra janela
- O 1º vídeo importado define o formato do projeto (ex.: 1920x1080 @ 60)
- Timeline com 4 trilhas (até 8): arrastar da mídia pra trilha, mover, aparar as bordas,
  dividir (S), excluir (Del), excluir fechando o buraco (Shift+Del), encaixe magnético (N),
  zoom (Ctrl+roda, +/-), ajustar zoom (F), ocultar vídeo (V) / mutar (A) por trilha
- Clipe solto em cima de outro **sobrescreve** a parte coberta (como no Premiere)
- Preview com play/pause (Espaço), frame a frame (setas), 1 s (Shift+setas),
  pular entre cortes (Cima/Baixo), scrub clicando na régua
- Áudio no play, com mix de todas as trilhas e waveform desenhada nos clipes
- Inspetor do clipe: opacidade, escala, posição X/Y, brilho, contraste, saturação,
  volume, fade in/out (duplo clique no slider volta ao padrão)
- Projeto: 1080p / 1440p / 4K / 720p / **Vertical 1080x1920** (Shorts/TikTok) / Quadrado; 24/30/60/120 fps
- Desfazer/refazer (Ctrl+Z / Ctrl+Y), salvar/abrir projeto `.corte` (Ctrl+S / Ctrl+O)
- **Exportar MP4** (Ctrl+E): H.264 por hardware (NVENC) + AAC 192k, com barra de progresso

### Números medidos (RTX 3090)
| Teste | Resultado |
|---|---|
| Decode 1080p60 por GPU (DXVA) | ~650 fps |
| Seek aleatório (scrub) | ~44 ms |
| Export 1080p60, 9 s de timeline com 4 trilhas | **349 fps** (1,5 s pra exportar) |
| Pior frame tocando a timeline e passando pelos cortes | 0,7 ms |
| Frame exportado vs. preview | idênticos (luma 127,2 = 127,2) |
| Selftest | **36/36 ok** |

### Coisas que descobri e já corrigi
- **Vídeos com B-frames chegavam 2–4 frames atrasados.** O Media Foundation ignora o
  "edit list" do MP4 (OBS/NVENC usa B-frames por padrão). Agora o primeiro frame é tratado como tempo 0.
  Tem teste dedicado: um vídeo onde cada frame tem um cinza diferente, e confere 12 seeks no frame exato.
- **Engasgo ao passar por um corte.** Os decoders agora são compartilhados por mídia (o pedaço seguinte
  reaproveita o decoder que já está na posição certa), e os clipes que vêm logo à frente são abertos
  em segundo plano durante o play.
- Crash ao fechar (objeto WIC liberado depois do COM ser desligado).

### Ainda não testado
- **A janela em si.** Não abri o app em modo janela pra não roubar foco do seu KovaaK's.
  Tudo que está acima foi provado pelo selftest, que roda o mesmo código sem janela e inclui um print
  da UI renderizada (`tests\out\ui_clipe.png`). Falta conferir ao vivo: mouse, diálogos de arquivo,
  som saindo na caixa e arrastar arquivo do Explorer.
- Clipes reais seus (ShadowPlay/OBS). HEVC/H.265 depende da extensão HEVC do Windows.

### Limitações conhecidas
- ~~O áudio de cada mídia é carregado inteiro na RAM~~ resolvido na sessão 9 (cache em disco).
- O áudio AAC de MP4 pode vir ~20 ms atrasado (o "priming" do encoder). É imperceptível, mas fica anotado.

### Próximo passo sugerido
Testar com um clipe seu de verdade: abrir o `corte.exe`, arrastar uma gravação, cortar
2–3 pedaços, exportar e me dizer o que travou, o que achou estranho e o que fez falta.
Ideias pro M2 estão no `PLANO.md` (transições, velocidade/slow-mo, texto, keyframes de zoom).
