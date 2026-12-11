// Aberracao cromatica: separa vermelho e azul nas bordas (visual de lente / impacto).
// Fica bom em pouca intensidade, ou animado num corte rapido.
float3 effect(float3 c, float2 uv) {
    float2 center = (uvMin() + uvMax()) * 0.5;
    float2 dir = (uv - center) * 0.015 * amount;
    return float3(srcRGB(uv + dir).r, c.g, srcRGB(uv - dir).b);
}
