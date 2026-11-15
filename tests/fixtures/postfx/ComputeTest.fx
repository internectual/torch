#include "ReShade.fxh"

// Compute pass copies the back buffer into a storage texture with the red and
// blue channels swapped, using shared memory and a barrier; a graphics pass
// then shows the result.
texture2D SwapTex { Width = BUFFER_WIDTH; Height = BUFFER_HEIGHT; Format = RGBA8; };
sampler2D SwapSampler { Texture = SwapTex; };
storage2D SwapStorage { Texture = SwapTex; };

groupshared float3 tile[8 * 8];

void CS_Swap(uint3 id : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID)
{
    float3 c = tex2Dfetch(ReShade::BackBuffer, int2(id.xy)).rgb;
    tile[gtid.y * 8 + gtid.x] = c.bgr;
    barrier();
    tex2Dstore(SwapStorage, int2(id.xy), float4(tile[gtid.y * 8 + gtid.x], 1.0));
}

float4 PS_Show(float4 pos : SV_Position, float2 texcoord : TEXCOORD) : SV_Target
{
    return tex2D(SwapSampler, texcoord);
}

technique ComputeTest
{
    pass Swap
    {
        ComputeShader = CS_Swap<8, 8>;
        DispatchSizeX = (BUFFER_WIDTH + 7) / 8;
        DispatchSizeY = (BUFFER_HEIGHT + 7) / 8;
    }
    pass Show
    {
        VertexShader = PostProcessVS;
        PixelShader = PS_Show;
    }
}
