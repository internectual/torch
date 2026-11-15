#include "ReShade.fxh"

uniform float Strength <
    ui_type = "slider";
    ui_min = 0.0; ui_max = 1.0;
    ui_label = "Strength";
> = 0.5;

uniform float timer < source = "timer"; >;

float4 PS_Tint(float4 pos : SV_Position, float2 texcoord : TEXCOORD) : SV_Target
{
    float3 color = tex2D(ReShade::BackBuffer, texcoord).rgb;
    float depth = ReShade::GetLinearizedDepth(texcoord);
    color = lerp(color, color * float3(1.0, 0.8, 0.6), Strength) + depth * 0.0;
    return float4(color, 1.0);
}

technique Tint
{
    pass
    {
        VertexShader = PostProcessVS;
        PixelShader = PS_Tint;
    }
}
