#pragma once
// Minimal stand-in for ReShade.fxh used by the compile test.
namespace ReShade
{
    texture BackBufferTex : COLOR;
    texture DepthBufferTex : DEPTH;
    sampler BackBuffer { Texture = BackBufferTex; };
    sampler DepthBuffer { Texture = DepthBufferTex; };
    float GetLinearizedDepth(float2 texcoord)
    {
        return tex2Dlod(DepthBuffer, float4(texcoord, 0, 0)).x;
    }
}
void PostProcessVS(in uint id : SV_VertexID, out float4 position : SV_Position, out float2 texcoord : TEXCOORD)
{
    texcoord.x = (id == 2) ? 2.0 : 0.0;
    texcoord.y = (id == 1) ? 2.0 : 0.0;
    position = float4(texcoord * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}
