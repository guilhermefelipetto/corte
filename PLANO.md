# Corte - editor de vídeo leve em C++

Objetivo: um editor nativo, rápido e leve pra cortar clipes (gameplay, KovaaK's, etc.),
montar uma timeline com algumas trilhas, aplicar ajustes simples e exportar MP4, usando a GPU
pra decodificar, compor e codificar.

## Stack (zero dependências baixadas)

| Parte | Tecnologia | Por quê |
|---|---|---|
| Janela/input | Win32 puro | leve, sem framework |
| Render/composição | Direct3D 11 + shaders HLSL | GPU faz conversão YUV, escala, opacidade, cor |
| Decodificar vídeo | Media Foundation + DXVA (D3D11) | decode por hardware direto em textura da GPU |
| Codificar vídeo | Media Foundation Sink Writer (H.264 via NVENC) | encode por hardware, MP4 + AAC |
| Áudio | Media Foundation (decode) + XAudio2 (saída) | nativo do Windows |
| Interface | UI imediata própria desenhada no D3D11 | sem Qt/ImGui; fonte via GDI num atlas |
| Build | `build.bat` (MSVC cl.exe direto) | igual ao bf-lowpoly |

## Arquitetura

```
src/
  common.*    utilidades (log, utf8, timecode)
  gpu.*       device D3D11, swapchain, shaders, fonte, PNG
  media.*     importação (vídeo/áudio/imagem), VideoDecoder (DXVA), decode de áudio em thread
  project.*   modelo: Projeto, Trilhas, Clipes, efeitos; operações de edição; salvar/abrir (.corte)
  engine.*    compositor (frame do projeto no tempo t, na GPU) + mixer de áudio + pool de decoders
  audio_out.* reprodução XAudio2
  exporter.*  exportação MP4 (RGB -> NV12 na GPU -> encoder H.264 de hardware + AAC)
  ui.*        UI imediata (retângulos, texto, botões, sliders, clipping)
  editor.*    o app: layout, timeline, bin de mídia, preview, inspetor, atalhos, undo/redo
  main.cpp    WinMain + modo --selftest (roda sem janela e gera PNGs/MP4 de prova)
```

Fluxo de um frame do preview: decoder entrega textura NV12 da GPU -> shader converte YUV->RGB,
aplica escala/posição/opacidade/brilho/contraste/saturação/fade -> compõe trilhas de baixo pra cima
num render target do tamanho do projeto -> a UI desenha esse render target no painel de preview.

Exportar usa o mesmo compositor: cada frame é renderizado, convertido pra NV12 por shader e
entregue ao encoder H.264 de hardware. Ou seja, o preview e o export saem idênticos.

## Marcos

### M1: base funcional (esta sessão)
- [x] Janela, D3D11, UI própria com fonte com acentos
- [x] Importar vídeo/áudio/imagem (botão, Ctrl+I ou arrastar arquivo pra janela)
- [x] Decode por hardware (DXVA) com fallback por software
- [x] Bin de mídia com miniatura e duração; arrastar pra timeline
- [x] Timeline com 4 trilhas: mover, aparar bordas, dividir (S), excluir, ripple delete, encaixe (snap), zoom
- [x] Preview com play/pause, scrub, passo de frame, timecode
- [x] Áudio sincronizado no play (mix de todas as trilhas, waveform nos clipes)
- [x] Inspetor: opacidade, volume, escala, posição, brilho, contraste, saturação, fade in/out
- [x] Configuração do projeto: resolução (inclui vertical 1080x1920 pra Shorts/TikTok) e FPS
- [x] Desfazer/refazer, salvar/abrir projeto (.corte)
- [x] Exportar MP4 H.264 + AAC por hardware com barra de progresso
- [x] `--selftest` que prova tudo sem abrir janela

### M2: fluidez
- [x] ~~Decode em thread separada~~: medido na sessão 10, o play de 4K já é liso (0,2-0,4 ms por frame); não precisa
- [x] Cache de miniaturas ao longo do clipe (filmstrip)
- [x] Transições (crossfade/dissolve entre clipes da mesma trilha)
- [x] Velocidade do clipe (slow motion 0.25x a 4x), com áudio no mesmo tom
- [x] Separar áudio do vídeo (unlink)

### M3: criativo
- Texto/títulos (com fonte, contorno, sombra)
- Keyframes nas propriedades (zoom animado, pan)
- LUT / correção de cor por curvas
- Recorte (crop) e rotação
- [x] Marcadores e atalhos J/K/L (sessão 10)

### M4: pesado
- [x] Proxy automático pra 4K/HEVC (sessão 10)
- Composição em 16-bit float / HDR
- [x] Plugins de efeito em shader (arquivo .hlsl na pasta effects/) (sessão 10)

## Limitações conhecidas do M1
- ~~Áudio de cada mídia é decodificado inteiro pra RAM~~: desde a sessão 9 fica num cache em disco
  mapeado (16 bits), a RAM só guarda o trecho em uso.
- HEVC/H.265 depende da "Extensão de Vídeo HEVC" do Windows estar instalada.
- MKV depende do suporte nativo do Windows (Win10+ tem).
