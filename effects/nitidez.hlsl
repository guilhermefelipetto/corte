// Nitidez: realca as bordas (desfaz um pouco do borrado de gravacao/compressao).
// Intensidade 1 = forte; 0.3-0.5 costuma bastar.
//
// Como escrever um efeito (qualquer arquivo .hlsl nesta pasta vira um botao no Corte):
//   float3 effect(float3 c, float2 uv)  -> devolve a cor nova do pixel
//     c       cor original do pixel (RGB 0..1)
//     uv      posicao do pixel na imagem do clipe
//   Disponiveis: srcRGB(uv) cor em qualquer ponto, srcTexel() tamanho de 1 pixel em uv,
//   uvMin()/uvMax() cantos da imagem, amount (slider Intensidade, 0..1), time (segundos desde o
//   inicio do clipe). Salvou o arquivo, o Corte recarrega em 1 s; erro aparece no inspetor.
float3 effect(float3 c, float2 uv) {
    float2 px = srcTexel();
    float3 blur = (srcRGB(uv + float2(px.x, 0)) + srcRGB(uv - float2(px.x, 0)) +
                   srcRGB(uv + float2(0, px.y)) + srcRGB(uv - float2(0, px.y))) * 0.25;
    return c + (c - blur) * amount * 1.5;
}
