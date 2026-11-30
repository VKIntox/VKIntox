// P1-P3 integration oracle.
//
// TechniqueA writes a known value into StageTex. TechniqueB gathers it back
// with tex2DgatherR, round-trips a half float, uses derivative control, and
// checks the compile-time ABI macros. If any stage is missing, the output
// channels are wrong.
//
//   R = gather + f16 round-trip + ddx_fine
//   G = __RESHADE__/__VENDOR__/__DEVICE__/__APPLICATION__/BUFFER_COLOR_* parity
//   B = sanity bit, always 1
//
// The second technique only reaches the back buffer if every technique runs.

texture2D StageTex { Width = BUFFER_WIDTH; Height = BUFFER_HEIGHT; Format = RGBA8; };
sampler StageSampler { Texture = StageTex; };

void FeatureVS(out float4 pos : SV_Position, out float2 uv : TEXCOORD, uint vid : SV_VertexID)
{
    const float2 p = float2(float((vid << 1) & 2), float(vid & 2));
    uv = p;
    pos = float4(p * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}

float4 StagePS(float4 pos : SV_Position, float2 uv : TEXCOORD) : SV_Target
{
    return float4(1.0, 1.0, 1.0, 1.0);
}

float4 FinalPS(float4 pos : SV_Position, float2 uv : TEXCOORD) : SV_Target
{
    const float gatheredR = tex2DgatherR(StageSampler, uv).r;
    const float gatheredG = tex2DgatherG(StageSampler, uv, int2(1, 0)).g;
    const float gatheredB = tex2DgatherB(StageSampler, uv).b;
    const float gatheredA = tex2DgatherA(StageSampler, uv, int2(1, 0)).a;
    const float halfRoundTrip = f16tof32(f32tof16(0.5));
    const float3 halfVector = f16tof32(f32tof16(float3(0.25, 0.5, 0.75)));
    const float derivative = ddx_fine(uv.x) + ddy_coarse(uv.y);

    const float featureOk = gatheredR > 0.9 && gatheredG > 0.9 && gatheredB > 0.9 && gatheredA > 0.9 &&
        abs(halfRoundTrip - 0.5) < 0.001 &&
        abs(halfVector.x - 0.25) < 0.01 && abs(halfVector.y - 0.5) < 0.01 && abs(halfVector.z - 0.75) < 0.01 &&
        derivative > 0.0 ? 1.0 : 0.0;

    const float macroReshade = (__RESHADE__ == 60000) ? 1.0 : 0.0;
    const float macroColor = (BUFFER_COLOR_SPACE == 1 && BUFFER_COLOR_FORMAT == 10 && BUFFER_COLOR_BIT_DEPTH == 8) ? 1.0 : 0.0;
    const float macroHardware = (__VENDOR__ != 0 && __DEVICE__ != 0 && __APPLICATION__ != 0) ? 1.0 : 0.0;

    return float4(featureOk * macroReshade, macroColor, macroHardware, 1.0);
}

technique TechniqueA
{
    pass
    {
        VertexShader = FeatureVS;
        PixelShader = StagePS;
        RenderTarget = StageTex;
        ClearRenderTargets = true;
    }
}

technique TechniqueB
{
    pass
    {
        VertexShader = FeatureVS;
        PixelShader = FinalPS;
    }
}
