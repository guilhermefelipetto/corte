# Corte

Editor de vídeo leve e rápido em C++: abre na hora, não pesa a máquina e exporta arquivos pequenos.
Usa a placa de vídeo pra decodificar, compor e exportar. Roda no **Windows** (Direct3D 11 +
Media Foundation) e no **Linux / Ubuntu 24.04** (OpenGL + FFmpeg).

Exporta em H.264 com **qualidade constante**: cada cena recebe os bits de que precisa. Um vídeo que sai com
120 MB de outros editores costuma sair com a mesma cara em uma fração disso.

## Download

Na aba **Releases**:

- **Windows**: `corte-windows-x64.zip` → extraia e abra o `corte.exe`. A pasta `effects` vai junto.
- **Ubuntu 24.04**: `Corte-x86_64.AppImage` → um arquivo só, não precisa instalar:
  ```bash
  chmod +x Corte-x86_64.AppImage
  ./Corte-x86_64.AppImage
  ```
  Num Ubuntu 24.04 recém-instalado, rodar AppImage pode pedir o FUSE 2 uma vez:
  ```bash
  sudo apt install libfuse2t64
  ```
  Opcional: `sudo apt install zenity` deixa as janelas de abrir/salvar arquivo com a cara do GNOME
  (o Ubuntu padrão já costuma ter).

## O que ele faz

- Timeline com várias trilhas: mover, aparar, dividir (S), excluir, excluir e fechar o buraco, encaixe magnético.
- Prévia em tempo real, scrub instantâneo (busca em segundo plano), J / K / L, marcadores (M).
- Por clipe: opacidade, escala, posição, brilho, contraste, saturação, volume, fade in/out.
- Velocidade de 0,25x a 4x com o áudio no mesmo tom; tocar ao contrário; congelar frame.
- Transição (crossfade) entre clipes; separar o áudio do vídeo.
- Efeitos em shader: qualquer `.hlsl` na pasta `effects` vira um botão (vêm nitidez, vinheta e aberração
  cromática). Editou o arquivo, recarrega sozinho em 1 s.
- Miniaturas ao longo do clipe, onda sonora, proxy automático pra vídeos acima de 1440p.
- Exportar MP4 (H.264 + AAC) com estimativa de tamanho antes; exportar frame em PNG/JPG.
- Salvamento automático com recuperação se o programa fechar sem salvar.

## Atalhos

| Tecla | Ação |
|---|---|
| Espaço | tocar / pausar |
| J / K / L | trás / pausa / frente (aperte de novo pra acelerar) |
| S | dividir no playhead |
| Del / Shift+Del | excluir / excluir e fechar o buraco |
| ← → / Shift+← → | um frame / um segundo |
| ↑ ↓ | pular entre cortes e marcadores |
| M | marcador |
| N | liga/desliga o encaixe |
| F | ajustar a timeline na tela |
| Ctrl+roda | zoom |
| Ctrl+Z / Ctrl+Y | desfazer / refazer |
| Ctrl+S / Ctrl+O / Ctrl+I / Ctrl+E | salvar / abrir / importar / exportar |

Botão direito na timeline abre o menu do clipe e do frame.

## Efeitos

Um efeito é um arquivo `.hlsl` com uma função:

```hlsl
float3 effect(float3 c, float2 uv) {   // c = cor do pixel, uv = posição
    return lerp(c, 1 - c, amount);     // amount = slider "Intensidade" (0..1)
}
```

Disponíveis: `srcRGB(uv)`, `srcTexel()`, `uvMin()` / `uvMax()`, `amount`, `time` (segundos desde o início
do clipe). No Linux o mesmo arquivo é traduzido pra GLSL, então use o subconjunto comum: `float2/3/4`, `lerp`,
`saturate`, `smoothstep`, e escreva `float3(0, 0, 0)` em vez de só `0`. No Linux a pasta é
`~/.local/share/corte/effects` (inclusive rodando do `build/`, então editar `effects/` do repositório não muda
o app): os efeitos que vêm com o programa são copiados pra lá uma vez cada, quando aparecem pela primeira vez,
e o que você editar ou apagar fica do seu jeito.

## Compilar

**Windows** (Visual Studio 2022 Build Tools com C++):

```bat
build.bat
corte.exe --selftest tests\media tests\out
```

**Ubuntu 24.04**:

```bash
sudo apt install build-essential cmake pkg-config libsdl2-dev libavformat-dev libavcodec-dev \
  libavutil-dev libswresample-dev libswscale-dev libfreetype-dev ffmpeg
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
tests/make_media.sh
./build/corte --selftest tests/media tests/out
```

O `--selftest` roda o programa inteiro sem abrir janela (importar, editar, compor, mixar, exportar, reabrir)
e grava um relatório em `tests/out/selftest.log` com prints da interface. O GitHub Actions compila os dois
sistemas, roda o selftest no Ubuntu e gera o `.zip` e o AppImage. Uma tag `v*` publica a release.

## Estrutura

```
src/          editor, timeline, motor de composição/mixagem, UI, exportação (comum aos dois sistemas)
src/win/      Windows: Direct3D 11, Media Foundation (DXVA + NVENC), XAudio2, janela Win32
src/sdl/      Linux: OpenGL 3.3, FFmpeg (CUDA / VA-API / software; NVENC ou x264), SDL2
src/posix/    Linux: arquivos, diálogos (zenity/kdialog), fonte (FreeType)
effects/      efeitos de exemplo
tests/        scripts que geram a mídia do selftest
```

## Licença

MIT. Veja `LICENSE`.
