// Vinheta: escurece as bordas e puxa o olho pro centro (a mira).
float3 effect(float3 c, float2 uv) {
    float2 d = (uv - (uvMin() + uvMax()) * 0.5) / (uvMax() - uvMin());   // -0.5..0.5
    d.x *= 1.3;                                                           // mais larga que alta
    float v = smoothstep(0.85, 0.25, length(d));
    return c * lerp(1.0, v, amount);
}
