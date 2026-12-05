// P0 integration oracle. The output channels are the uniforms themselves:
//   R = mousepoint.x / BUFFER_WIDTH
//   G = left mouse button
//   B = mousewheel accumulator passed its initial value
// so a screenshot can prove the real backend wrote each source.

uniform float2 MousePoint < source = "mousepoint"; >;
uniform float2 MouseDelta < source = "mousedelta"; >;
uniform bool LeftButton < source = "mousebutton"; keycode = 0; >;
uniform float2 Wheel < source = "mousewheel"; min = 0.0; max = 10.0; > = 1.0;
uniform float2 Ping < source = "pingpong"; >;
uniform int RandomValue < source = "random"; >;
uniform bool OverlayOpen < source = "overlay_open"; >;
uniform bool OverlayActive < source = "overlay_active"; >;
uniform bool OverlayHovered < source = "overlay_hovered"; >;

void UniformVS(out float4 pos : SV_Position, out float2 uv : TEXCOORD, uint vid : SV_VertexID)
{
    const float2 p = float2(float((vid << 1) & 2), float(vid & 2));
    uv = p;
    pos = float4(p * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}

float4 UniformPS(float4 pos : SV_Position, float2 uv : TEXCOORD) : SV_Target
{
    const float mouseX = saturate(MousePoint.x / float(BUFFER_WIDTH));
    const float button = LeftButton ? 1.0 : 0.0;
    const float wheel = Wheel.x > 1.1 ? 1.0 : 0.0;
    return float4(mouseX, button, wheel, 1.0);
}

technique UniformTest
{
    pass
    {
        VertexShader = UniformVS;
        PixelShader = UniformPS;
    }
}
