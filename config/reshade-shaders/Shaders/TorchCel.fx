// TorchCel: cartoon / cel-shaded look as a screen-space effect. Draws ink outlines from
// depth discontinuities and posterizes the colour into flat bands. It only restyles pixels
// the 3D scene already drew: no asset files change (so crctextures servers are unaffected),
// nothing is drawn through walls, and fog/darkness are kept. Client-only; run it before the HUD.
// Self-contained: needs no ReShade.fxh. Depth assumes RESHADE_DEPTH_LINEARIZATION_FAR_PLANE=1000.

uniform float OutlineThickness < ui_type = "slider"; ui_min = 0.5; ui_max = 3.0; ui_label = "Outline thickness (px)"; > = 1.0;
uniform float OutlineThreshold < ui_type = "slider"; ui_min = 0.001; ui_max = 0.2; ui_label = "Outline depth sensitivity (lower = more lines)"; > = 0.02;
uniform float OutlineStrength < ui_type = "slider"; ui_min = 0.0; ui_max = 1.0; ui_label = "Outline strength"; > = 0.9;
uniform float OutlineFadeDistance < ui_type = "slider"; ui_min = 50.0; ui_max = 1000.0; ui_label = "Outline fade distance (m)"; > = 400.0;
uniform float Bands < ui_type = "slider"; ui_min = 2.0; ui_max = 16.0; ui_label = "Colour bands per channel"; > = 6.0;
uniform float PosterizeAmount < ui_type = "slider"; ui_min = 0.0; ui_max = 1.0; ui_label = "Posterize amount"; > = 0.8;
uniform float Saturation < ui_type = "slider"; ui_min = 0.5; ui_max = 2.0; ui_label = "Saturation boost"; > = 1.25;

texture2D texColor : COLOR;
texture2D texDepth : DEPTH;
sampler2D sColor { Texture = texColor; AddressU = CLAMP; AddressV = CLAMP; MinFilter = POINT; MagFilter = POINT; };
sampler2D sDepth { Texture = texDepth; AddressU = CLAMP; AddressV = CLAMP; MinFilter = POINT; MagFilter = POINT; };

float linDepth(float2 uv)
{
    float d = tex2Dlod(sDepth, float4(uv, 0, 0)).x;
    return d / (1000.0 - d * 999.0); // 0..1 over 1000 m
}

void PostProcessVS(in uint id : SV_VertexID, out float4 pos : SV_Position, out float2 uv : TEXCOORD)
{
    uv.x = (id == 2) ? 2.0 : 0.0;
    uv.y = (id == 1) ? 2.0 : 0.0;
    pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}

float4 PS_Cel(float4 pos : SV_Position, float2 uv : TEXCOORD) : SV_Target
{
    float3 c = tex2Dlod(sColor, float4(uv, 0, 0)).rgb;

    // saturation, then flat colour bands
    float l = dot(c, float3(0.299, 0.587, 0.114));
    c = saturate(lerp(float3(l, l, l), c, Saturation));
    float3 q = floor(c * Bands + 0.5) / Bands;
    c = lerp(c, q, PosterizeAmount);

    // ink outline from depth (Roberts-style, relative to depth so distance is fair)
    float2 px = OutlineThickness * float2(1.0 / BUFFER_WIDTH, 1.0 / BUFFER_HEIGHT);
    float d0 = linDepth(uv);
    float d1 = linDepth(uv + float2(px.x, 0));
    float d2 = linDepth(uv + float2(0, px.y));
    float d3 = linDepth(uv - float2(px.x, 0));
    float d4 = linDepth(uv - float2(0, px.y));
    float dmin = max(min(min(d0, d1), min(min(d2, d3), d4)), 1e-5);
    float edge = (max(max(d1, d2), max(max(d3, d4), d0)) - min(min(d1, d2), min(min(d3, d4), d0))) / dmin;
    float ink = smoothstep(OutlineThreshold, OutlineThreshold * 2.0, edge);
    ink *= 1.0 - smoothstep(OutlineFadeDistance * 0.5, OutlineFadeDistance, d0 * 1000.0);
    ink *= step(d0, 0.999); // never outline the sky/far plane
    c *= 1.0 - ink * OutlineStrength;
    return float4(c, 1.0);
}

technique TorchCel
{
    pass { VertexShader = PostProcessVS; PixelShader = PS_Cel; }
}
