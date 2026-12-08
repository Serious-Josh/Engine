// Editor view: tints the finished image by the level of detail each surface is drawn at, in every lighting mode.
struct MeshLevelConstants
{
    // The G-buffer's identity target (Triangle.hlsl): x is the render slot + 1.
    uint identityIndex;
    uint slotCount;
    uint outputWidth;
    uint outputHeight;
};

ConstantBuffer<MeshLevelConstants> constants : register(b0);

// Per render slot: the level drawn (0: full detail).
StructuredBuffer<uint> slotLevels : register(t0);

static const float TintAlpha = 0.5f;
static const uint LevelColorCount = 7;
// Green, blue, yellow, orange, red, magenta, cyan (DebugUI's tooltip lists them).
static const float3 LevelColors[LevelColorCount] = {float3(0.1f, 0.85f, 0.1f), float3(0.1f, 0.25f, 1.0f),
    float3(1.0f, 0.95f, 0.1f), float3(1.0f, 0.5f, 0.0f), float3(1.0f, 0.05f, 0.05f), float3(1.0f, 0.1f, 1.0f),
    float3(0.1f, 0.95f, 0.95f)};

float4 VSMain(uint vertexID : SV_VertexID) : SV_Position
{
    const float2 corner = float2((vertexID << 1) & 2, vertexID & 2);
    return float4(corner * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
}

float4 PSMain(float4 position : SV_Position) : SV_Target0
{
    Texture2D<uint2> identityTexture = ResourceDescriptorHeap[constants.identityIndex];
    uint2 renderSize;
    identityTexture.GetDimensions(renderSize.x, renderSize.y);
    const uint2 outputSize = uint2(constants.outputWidth, constants.outputHeight);
    const uint2 pixel = min(uint2(position.xy) * renderSize / outputSize, renderSize - 1u);
    const uint identity = identityTexture.Load(int3(pixel, 0)).x;

    // The sky, or a surface that is in no ray tracing instance.
    if(identity == 0u || identity == 0xFFFFFFFFu)
    {
        discard;
    }

    // Bit 31 marks a PSR mirror (PsrIdentity.hlsli).
    const uint slot = (identity & 0x7FFFFFFFu) - 1u;
    const uint level = slot < constants.slotCount ? slotLevels[slot] : 0u;

    if(level == 0u)
    {
        discard;
    }

    return float4(LevelColors[min(level, LevelColorCount) - 1u], TintAlpha);
}
