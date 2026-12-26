// AIR humidity H2 (build/airhumidity/RC_Brief_H2.md, decision HD1 a): the AIR field's water. Per fluid piece, two values packed as two
// halves of one 32-bit word per cell:
//   x: v, the excess water vapour, g/m^3 above the ambient air's vapour density (negative where the air is drier than the ambient);
//   y: w, the liquid water content (cloud droplets), g/m^3, never negative.
// The words follow the velocity buffers' slot order: a cell's byte address is AirVelocityAddress / 4. Like the mist, v and w are
// amounts per volume: transport, rebuild remapping and recentring treat them exactly as the mist's density (AirMist.hlsl,
// AirMistFlux.hlsl, AirField.hlsl, AirMovingSolids.hlsl), and CSHumidityStep (AirMist.hlsl) condenses and evaporates them.
//
// Stored halves round to nearest. f32tof16 rounds toward zero on some GPUs (an RTX 4080 does): a field rewritten every step would lose
// about half an fp16 step of every value each time and drain away.

#ifndef AIR_HUMIDITY_HLSLI
#define AIR_HUMIDITY_HLSLI

static const uint AirHumidityNone = 0xFFFFFFFFu;

uint AirHumidityAddress(uint velocityAddress)
{
    return velocityAddress >> 2;
}

// The half nearest `value` (f32tof16 may truncate): the truncated half or the next one away from zero, whichever is closer.
uint AirHumidityHalf(float value)
{
    const uint truncated = f32tof16(value);
    const uint above = truncated + 1u;
    return abs(value - f16tof32(above)) < abs(value - f16tof32(truncated)) && (truncated & 0x7C00u) != 0x7C00u ? above : truncated;
}

// AIR humidity H3: a half chosen at random between the two around `value`, the upper with the probability that keeps the stored value's
// mean exact (u uniform in [0, 1)): a step's change smaller than a half's spacing (the surface skin's vapour sink at 17 g/m^3 is about
// 0.003 g/m^3 a step, a fifth of a spacing) still reaches the stored field on average instead of rounding away every step.
uint AirHumidityHalfDithered(float value, float u)
{
    uint lower = f32tof16(value);

    // The half toward zero, whichever way this GPU's conversion rounds (halves are sign and magnitude: -1 is one step toward zero).
    if(abs(f16tof32(lower)) > abs(value) && (lower & 0x7FFFu) != 0u)
    {
        lower -= 1u;
    }

    if((lower & 0x7C00u) == 0x7C00u)
    {
        return lower;
    }

    const float low = abs(f16tof32(lower));
    const float high = abs(f16tof32(lower + 1u));
    const float share = (abs(value) - low) / max(high - low, 1.0e-30);
    return u < share ? lower + 1u : lower;
}

uint AirHumidityPackDithered(float2 value, float2 u)
{
    return AirHumidityHalfDithered(value.x, u.x) | (AirHumidityHalfDithered(value.y, u.y) << 16);
}

uint AirHumidityPack(float2 value)
{
    return AirHumidityHalf(value.x) | (AirHumidityHalf(value.y) << 16);
}

float2 AirHumidityUnpack(uint word)
{
    return f16tof32(uint2(word & 0xFFFFu, word >> 16));
}

// Weather::Thermo (WeatherThermo.cpp): the saturation vapour pressure (Pa) over water (Bolton 1980) and ice (Magnus), blended over the
// mixed phase (0 C to -20 C), so the AIR field condenses where the weather would. Mirrored by AirHumidity.h for the CPU tests.
float AirSaturationPressure(float temperature)
{
    const float celsius = temperature - 273.15;
    const float water = 611.2 * exp(17.67 * celsius / (temperature - 29.65));
    const float ice = 611.2 * exp(22.46 * celsius / (temperature - 0.53));
    const float iceShare = saturate((273.15 - temperature) / 20.0);
    return lerp(water, ice, iceShare);
}

// The saturation vapour density (g/m^3) at a temperature: e_s / (R_v T).
static const float AirVaporGasConstant = 461.5;

