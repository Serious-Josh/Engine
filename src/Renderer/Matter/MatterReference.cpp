#include "Renderer/Matter/MatterReference.h"

#include "Renderer/Matter/MatterGpuTypes.h"

#include <algorithm>
#include <cmath>

namespace MatterReference
{
namespace
{
constexpr float AirViscosity = 1.8e-5f;
constexpr float AirGasConstant = 287.05f;
constexpr float AirPressure = 101325.0f;
constexpr float StefanBoltzmann = 5.670374e-8f;
constexpr float AirConductivity = 0.026f;
constexpr float Pi = 3.14159265f;

float Dot(const Vector3& a, const Vector3& b)
{
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

float& Component(Vector3& vector, int axis)
{
    return axis == 0 ? vector.x : axis == 1 ? vector.y : vector.z;
}
}

RangeAllocator::RangeAllocator(std::uint32_t capacity) : m_capacity(capacity)
{
    if(capacity > 0)
    {
        m_free.push_back({0, capacity});
    }
}

std::optional<std::uint32_t> RangeAllocator::Allocate(std::uint32_t count)
{
    if(count == 0)
    {
        return std::nullopt;
    }

    for(auto range = m_free.begin(); range != m_free.end(); ++range)
    {
        if(range->count >= count)
        {
            const std::uint32_t base = range->base;
            range->base += count;
            range->count -= count;

            if(range->count == 0)
            {
                m_free.erase(range);
            }

            m_reserved += count;
            return base;
        }
    }

    return std::nullopt;
}

void RangeAllocator::Free(std::uint32_t base, std::uint32_t count)
{
    if(count == 0)
    {
        return;
    }

    const auto position = std::lower_bound(m_free.begin(), m_free.end(), base,
        [](const Range& range, std::uint32_t value) { return range.base < value; });
    auto inserted = m_free.insert(position, {base, count});
    m_reserved -= (std::min)(count, m_reserved);

    // Merge with the next range, then with the previous one.
    if(auto next = inserted + 1; next != m_free.end() && inserted->base + inserted->count == next->base)
    {
        inserted->count += next->count;
        m_free.erase(next);
    }

    if(inserted != m_free.begin())
    {
        auto previous = inserted - 1;

        if(previous->base + previous->count == inserted->base)
        {
            previous->count += inserted->count;
            m_free.erase(inserted);
        }
    }
}

std::uint32_t ImportanceBin(float importance)
{
    const float bin = std::floor(std::log2((std::max)(importance, 1.0e-30f))) + 16.0f;
    return static_cast<std::uint32_t>(std::clamp(bin, 0.0f, static_cast<float>(HistogramBins - 1)));
}

EvictionThreshold FindEvictionThreshold(const std::array<std::uint32_t, HistogramBins>& histogram, std::int64_t need)
{
    EvictionThreshold threshold;

    if(need <= 0)
    {
        return threshold;
    }

    std::uint64_t below = 0;

    for(std::uint32_t bin = 0; bin < HistogramBins; ++bin)
    {
        const std::uint32_t count = histogram[bin];

        if(below + count >= static_cast<std::uint64_t>(need))
        {
            threshold.bin = bin;
            threshold.fraction = count > 0 ? static_cast<float>(static_cast<std::uint64_t>(need) - below) / static_cast<float>(count) : 0.0f;
            return threshold;
        }

        below += count;
    }

    return threshold;
}

float AirDensity(float temperature)
{
    return AirPressure / (AirGasConstant * (std::max)(temperature, 50.0f));
}

float ShapeDragFactor(std::uint32_t shape)
{
    // Sphere, flake, fibre, plate.
    constexpr float factors[4] = {1.0f, 1.8f, 1.4f, 2.2f};
    return factors[(std::min)(shape, 3u)];
}

float LiquidOblateness(float radius)
{
    return 1.0f + 0.1f * (std::max)(2.0f * radius - 1.0e-3f, 0.0f) / 1.0e-3f;
}

float Reynolds(float radius, float airDensity, float relativeSpeed)
{
    return airDensity * relativeSpeed * 2.0f * radius / AirViscosity;
}

float DragCorrection(float reynolds)
{
    return reynolds < 1000.0f ? 1.0f + 0.15f * std::pow(reynolds, 0.687f) : 0.44f * reynolds / 24.0f;
}

float DragScale(std::uint32_t shape, float dragFactor, bool liquid, float radius)
{
    return ShapeDragFactor(shape) * (std::max)(dragFactor, 0.05f) * (liquid ? LiquidOblateness(radius) : 1.0f);
}

float DragRelaxationTime(float radius, float density, float dragScale, float airDensity, float relativeSpeed)
{
    const float diameter = 2.0f * radius;
    const float correction = DragCorrection(Reynolds(radius, airDensity, relativeSpeed)) * dragScale;
    return (std::max)(density * diameter * diameter / (18.0f * AirViscosity * correction), 1.0e-6f);
}

float TerminalSpeed(float radius, float density, std::uint32_t shape, float dragFactor, bool liquid, float airTemperature, float gravity)
{
    const float airDensity = AirDensity(airTemperature);
    const float scale = DragScale(shape, dragFactor, liquid, radius);
    const float acceleration = gravity * (1.0f - airDensity / density);
    float speed = 0.01f;

    for(int iteration = 0; iteration < 400; ++iteration)
    {
        speed = 0.5f * speed + 0.5f * acceleration * DragRelaxationTime(radius, density, scale, airDensity, std::abs(speed));
    }

    return speed;
}

Vector3 CurlField(const Vector3& position, float time)
{
    // u = (A sin z + C cos y, B sin x + A cos z, C sin y + B cos x): each component is independent of its own coordinate, so the
    // field is divergence-free; a second octave on permuted axes, both drifting.
    constexpr float A = 0.6f;
    constexpr float B = 0.5f;
    constexpr float C = 0.4f;
    const Vector3 p{position.x + 0.31f * time, position.y + 0.17f * time, position.z + 0.23f * time};
    const Vector3 q{2.37f * position.y - 0.29f * time, 2.37f * position.z + 0.21f * time, 2.37f * position.x + 0.13f * time};
    const Vector3 first{A * std::sin(p.z) + C * std::cos(p.y), B * std::sin(p.x) + A * std::cos(p.z), C * std::sin(p.y) + B * std::cos(p.x)};
    // The second octave in q's frame (q.x varies with y, q.y with z, q.z with x): its x component goes to world y, and so on.
    const Vector3 second{A * std::sin(q.z) + C * std::cos(q.y), B * std::sin(q.x) + A * std::cos(q.z), C * std::sin(q.y) + B * std::cos(q.x)};
    return {first.x + 0.5f * second.z, first.y + 0.5f * second.x, first.z + 0.5f * second.y};
}

float TurbulenceStrength(float shear, float gustStrength, float windSpeed)
{
    return 0.35f * shear + 0.2f * gustStrength * windSpeed;
}

std::uint32_t SubstepCount(float speed, float seconds)
{
    const float steps = std::ceil(speed * seconds / (0.5f * CollisionThickness));
    return static_cast<std::uint32_t>(std::clamp(steps, 1.0f, static_cast<float>(MaximumSubsteps)));
}

float SaturationPressure(float temperature)
{
    const float celsius = temperature - 273.15f;
    return 610.94f * std::exp(17.625f * celsius / (celsius + 243.04f));
}

float Saturation(float humidity, float ambientTemperature, float localTemperature)
{
    return humidity * SaturationPressure(ambientTemperature) / SaturationPressure(localTemperature);
}

float GrowthCoefficient(float temperature)
{
    return std::clamp(1.0e-10f * std::exp(0.035f * (temperature - 293.15f)), 1.0e-11f, 5.0e-10f);
}

float Ventilation(float reynolds)
{
    return 1.0f + 0.23f * std::sqrt((std::max)(reynolds, 0.0f));
}

float Evaporate(float radius, float saturation, float temperature, float reynolds, float seconds)
{
    const float squared = radius * radius + 2.0f * GrowthCoefficient(temperature) * (saturation - 1.0f) * Ventilation(reynolds) * seconds;
    return squared <= EvaporatedRadius * EvaporatedRadius ? 0.0f : std::sqrt(squared);
}

float FreezeDelay(float temperature, float meltingPoint)
{
    return std::clamp(0.5f * std::exp((temperature - (meltingPoint - 15.0f)) / 3.0f), 0.05f, 600.0f);
}

float HeatTransferCoefficient(float radius, float reynolds)
{
    const float nusselt = 2.0f + 0.535f * std::sqrt((std::max)(reynolds, 0.0f));
    return nusselt * AirConductivity / (2.0f * (std::max)(radius, 1.0e-7f));
}

float RadiativeCoefficient(float temperature, float airTemperature, float emissivity)
{
    return emissivity * StefanBoltzmann * (temperature * temperature + airTemperature * airTemperature) * (temperature + airTemperature);
}

bool ThermalStep(ThermalState& state, const ThermalSubstance& substance, float airTemperature, float reynolds, float seconds)
{
    const float area = 4.0f * Pi * state.radius * state.radius;
    const bool burning = substance.combustion && state.temperature > substance.ignitionTemperature && state.mass > 0.0f;
    const float burned = burning ? (std::min)(substance.burnRate * area * seconds, state.mass) : 0.0f;

    if(substance.thermal || substance.combustion)
    {
        const float coefficient = HeatTransferCoefficient(state.radius, reynolds) +
            RadiativeCoefficient(state.temperature, airTemperature, substance.emissivity);
        const float heating = burning ? substance.burnRate * area * CombustionHeat * CombustionRetained : 0.0f;
        const float equilibrium = airTemperature + heating / (std::max)(coefficient * area, 1.0e-20f);
        const float rate = coefficient * area / (std::max)(state.mass * substance.specificHeat, 1.0e-20f);
        state.temperature = equilibrium + (state.temperature - equilibrium) * std::exp(-rate * seconds);
    }

    if(burned > 0.0f)
    {
        state.fraction = (std::min)(state.fraction + burned / state.mass, 1.0f);
        state.mass -= burned;
        state.radius = std::cbrt(3.0f * (std::max)(state.mass, 0.0f) / (4.0f * Pi * (std::max)(substance.density, 0.1f)));
    }

    return burning;
}

CombustionOutcome CombustionResult(bool burning, float burnedFraction, bool hasProduct)
{
    if(burning && burnedFraction < BurnedOut)
    {
        return CombustionOutcome::Burning;
    }

    return hasProduct ? CombustionOutcome::Product : CombustionOutcome::BurnedOut;
}

Tier ChooseTier(std::uint32_t pinned, bool frozen, bool onScreen, bool cameraInside, float projectedPixels, float importanceScale)
{
    if(frozen)
    {
        return Tier::Frozen;
    }

    // MatterTier: Auto 0, Full 1, Reduced 2, Minimal 3.
    if(pinned == 1)
    {
        return Tier::Full;
    }

    if(pinned == 2)
    {
        return Tier::Half;
    }

    if(pinned == 3)
    {
        return Tier::Coast;
    }

    if(!onScreen)
    {
        return Tier::Coast;
    }

    return cameraInside || projectedPixels * importanceScale >= FullTierPixels ? Tier::Full : Tier::Half;
}

std::uint32_t TierPeriod(Tier tier)
{
    return tier == Tier::Full ? 1u : tier == Tier::Half ? 2u : tier == Tier::Coast ? 4u : 0u;
}

bool StepsThisFrame(Tier tier, std::uint64_t frame, std::uint32_t slot)
{
    const std::uint32_t period = TierPeriod(tier);
    return period != 0 && (frame + slot) % period == 0;
}

std::uint32_t ClusterMultiplicity(float distance)
{
    if(!(distance > ClusterDistance))
    {
        return 1;
    }

    const float ratio = distance / ClusterDistance;
    const float wanted = std::exp2(std::floor(std::log2(ratio * ratio)));
    return static_cast<std::uint32_t>(std::clamp(wanted, 1.0f, static_cast<float>(MaximumCluster)));
}

bool ClaimRay(std::uint32_t& counter, std::uint32_t rays, std::uint32_t budget)
{
    // As InterlockedAdd: the counter always advances; the claim holds only within the budget.
    const std::uint32_t previous = counter;
    counter += rays;
    return previous + rays <= budget;
}

std::uint32_t ReceiverClass(float roughness, bool known)
{
    if(!known)
    {
        return 1;
    }

    return roughness < 0.3f ? 0u : roughness > 0.7f ? 2u : 1u;
}

float ReceiverRestitution(std::uint32_t receiver)
{
    constexpr float values[3] = {1.0f, 0.8f, 0.5f};
    return values[(std::min)(receiver, 2u)];
}

float ReceiverFriction(std::uint32_t receiver)
{
    constexpr float values[3] = {0.5f, 1.0f, 1.4f};
    return values[(std::min)(receiver, 2u)];
}

DropletContact ClassifyDroplet(float radius, float impactSpeed, float normalUp, bool hasProduct)
{
    if(hasProduct && radius >= ShatterRadius && impactSpeed >= ShatterSpeed)
    {
        return DropletContact::Shatter;
    }

    if(normalUp < -0.2f)
    {
        return DropletContact::Overhang;
    }

    return normalUp < 0.85f ? DropletContact::Slide : DropletContact::Own;
}

Vector3 DragStep(Vector3& velocity, const Vector3& air, const Vector3& acceleration, float relaxation, float seconds)
{
    const float decay = std::exp(-seconds / relaxation);
    const Vector3 terminal{air.x + acceleration.x * relaxation, air.y + acceleration.y * relaxation, air.z + acceleration.z * relaxation};
    const float keep = relaxation * (1.0f - decay);
    const Vector3 displacement{terminal.x * seconds + (velocity.x - terminal.x) * keep, terminal.y * seconds + (velocity.y - terminal.y) * keep,
        terminal.z * seconds + (velocity.z - terminal.z) * keep};
    velocity = {terminal.x + (velocity.x - terminal.x) * decay, terminal.y + (velocity.y - terminal.y) * decay,
        terminal.z + (velocity.z - terminal.z) * decay};
    return displacement;
}

bool ApplyEdge(std::uint32_t edge, Vector3& local, Vector3& velocity, const std::array<Vector3, 3>& normals, float restitution)
{
    const bool outside[3] = {std::abs(local.x) > 0.5f, std::abs(local.y) > 0.5f, std::abs(local.z) > 0.5f};

    if(!outside[0] && !outside[1] && !outside[2])
    {
        return true;
    }

    // Kill, and Fold until MP3.
    if(edge == 0 || edge == 2)
    {
        return false;
    }

    if(edge == 3)
    {
        for(int axis = 0; axis < 3; ++axis)
        {
            float& value = Component(local, axis);
            // HLSL round(): halves away from zero.
            value -= std::round(value);
        }

        return true;
    }

    for(int axis = 0; axis < 3; ++axis)
    {
        if(!outside[axis])
        {
            continue;
        }

        float& value = Component(local, axis);
        const float side = value > 0.0f ? 1.0f : -1.0f;
        value = side * 0.4999f;
        const Vector3 normal{normals[axis].x * side, normals[axis].y * side, normals[axis].z * side};
        const float speed = Dot(velocity, normal);

        if(speed > 0.0f)
        {
            const float scale = (1.0f + restitution) * speed;
            velocity = {velocity.x - scale * normal.x, velocity.y - scale * normal.y, velocity.z - scale * normal.z};
        }
    }

    return true;
}

std::uint32_t AdvanceSpawnClock(SpawnClock& clock, float deltaSeconds, float rate, std::uint32_t burstCount, float burstInterval,
    float rateCap)
{
    if(!(deltaSeconds > 0.0f))
    {
        return 0;
    }

    double count = 0.0;
    clock.accumulated += static_cast<double>((std::max)(rate, 0.0f)) * deltaSeconds;
    const double whole = std::floor(clock.accumulated);
    clock.accumulated -= whole;
    count += whole;

    if(burstCount > 0)
    {
        if(!clock.started)
        {
            // The first burst as the emitter starts; later ones every interval (none with interval 0).
            count += burstCount;
            clock.burstTimer = 0.0;
        }
        else if(burstInterval > 0.0f)
        {
            clock.burstTimer += deltaSeconds;

            while(clock.burstTimer >= burstInterval)
            {
                clock.burstTimer -= burstInterval;
                count += burstCount;
            }
        }
    }

    clock.started = true;
    // The spawn-rate cap: at most rateCap x dt this frame (rounded, and at least one while the cap allows any).
    const double allowed = static_cast<double>((std::max)(rateCap, 0.0f)) * deltaSeconds;
    const double cap = rateCap > 0.0f ? (std::max)(std::floor(allowed + 0.5), 1.0) : 0.0;
    return static_cast<std::uint32_t>((std::min)(count, (std::min)(cap, 65536.0)));
}

namespace
{
// The CIE 1931 2-degree observer: Wyman, Sloan and Shirley (2013), multi-lobe piecewise Gaussian fit (wavelength in nm).
double Lobe(double wavelength, double mean, double below, double above)
{
    const double t = (wavelength - mean) / (wavelength < mean ? below : above);
    return std::exp(-0.5 * t * t);
}

std::array<double, 3> Observer(double wavelength)
{
    const double x = 1.056 * Lobe(wavelength, 599.8, 37.9, 31.0) + 0.362 * Lobe(wavelength, 442.0, 16.0, 26.7) -
        0.065 * Lobe(wavelength, 501.1, 20.4, 26.2);
    const double y = 0.821 * Lobe(wavelength, 568.8, 46.9, 40.5) + 0.286 * Lobe(wavelength, 530.9, 16.3, 31.1);
    const double z = 1.217 * Lobe(wavelength, 437.0, 11.8, 36.0) + 0.681 * Lobe(wavelength, 459.0, 26.0, 13.8);
    return {x, y, z};
}

// XYZ (D65) to linear Rec.709 and to linear Rec.2020, and back.
constexpr double XyzToRec709[3][3] = {{3.2404542, -1.5371385, -0.4985314}, {-0.9692660, 1.8760108, 0.0415560},
    {0.0556434, -0.2040259, 1.0572252}};
constexpr double XyzToRec2020[3][3] = {{1.7166512, -0.3556708, -0.2533663}, {-0.6666844, 1.6164812, 0.0157685},
    {0.0176399, -0.0427706, 0.9421031}};
constexpr double Rec709ToXyz[3][3] = {{0.4124564, 0.3575761, 0.1804375}, {0.2126729, 0.7151522, 0.0721750},
    {0.0193339, 0.1191920, 0.9503041}};
constexpr double Rec2020ToXyz[3][3] = {{0.6369580, 0.1446169, 0.1688810}, {0.2627002, 0.6779981, 0.0593017},
    {0.0000000, 0.0280727, 1.0609851}};
}

std::array<double, 3> BlackbodyXyz(double temperature)
{
    constexpr double PlanckConstant = 6.62607015e-34;
    constexpr double LightSpeed = 2.99792458e8;
    constexpr double Boltzmann = 1.380649e-23;
    constexpr double LuminousEfficacy = 683.0;
    std::array<double, 3> xyz = {0.0, 0.0, 0.0};

    if(!(temperature > 0.0))
    {
        return xyz;
    }

    // 360-830 nm in 1 nm steps; B in W / (sr m^2 m), times 1e-9 per nm.
    for(int step = 360; step <= 830; ++step)
    {
        const double wavelength = static_cast<double>(step);
        const double metres = wavelength * 1.0e-9;
        const double exponent = PlanckConstant * LightSpeed / (metres * Boltzmann * temperature);
        const double radiance = exponent > 700.0 ? 0.0 :
            2.0 * PlanckConstant * LightSpeed * LightSpeed / (std::pow(metres, 5.0) * std::expm1(exponent)) * 1.0e-9;
        const std::array<double, 3> observer = Observer(wavelength);

        xyz[1] += LuminousEfficacy * radiance * observer[1];
    }

    // The chromaticity: Krystek's (1985) rational fit of the Planckian locus (1000-15000 K; within 3e-4 of the locus), held at its
    // ends outside them. The multi-lobe fit's x lobe falls off too early in the deep red (0.015 off at 1000 K); its y lobe, the
    // luminance, stays within 1%.
    const double t = std::clamp(temperature, 1000.0, 15000.0);
    const double u = (0.860117757 + 1.54118254e-4 * t + 1.28641212e-7 * t * t) / (1.0 + 8.42420235e-4 * t + 7.08145163e-7 * t * t);
    const double v = (0.317398726 + 4.22806245e-5 * t + 4.20481691e-8 * t * t) / (1.0 - 2.89741816e-5 * t + 1.61456053e-7 * t * t);
    const double denominator = 2.0 * u - 8.0 * v + 4.0;
    const double x = 3.0 * u / denominator;
    const double y = 2.0 * v / denominator;
    xyz[0] = xyz[1] * x / y;
    xyz[2] = xyz[1] * (1.0 - x - y) / y;
    return xyz;
}

std::array<float, 3> BlackbodyRgb(double temperature, bool rec2020)
{
    const std::array<double, 3> xyz = BlackbodyXyz(temperature);
    const auto& matrix = rec2020 ? XyzToRec2020 : XyzToRec709;
    const auto& back = rec2020 ? Rec2020ToXyz : Rec709ToXyz;
    double rgb[3];

    for(int row = 0; row < 3; ++row)
    {
        rgb[row] = (std::max)(matrix[row][0] * xyz[0] + matrix[row][1] * xyz[1] + matrix[row][2] * xyz[2], 0.0);
    }

    // Out of gamut: the clipped color is rescaled to the true luminance.
    const double luminance = back[1][0] * rgb[0] + back[1][1] * rgb[1] + back[1][2] * rgb[2];
    const double scale = luminance > 0.0 ? xyz[1] / luminance : 0.0;
    return {static_cast<float>(rgb[0] * scale), static_cast<float>(rgb[1] * scale), static_cast<float>(rgb[2] * scale)};
}

std::vector<float> BlackbodyTable(bool rec2020)
{
    std::vector<float> table(std::size_t(MatterGpu::BlackbodyEntries) * 4, 0.0f);
    const double step = (MatterGpu::BlackbodyMaximum - MatterGpu::BlackbodyMinimum) / double(MatterGpu::BlackbodyEntries - 1);

    for(std::uint32_t entry = 0; entry < MatterGpu::BlackbodyEntries; ++entry)
    {
        const double temperature = MatterGpu::BlackbodyMinimum + step * entry;
        const std::array<float, 3> rgb = BlackbodyRgb(temperature, rec2020);
        table[entry * 4 + 0] = rgb[0];
        table[entry * 4 + 1] = rgb[1];
        table[entry * 4 + 2] = rgb[2];
        table[entry * 4 + 3] = static_cast<float>(BlackbodyXyz(temperature)[1]);
    }

    // Nothing glows at the table's floor (it fades in from 0 over the first step).
    table[0] = table[1] = table[2] = table[3] = 0.0f;
    return table;
}

std::array<float, 3> SampleBlackbody(const std::vector<float>& table, float temperature)
{
    const float position = (temperature - MatterGpu::BlackbodyMinimum) / (MatterGpu::BlackbodyMaximum - MatterGpu::BlackbodyMinimum) *
        float(MatterGpu::BlackbodyEntries - 1);

    if(!(position > 0.0f) || table.size() < std::size_t(MatterGpu::BlackbodyEntries) * 4)
    {
        return {0.0f, 0.0f, 0.0f};
    }

    const float clamped = (std::min)(position, float(MatterGpu::BlackbodyEntries - 1));
    const std::uint32_t low = (std::min)(static_cast<std::uint32_t>(clamped), MatterGpu::BlackbodyEntries - 2);
    const float t = clamped - float(low);
    return {table[low * 4] + (table[low * 4 + 4] - table[low * 4]) * t, table[low * 4 + 1] + (table[low * 4 + 5] - table[low * 4 + 1]) * t,
        table[low * 4 + 2] + (table[low * 4 + 6] - table[low * 4 + 2]) * t};
}

std::array<double, 2> Chromaticity(const std::array<double, 3>& xyz)
{
    const double sum = xyz[0] + xyz[1] + xyz[2];
    return sum > 0.0 ? std::array<double, 2>{xyz[0] / sum, xyz[1] / sum} : std::array<double, 2>{0.0, 0.0};
}

std::array<double, 2> RgbChromaticity(const std::array<float, 3>& rgb, bool rec2020)
{
    const auto& back = rec2020 ? Rec2020ToXyz : Rec709ToXyz;
    std::array<double, 3> xyz;

    for(int row = 0; row < 3; ++row)
    {
        xyz[row] = back[row][0] * rgb[0] + back[row][1] * rgb[1] + back[row][2] * rgb[2];
    }

    return Chromaticity(xyz);
}

float Phase(std::uint32_t phaseClass, float g, float cosine)
{
    constexpr float InverseFourPi = 1.0f / (4.0f * Pi);

    if(phaseClass == MatterPhase::Isotropic)
    {
        return InverseFourPi;
    }

    if(phaseClass == MatterPhase::HenyeyGreenstein)
    {
        // The scattering angle runs from the light's travel direction (-toLight) to the camera: cos = -cosine.
        const float a = std::clamp(g, -0.99f, 0.99f);
        const float denominator = 1.0f + a * a + 2.0f * a * cosine;
        return InverseFourPi * (1.0f - a * a) / (denominator * std::sqrt(denominator));
    }

    // A Lambertian sphere (phase angle alpha between the light and the camera as seen from the particle): 2 / (3 pi^2) (sin alpha +
    // (pi - alpha) cos alpha); fully lit (alpha 0) it is 2 / (3 pi), a matte disc's mean radiance per unit irradiance and albedo.
    const float c = std::clamp(cosine, -1.0f, 1.0f);
    const float alpha = std::acos(c);
    return 2.0f / (3.0f * Pi * Pi) * (std::sqrt((std::max)(1.0f - c * c, 0.0f)) + (Pi - alpha) * c);
}

double ExpectedAerosolMass(float radiusMinimum, float radiusMaximum, float aerosolRadius, float density)
{
    // Log-uniform radius: pdf 1 / (r ln(b / a)), so E[r^3 ; r < c] = (min(b, c)^3 - a^3) / (3 ln(b / a)); equal bounds: a^3 or 0.
    const double a = (std::max)(static_cast<double>(radiusMinimum), 1.0e-9);
    const double b = (std::max)(static_cast<double>(radiusMaximum), a);
    const double c = static_cast<double>(aerosolRadius);
    const double rho = (std::max)(static_cast<double>(density), 0.1);
    constexpr double FourThirdsPi = 4.18879020478639;

    if(c <= a)
    {
        return 0.0;
    }

    const double cube = b - a < 1.0e-12 * b ? a * a * a : (std::pow((std::min)(b, c), 3.0) - a * a * a) / (3.0 * std::log(b / a));
    return FourThirdsPi * rho * cube;
}

float StreakPixels(float pixelsPerSecond, float shutterAngleDegrees, float frameSeconds)
{
    return std::abs(pixelsPerSecond) * std::clamp(shutterAngleDegrees, 0.0f, 360.0f) / 360.0f * (std::max)(frameSeconds, 0.0f);
}

float StreakOpacity(float radiusPixels, float streakPixels)
{
    const float width = 2.0f * (std::max)(radiusPixels, 1.0e-4f);
    return width / (width + (std::max)(streakPixels, 0.0f));
}

DrawnSize MinimumSize(float radiusPixels, float minimumPixels, float readability)
{
    DrawnSize size;

    if(radiusPixels < minimumPixels)
    {
        size.radiusScale = minimumPixels / (std::max)(radiusPixels, 1.0e-4f);
        size.opacityScale = (std::max)(1.0f / (size.radiusScale * size.radiusScale), readability);
    }

    return size;
}

bool IsAerosol(float radius, float aerosolRadius)
{
    return aerosolRadius > 0.0f && radius < aerosolRadius;
}

float AerosolQuantity(float massKg, float foldDensityPerKg)
{
    return (std::max)(massKg, 0.0f) * (std::max)(foldDensityPerKg, 0.0f);
}

float AerosolCellDensity(float quantity, float cellSize, std::uint32_t fluidSubcells)
{
    if(fluidSubcells == 0 || !(cellSize > 0.0f))
    {
        return 0.0f;
    }

    return quantity / (cellSize * cellSize * cellSize * (static_cast<float>((std::min)(fluidSubcells, 64u)) / 64.0f));
}

std::uint32_t AerosolCellKey(std::int32_t x, std::int32_t y, std::int32_t z)
{
    return (static_cast<std::uint32_t>(x) & 1023u) | ((static_cast<std::uint32_t>(y) & 1023u) << 10u) |
        ((static_cast<std::uint32_t>(z) & 1023u) << 20u) | (1u << 30u);
}

std::array<std::int32_t, 3> AerosolKeyCell(std::uint32_t key, const std::array<std::int32_t, 3>& minimum)
{
    std::array<std::int32_t, 3> cell{};

    for(int axis = 0; axis < 3; ++axis)
    {
        const std::uint32_t wrapped = (key >> (10u * static_cast<std::uint32_t>(axis))) & 1023u;
        cell[axis] = minimum[axis] + static_cast<std::int32_t>((wrapped - static_cast<std::uint32_t>(minimum[axis])) & 1023u);
    }

    return cell;
}

float GlintSpawnProbability(float density, float sunVisibility)
{
    if(!(density > 0.0f))
    {
        return 0.0f;
    }

    const float light = (std::max)(std::clamp(sunVisibility, 0.0f, 1.0f), GlintShadeFloor);
    return (1.0f - std::exp(-density / GlintDensityScale)) * light;
}

MatterSubstanceGpu GlintSubstance(const MatterSubstanceGpu& parent)
{
    MatterSubstanceGpu glint = parent;
    glint.features = 0u;
    glint.lifetime = GlintLifetime;
    glint.response = 0u;
    glint.burnRate = 0.0f;
    glint.frozenRow = MatterGpu::NoRow;
    glint.meltedRow = MatterGpu::NoRow;
    glint.productRow = MatterGpu::NoRow;
    glint.liquid = 0u;
    glint.streak = 0u;
    glint.lens = 0u;
    glint.phase = MatterPhase::HenyeyGreenstein;
    glint.phaseG = 0.9f;
    glint.aerosolRadius = 0.0f;
    glint.foldDensityPerKg = 0.0f;
    glint.glintRow = MatterGpu::NoRow;
    glint.glint = 1u;
    glint.importanceWeight = 0.0f;
    return glint;
}

float RainSlope(float mmPerHour)
{
    return 4.1f * std::pow((std::max)(mmPerHour, 0.01f), -0.21f) * 1000.0f;
}

float RainTerminalSpeed(float diameter)
{
    return (std::max)(9.65f - 10.3f * std::exp(-0.6f * diameter * 1000.0f), 0.0f);
}

float SnowWetness(float temperature)
{
    return std::clamp((temperature - 270.15f) / 4.0f, 0.0f, 1.0f);
}

float SnowSlope(float mmPerHour, float wetness)
{
    const float melted = 2.55f * std::pow((std::max)(mmPerHour, 0.01f), -0.48f) * 1000.0f;
    return melted / (3.0f + 1.5f * std::clamp(wetness, 0.0f, 1.0f));
}

float SnowTerminalSpeed(float diameter, float wetness)
{
    const float millimetres = (std::max)(diameter * 1000.0f, 0.01f);
    const float dry = 0.8f * std::pow(millimetres, 0.16f);
    const float wet = 1.7f * std::pow(millimetres, 0.2f);
    const float w = std::clamp(wetness, 0.0f, 1.0f);
    return dry + (wet - dry) * w;
}

float PrecipitationSpeed(Precipitation kind, float diameter, float wetness)
{
    return kind == Precipitation::Snow ? SnowTerminalSpeed(diameter, wetness) : RainTerminalSpeed(diameter);
}

PrecipitationSpawn DescribePrecipitation(Precipitation kind, float mmPerHour, float temperature, float density)
{
    PrecipitationSpawn spawn;

    if(kind == Precipitation::None || !(mmPerHour > 0.0f) || !(density > 0.0f))
    {
        return spawn;
    }

    spawn.kind = kind;
    spawn.mmPerHour = mmPerHour;
    const bool snow = kind == Precipitation::Snow;
    spawn.wetness = snow ? SnowWetness(temperature) : 0.0f;
    spawn.slope = snow ? SnowSlope(mmPerHour, spawn.wetness) : RainSlope(mmPerHour);
    spawn.diameterMinimum = snow ? SnowDiameterMinimum : RainDiameterMinimum;
    spawn.diameterMaximum = snow ? SnowDiameterMaximum : RainDiameterMaximum;
    spawn.speedMaximum = PrecipitationSpeed(kind, spawn.diameterMaximum, spawn.wetness);

    // Simpson's rule over the diameter range for the unnormalized N(D) = exp(-Lambda D): count, flux and mass flux.
    constexpr int Intervals = 512;
    const double step = double(spawn.diameterMaximum - spawn.diameterMinimum) / Intervals;
    double count = 0.0;
    double flux = 0.0;
    double mass = 0.0;

    for(int i = 0; i <= Intervals; ++i)
    {
        const double diameter = double(spawn.diameterMinimum) + step * i;
        const double weight = (i == 0 || i == Intervals) ? 1.0 : (i % 2 == 1 ? 4.0 : 2.0);
        const double n = std::exp(-double(spawn.slope) * diameter);
        const double v = PrecipitationSpeed(kind, float(diameter), spawn.wetness);
        count += weight * n;
        flux += weight * n * v;
        mass += weight * n * v * double(density) * double(Pi) / 6.0 * diameter * diameter * diameter;
    }

    count *= step / 3.0;
    flux *= step / 3.0;
    mass *= step / 3.0;

    if(!(mass > 0.0))
    {
        return PrecipitationSpawn{};
    }

    const double n0 = double(mmPerHour) / 3600.0 / mass;
    spawn.flux = n0 * flux;
    spawn.concentration = n0 * count;
    spawn.meanSpeed = count > 0.0 ? float(flux / count) : 0.0f;
    return spawn;
}

float WeatherSpawnWeight(float distance)
{
    return distance <= WeatherNearRange ? 1.0f : (WeatherNearRange / distance) * (WeatherNearRange / distance);
}

float MeanWeatherSpawnWeight(float halfX, float halfZ)
{
    // The midpoint rule over a 128 x 128 grid of the face.
    constexpr int Cells = 128;
    double sum = 0.0;

    for(int i = 0; i < Cells; ++i)
    {
        for(int j = 0; j < Cells; ++j)
        {
            const float x = ((i + 0.5f) / Cells * 2.0f - 1.0f) * halfX;
            const float z = ((j + 0.5f) / Cells * 2.0f - 1.0f) * halfZ;
            sum += WeatherSpawnWeight(std::sqrt(x * x + z * z));
        }
    }

    return float(sum / (Cells * Cells));
}

ImpactSprayPlan ImpactSpray(float speed, float area)
{
    ImpactSprayPlan plan;

    if(!(speed >= ImpactSprayMinimumSpeed) || !(area > 0.0f) || !std::isfinite(area))
    {
        return plan;
    }

    const float clamped = (std::min)(speed, ImpactSprayMaximumSpeed);
    plan.massKg = ImpactSprayShare * 1000.0f * (std::min)(area, 100.0f) * clamped * ImpactSprayTime;
    plan.parcels = static_cast<std::uint32_t>(std::clamp(std::ceil(plan.massKg / ImpactSprayParcelMass), 1.0f,
        float(ImpactSprayMaximumParcels)));
    plan.speedMinimum = 0.2f * clamped;
    plan.speedMaximum = 0.8f * clamped;
    return plan;
}

WeatherPlan PlanWeather(const PrecipitationSpawn& spawn, std::uint32_t capacity, float fallHeight)
{
    WeatherPlan plan;

    if(spawn.kind == Precipitation::None || !(spawn.flux > 0.0) || !(spawn.meanSpeed > 0.0f) || capacity == 0)
    {
        return plan;
    }

    const float heavy = spawn.kind == Precipitation::Snow ? HeavySnow : HeavyRain;
    const float share = std::clamp(std::sqrt(spawn.mmPerHour / heavy), WeatherMinimumShare, 1.0f);
    plan.target = static_cast<std::uint32_t>(WeatherBudgetShare * share * float(capacity));
    const double area = double(WeatherVolumeSize[0]) * double(WeatherVolumeSize[2]);
    const double weight = MeanWeatherSpawnWeight(0.5f * WeatherVolumeSize[0], 0.5f * WeatherVolumeSize[2]);
    const double real = spawn.flux * area * weight;
    // Steady count = particles a second x the mean time a drop falls (fallHeight / mean speed); never more particles than real drops.
    plan.particlesPerSecond = (std::min)(double(plan.target) * spawn.meanSpeed / (std::max)(fallHeight, 1.0f), real);
    plan.threadsPerSecond = plan.particlesPerSecond / weight;
    plan.realPerThread = plan.particlesPerSecond > 0.0 ? real / plan.particlesPerSecond : 1.0;
    return plan;
}
}
