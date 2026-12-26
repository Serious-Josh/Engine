// AIR.4F F4.5.1b.1 Editor temperature points: one camera-facing square (6 vertices, drawn as a round point) per fluid piece of the
// cell holding each block's world-stable point (AirVisualization.hlsli's anchor placement), at that piece's anchor, colored by the
// piece's ΔT (velocity.w: kelvin from the scene's ambient). Every piece the sample cells hold is drawn, whatever its temperature or
// velocity, so ambient air shows as neutral points; an absent piece, or a cell in solid, draws nothing. A point keeps a fixed size on
// screen. Reads the published air field only: nothing is read back to the CPU, and the simulation is unchanged.
//
// Color: t = ΔT / displayRange, clamped to [-1, 1]; neutral grey at 0, blending to blue toward -1 and to red toward +1. Drawn after
// tone mapping, so exposure and lighting never change it.

#include "AirVisualization.hlsli"
#include "AirHumidity.hlsli"

cbuffer EditorAirTemperatureConstants : register(b0)
{
    row_major float4x4 viewProjection;
    AirFieldBinding field;
    AirVectorParameters parameters;
    // Kelvin at which the color saturates, and the point's half size in normalized device coordinates per axis.
    float displayRange;
    float2 pointHalfSize;
    float temperaturePadding;
    // AIR humidity H2: what the points show (0 ΔT, 1 relative humidity, 2 dew-point depression, 3 liquid water), the humidity pieces
    // (AirHumidityNone: none) and the ambient (K, g/m^3 of vapour).
    uint quantity;
    uint humidity0Index;
    uint humidity1Index;
    float ambientTemperature;
    float ambientVapor;
    // AIR humidity H3: the skin words (4 surface temperature, 5 condensing faces; AirHumidityNone: none).
    uint skin0Index;
    uint skin1Index;
    uint skinPadding;
};

struct TemperatureVertex
{
    float4 position : SV_Position;
    nointerpolation float3 color : COLOR0;
    float2 corner : TEXCOORD0;
};

static const float3 NeutralColor = float3(0.82, 0.82, 0.82);
static const float3 HotColor = float3(1.0, 0.12, 0.06);
static const float3 ColdColor = float3(0.1, 0.35, 1.0);

float3 TemperatureColor(float temperature)
{
    const float t = clamp(temperature / max(displayRange, 1e-3), -1.0, 1.0);
    return lerp(NeutralColor, t >= 0.0 ? HotColor : ColdColor, abs(t));
}

static const float3 DryColor = float3(0.55, 0.35, 0.12);
static const float3 SaturatedColor = float3(0.1, 0.85, 0.95);
static const float3 WhiteColor = float3(1.0, 1.0, 1.0);

// AIR humidity H2: a piece's humidity (v, w); zero (ambient air) without it.
float2 PieceHumidity(AirPathField path, int3 cell, uint piece)
{
    if(humidity0Index == AirHumidityNone || !AirContains(path.field, cell))
    {
        return float2(0.0, 0.0);
    }

    ByteAddressBuffer words = ResourceDescriptorHeap[NonUniformResourceIndex(piece == 0 ? humidity0Index : humidity1Index)];
    return AirHumidityUnpack(words.Load(AirHumidityAddress(AirVelocityAddress(path.field, AirSlotOf(path.field, cell)))));
}

// AIR humidity H3: a piece's skin word (AirSkinUninitialized: no solid face beside it yet, or no skin).
uint PieceSkin(AirPathField path, int3 cell, uint piece)
{
    if(skin0Index == AirHumidityNone || !AirContains(path.field, cell))
    {
        return AirSkinUninitialized;
    }

    ByteAddressBuffer words = ResourceDescriptorHeap[NonUniformResourceIndex(piece == 0 ? skin0Index : skin1Index)];
    return words.Load(AirSkinAddress(AirVelocityAddress(path.field, AirSlotOf(path.field, cell))));
}