float AirSaturationVaporDensity(float temperature)
{
    return 1000.0 * AirSaturationPressure(temperature) / (AirVaporGasConstant * temperature);
}

// HD2 a: kelvin of warming per g/m^3 condensed, L / (rho_air c_p) = 2.501e6 x 1e-3 / (1.2 x 1005).
static const float AirLatentKelvinPerGram = 2.07;

// AIR humidity H3 (RC_Brief_H3_H4.md, AirSurfaceSkin.hlsl): the surface skin's words, four per cell per piece at AirVelocityAddress:
//   x: low half Ts - ambient (K), high half the faces' last water flux (g/m^2 s; positive condensing), AirSkinUninitialized before the
//      first step that finds faces here (Ts then starts at its base);
//   y: the film the faces took and Matter has not yet received, in 1e-7 g (H4: it evaporates back first);
//   z: H4, the drying demand: water the faces would have evaporated from Matter's wetness (1e-7 g), listed for Matter at
//      depositGrams; w: reserved, zero.
// The constants mirror AirHumidity.h.
static const uint AirSkinUninitialized = 0xFFFFFFFFu;
static const uint AirSkinFlagCondense = 1u;
static const uint AirSkinFlagDeposits = 2u;
static const uint AirSkinFlagReset = 4u;
static const uint AirSkinFlagEvaporate = 8u;
static const float AirSkinHeldConductance = 200.0;
static const float AirSkinFreeConductance = 5.0;
static const float AirSkinDefaultThermalMass = 200000.0;
static const float AirSkinLatentJoulesPerGram = 2501.0;
static const float AirSkinAirHeatCapacity = 1.2 * 1005.0;
static const float AirSkinLewisFactor = 1.114;
static const float AirSkinDropletSpeed = 0.01;
static const float AirSkinFilmUnitsPerGram = 1.0e7;
// H4: a drying demand is listed at most this many deposit sizes (a full list keeps it, capped).
static const float AirSkinDemandCap = 8.0;
// H4: Matter's wetness channel (MATTER_CHANNEL_WET: the dry page's fourth byte) and the bytes at which a face is standing water
// (Accumulation: 255 = 2.0, above 1.0 standing): below it a film evaporates at its share of the full rate.
static const uint AirSkinWetByteShift = 24u;
static const float AirSkinStandingBytes = 127.5;
// The deposit list: a header (count, unused) then AirSkinListCapacity entries of (face xyz, grams, normal xyz, piece | flags):
// AirSkinEntryDrying marks a drying entry (Matter takes the grams from the wetness at the face and returns them as vapour).
static const uint AirSkinEntryDrying = 0x80000000u;
static const uint AirSkinListCount = 0;
static const uint AirSkinListHeaderBytes = 16;
static const uint AirSkinListEntryBytes = 32;
static const uint AirSkinListCapacity = 4096;

uint AirSkinAddress(uint velocityAddress)
{
    return velocityAddress;
}

// H4: the per-face water flux the skin words keep (g/m^2 s; positive condensing, negative drying: the film's evaporation and the
// drying demand on Matter's wetness together), from a step's grams.
float AirSkinFaceFlux(float grams, float dryingGrams, float area, float timeStep)
{
    return (grams - dryingGrams) / max(area * timeStep, 1.0e-12);
}

float AirSkinHeatTransfer(float speed)
{
    return min(5.0 + 4.0 * speed, 25.0);
}

float AirSkinMassTransfer(float heatTransfer)
{
    return heatTransfer / AirSkinAirHeatCapacity * AirSkinLewisFactor;
}

// Ts - ambient (K): the base's before the first step.
float AirSkinRelative(uint word, float ambient, float base)
{
    return word == AirSkinUninitialized ? base - ambient : f16tof32(word & 0xFFFFu);
}

// Ts dithered (u in [0, 1)) as the humidity is: a glass face nearing its held temperature changes by less than a half's spacing a step.
uint AirSkinPack(float relativeTemperature, float flux, float u)
{
    return AirHumidityHalfDithered(clamp(relativeTemperature, -500.0, 1000.0), u) | (AirHumidityHalf(clamp(flux, -60000.0, 60000.0)) << 16);
}

#endif
