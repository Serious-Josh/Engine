// CS10c follow-up: a color control's swatch drawn with a float color in HDR output. ImGui's vertex colors are 8-bit sRGB, so the
// Editor draws the swatch rectangle with this pipeline from an ImGui draw callback instead (UiSwatchPass.h). The color is already
// what the UI target holds: extended sRGB relative to UI white (negative outside Rec.709, above 1 brighter than UI white), the
// encoding PresentEncode decodes.
struct UiColorSwatchConstants
{
    float4 rectangle;   // left, top, right, bottom in clip space
    float3 color;       // extended sRGB relative to UI white
    float padding;
};

ConstantBuffer<UiColorSwatchConstants> swatchConstants : register(b0);

float4 VSMain(uint vertexID : SV_VertexID) : SV_POSITION
{
    // A triangle strip: top left, bottom left, top right, bottom right.
    const float x = (vertexID & 2u) != 0u ? swatchConstants.rectangle.z : swatchConstants.rectangle.x;
    const float y = (vertexID & 1u) != 0u ? swatchConstants.rectangle.w : swatchConstants.rectangle.y;
    return float4(x, y, 0.0, 1.0);
}

float4 PSMain() : SV_TARGET
{
    return float4(swatchConstants.color, 1.0);
}