static const float3 NoSkinColor = float3(0.25, 0.25, 0.25);
static const float3 CondensingColor = float3(0.55, 0.95, 1.0);
static const float3 EvaporatingColor = float3(1.0, 0.6, 0.15);

// Surface temperature: the faces' Ts against the ambient as the temperature colors; condensing faces: cyan-white by the water flux
// (full at a thousandth of the display range in g/m^2 s), orange where they dry; dark grey points have no face.
float3 SkinColor(uint word)
{
    if(word == AirSkinUninitialized)
    {
        return NoSkinColor;
    }

    if(quantity == 4)
    {
        return TemperatureColor(f16tof32(word & 0xFFFFu));
    }

    const float flux = f16tof32(word >> 16);
    const float scale = max(displayRange * 0.001, 1.0e-5);
    return flux >= 0.0 ? lerp(NeutralColor * 0.6, CondensingColor, saturate(flux / scale)) :
        lerp(NeutralColor * 0.6, EvaporatingColor, saturate(-flux / scale));
}

float3 QuantityColor(float deltaTemperature, float2 water)
{
    const float temperature = max(ambientTemperature + deltaTemperature, 150.0);
    const float vapor = max(ambientVapor + water.x, 1.0e-6);

    if(quantity == 1)
    {
        const float relative = vapor / AirSaturationVaporDensity(temperature);
        return relative > 1.001 ? WhiteColor : lerp(DryColor, SaturatedColor, saturate(relative));
    }

    if(quantity == 2)
    {
        // The dew point from the vapour pressure (Bolton's form over water, inverted).
        const float pressure = vapor * 1.0e-3 * AirVaporGasConstant * temperature;
        const float x = log(pressure / 611.2);
        const float dewPoint = 273.15 + 243.5 * x / (17.67 - x);
        return lerp(WhiteColor, HotColor, saturate((temperature - dewPoint) / max(displayRange, 1e-3)));
    }

    if(quantity == 3)
    {
        return lerp(NeutralColor * 0.6, WhiteColor, saturate(max(water.y, 0.0) / max(displayRange * 0.01, 1e-4)));
    }

    return TemperatureColor(deltaTemperature);
}

TemperatureVertex VSMain(uint vertexIndex : SV_VertexID, uint instance : SV_InstanceID)
{
    // Clockwise on screen, the front face of every Engine pipeline (back faces are culled).
    static const float2 Corners[6] = {float2(-1.0, -1.0), float2(-1.0, 1.0), float2(1.0, 1.0), float2(-1.0, -1.0), float2(1.0, 1.0),
        float2(1.0, -1.0)};
    const uint blockIndex = instance / parameters.vectorsPerBlock;
    const int3 block = parameters.firstBlock + int3(blockIndex % parameters.blocks.x, (blockIndex / parameters.blocks.x) % parameters.blocks.y,
        blockIndex / (parameters.blocks.x * parameters.blocks.y));
    const AirPathField path = AirVectorPath(field, parameters);
    const AirVectorSource source = AirAnchorSource(path, parameters, block, instance % parameters.vectorsPerBlock);
    const float2 corner = Corners[vertexIndex];

    TemperatureVertex output;
    output.corner = corner;
    output.color = NeutralColor;

    if(field.valid == 0 || !source.valid)
    {
        // In front of the near plane: clipped entirely.
        output.position = float4(0.0, 0.0, -1.0, 1.0);
        return output;
    }

    const float3 world = (float3(field.minimum) + source.position) * field.cellSize;
    const float4 centre = mul(viewProjection, float4(world, 1.0));
    output.position = float4(centre.xy + corner * pointHalfSize * centre.w, centre.zw);
    output.color = quantity >= 4 ? SkinColor(PieceSkin(path, source.cell, source.piece)) :
        QuantityColor(AirPieceState(path, source.cell, source.piece).w, PieceHumidity(path, source.cell, source.piece));
    return output;
}

float4 PSMain(TemperatureVertex input) : SV_Target
{
    if(dot(input.corner, input.corner) > 1.0)
    {
        discard;
    }

    return float4(input.color, 1.0);
}
