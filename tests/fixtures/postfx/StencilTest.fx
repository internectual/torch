#include "ReShade.fxh"

// Pass 1 writes the stencil on the left half only (the right half is
// discarded). Pass 2 tints only where the stencil equals 1.
float4 PS_Mark(float4 pos : SV_Position, float2 texcoord : TEXCOORD) : SV_Target
{
    if (texcoord.x > 0.5)
        discard;
    return tex2D(ReShade::BackBuffer, texcoord);
}

float4 PS_Tint(float4 pos : SV_Position, float2 texcoord : TEXCOORD) : SV_Target
{
    float3 c = tex2D(ReShade::BackBuffer, texcoord).rgb;
    return float4(c.r, c.g * 0.2, c.b * 0.2, 1.0);
}

technique StencilTest
{
    pass Mark
    {
        VertexShader = PostProcessVS;
        PixelShader = PS_Mark;
        StencilEnable = true;
        StencilPass = REPLACE;
        StencilRef = 1;
    }
    pass Tint
    {
        VertexShader = PostProcessVS;
        PixelShader = PS_Tint;
        StencilEnable = true;
        StencilPass = KEEP;
        StencilFunc = EQUAL;
        StencilRef = 1;
    }
}
