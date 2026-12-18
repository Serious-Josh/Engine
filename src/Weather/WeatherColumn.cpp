#include "Weather/WeatherColumn.h"

#include "Weather/WeatherThermo.h"

#include <algorithm>
#include <cmath>

namespace Weather
{
    using namespace Thermo;

    namespace
    {
        // Atmosphere follow-up: the column physics runs for every column of every step (millions of times per new game). Its per-level
        // arrays are per-thread scratch, sized once and zeroed for each use, so the pool does not queue on the heap (and, in Debug, on
        // the iterator-debugging lock that every new vector takes).
        std::vector<double>& Zeroed(std::vector<double>& values, std::size_t count)
        {
            if(values.size() != count)
            {
                values.resize(count);
            }

            std::fill_n(values.data(), count, 0.0);
            return values;
        }

        constexpr double Karman = 0.4;
        // Shortwave: Rayleigh/aerosol reflection at the top, water-vapour absorption per kg/m^2 of slant path, the cloud's
        // asymmetry and effective radii (liquid 10 um, ice 30 um).
        constexpr double ClearReflection = 0.06;
        constexpr double VaporAbsorption = 0.004;
        constexpr double CloudAsymmetry = 0.85;
        constexpr double LiquidRadius = 10.0e-6;
        constexpr double IceRadius = 30.0e-6;
        // Longwave: the window band's share of the Planck emission, the bands' vapour and well-mixed (CO2, O3) optical depths and
        // the cloud's mass absorption (per kg/m^2), the diffusivity factor.
        constexpr double WindowShare = 0.25;
        constexpr double BandVapor = 0.16;
        constexpr double BandMixed = 1.6;
        constexpr double WindowVapor = 0.012;
        constexpr double WindowMixed = 0.05;
        constexpr double CloudAbsorption = 100.0;
        constexpr double Diffusivity = 1.66;
        // Surface: skin heat capacity (J/m^2/K) and its coupling to the deep soil (W/m^2/K), the deep soil's response time, the slab
        // ocean's mixed layer (m) and relaxation (s).
        constexpr double SkinCapacity = 2.0e5;
        constexpr double SoilCoupling = 14.5;
        constexpr double DeepSoilTime = 5.0 * 86400.0;
        constexpr double SlabDepth = 50.0;
        constexpr double SlabRelaxation = 60.0 * 86400.0;
        // Snow: water equivalent for full cover (mm) and its albedo; the surface water film's capacity (mm) and drainage (mm/s).
        constexpr double SnowFullCover = 10.0;
        constexpr double SnowAlbedo = 0.75;
        constexpr double FilmCapacity = 1.0;
        constexpr double FilmDrainage = 1.0 / 3600.0;
        // Mixing time scales (s).
        constexpr double StableMixing = 7200.0;
        constexpr double MinimumConvectiveMixing = 120.0;
        constexpr double ConvectiveMixingShare = 0.25;
        // Cloud evaporation time scale (s) at the critical humidity.
        constexpr double CloudEvaporationTime = 1800.0;
        // Fog droplets' deposition velocity at the ground (m/s).
        constexpr double FogDeposition = 0.03;
        // Cloud ice's settling speed (m/s).
        constexpr double IceFallSpeed = 0.5;
        // A5: ice cloud cover is diagnosed from humidity above this pressure (Pa) even where the grid holds no ice.
        constexpr double IceCloudPressure = 50000.0;
        // ns-front: below this temperature (K, -5 C) supercooled cloud feeds snow (the Bergeron-Findeisen process).
        constexpr double BergeronTemperature = 268.0;

        double Square(double value)
        {
            return value * value;
        }

        double KindAlbedo(const Surface& surface, double cosZenith)
        {
            switch(surface.kind)
            {
            case SurfaceKind::Sea:
                // Fresnel-like rise at low sun.
                return std::clamp(0.026 / (std::pow((std::max)(cosZenith, 0.05), 1.7) + 0.065) + 0.15 * (cosZenith - 0.1) *
                    (cosZenith - 0.5) * (cosZenith - 1.0), 0.03, 0.5);
            case SurfaceKind::Ice:
                return 0.6;
            default:
                return surface.albedo;
            }
        }

        // Standing water beyond the film's limit soaks into the soil; soil beyond its capacity runs off. Returns the runoff (mm).
        double SpillSurfaceWater(Surface& surface)
        {
            const double overflow = (std::max)(surface.surfaceWater - 5.0 * FilmCapacity, 0.0);
            surface.surfaceWater -= overflow;
            surface.soilMoisture += overflow;
            const double runoff = (std::max)(surface.soilMoisture - surface.soilCapacity, 0.0);
            surface.soilMoisture -= runoff;
            return runoff;
        }

        double SnowCover(const Surface& surface)
        {
            return surface.kind == SurfaceKind::Sea ? 0.0 : std::clamp(surface.snowWater / SnowFullCover, 0.0, 1.0);
        }

        double SurfaceAlbedo(const Surface& surface, double cosZenith)
        {
            const double base = KindAlbedo(surface, cosZenith);
            // Snow under a forest canopy brightens it less.
            const double snow = surface.kind == SurfaceKind::Forest ? 0.35 : SnowAlbedo;
            return base + ((std::max)(snow, base) - base) * SnowCover(surface);
        }

        // Evaporation efficiency (0-1) of the surface.
        double EvaporationEfficiency(const Surface& surface)
        {
            if(surface.kind == SurfaceKind::Sea || surface.kind == SurfaceKind::Ice || surface.snowWater > 0.0 || surface.surfaceWater > 0.0)
            {
                return 1.0;
            }

            const double soil = std::clamp(surface.soilMoisture / (0.75 * surface.soilCapacity), 0.0, 1.0);
            return surface.kind == SurfaceKind::Urban ? 0.3 * soil : soil;
        }
    }

    VerticalGrid VerticalGrid::Stretched(int levels, double topPressure, double stretch)
    {
        VerticalGrid grid;
        grid.topPressure = topPressure;
        grid.sigmaHalf.resize(std::size_t(levels) + 1);

        for(int k = 0; k <= levels; ++k)
        {
            const double eta = double(k) / double(levels);
            grid.sigmaHalf[std::size_t(k)] = 1.0 - std::pow(1.0 - eta, stretch);
        }

        grid.sigmaHalf.front() = 0.0;
        grid.sigmaHalf.back() = 1.0;
        return grid;
    }

    void Column::Resize(int levels)
    {
        for(std::vector<double>* field : {&theta, &vapor, &cloud, &rain, &snow, &u, &v})
        {
            field->assign(std::size_t(levels), 0.0);
        }
    }

    ColumnPhysics::ColumnPhysics(const VerticalGrid& grid, const ColumnParameters& parameters) :
        m_grid(grid), m_parameters(parameters)
    {
    }

    void ColumnPhysics::Measure(const Column& column, const Surface& surface, Geometry& geometry) const
    {
        const int levels = m_grid.Levels();
        const std::size_t count = std::size_t(levels);
        geometry.pressureHalf.resize(count + 1);
        geometry.heightHalf.resize(count + 1);
        geometry.pressure.resize(count);
        geometry.temperature.resize(count);
        geometry.height.resize(count);
        geometry.mass.resize(count);

        for(std::size_t k = 0; k <= count; ++k)
        {
            geometry.pressureHalf[k] = m_grid.topPressure + m_grid.sigmaHalf[k] * (column.surfacePressure - m_grid.topPressure);
        }

        for(std::size_t k = 0; k < count; ++k)
        {
            geometry.pressure[k] = 0.5 * (geometry.pressureHalf[k] + geometry.pressureHalf[k + 1]);
            geometry.mass[k] = (geometry.pressureHalf[k + 1] - geometry.pressureHalf[k]) / Gravity;
            geometry.temperature[k] = TemperatureFromTheta(column.theta[k], geometry.pressure[k]);
        }

        geometry.heightHalf[count] = surface.elevation;

        for(std::size_t index = count; index-- > 0;)
        {
            const double virtualTemperature = VirtualTemperature(geometry.temperature[index], column.vapor[index],
                column.cloud[index] + column.rain[index] + column.snow[index]);
            const double scale = DryGasConstant * virtualTemperature / Gravity;
            geometry.height[index] = geometry.heightHalf[index + 1] + scale * std::log(geometry.pressureHalf[index + 1] /
                geometry.pressure[index]);
            geometry.heightHalf[index] = geometry.heightHalf[index + 1] + scale * std::log(geometry.pressureHalf[index + 1] /
                geometry.pressureHalf[index]);
        }
    }

    double ColumnPhysics::ColumnWater(const Column& column) const
    {
        double water = 0.0;
        const int levels = m_grid.Levels();

        for(int k = 0; k < levels; ++k)
        {
            const double mass = (m_grid.sigmaHalf[std::size_t(k) + 1] - m_grid.sigmaHalf[std::size_t(k)]) *
                (column.surfacePressure - m_grid.topPressure) / Gravity;
            water += mass * (column.vapor[std::size_t(k)] + column.cloud[std::size_t(k)] + column.rain[std::size_t(k)] +
                column.snow[std::size_t(k)]);
        }

        return water;
    }

    double ColumnPhysics::ColumnEnergy(const Column& column, const Surface& surface) const
    {
        thread_local Geometry geometry;
        Measure(column, surface, geometry);
        double energy = 0.0;

        for(std::size_t k = 0; k < geometry.mass.size(); ++k)
        {
            const double temperature = geometry.temperature[k];
            const double ice = IceFraction(temperature) * column.cloud[k] + column.snow[k];
            energy += geometry.mass[k] * (HeatCapacity * temperature + LatentVaporization * column.vapor[k] - LatentFusion * ice);
        }

        return energy;
    }

    ColumnPhysics::Parcel ColumnPhysics::LiftParcel(double temperature, double vapor, double pressure, double height,
        const std::vector<double>& levelPressure, const std::vector<double>& levelHeight, const std::vector<double>& levelTemperature,
        const std::vector<double>& levelVapor)
    {
        Parcel parcel;
        double lclTemperature = 0.0;
        double lclPressure = 0.0;
        LiftingCondensationLevel(temperature, vapor, pressure, lclTemperature, lclPressure);
        const double lclHeight = height + HeatCapacity * (temperature - lclTemperature) / Gravity;
        parcel.lclHeight = lclHeight;
        const double lclMse = HeatCapacity * lclTemperature + Gravity * lclHeight + LatentHeat(lclTemperature) *
            SaturationMixingRatio(lclTemperature, lclPressure);

        // Buoyancy at each level above the start (levels are top to bottom: walk upward from the bottom).
        double previousHeight = height;
        double previousBuoyancy = 0.0;
        double guess = lclTemperature;
        bool positiveSeen = false;
        double negativeArea = 0.0;

        for(std::size_t index = levelPressure.size(); index-- > 0;)
        {
            if(levelHeight[index] <= height + 1.0e-6)
            {
                continue;
            }

            double parcelTemperature = 0.0;
            double parcelVapor = vapor;

            if(levelPressure[index] >= lclPressure)
            {
                parcelTemperature = temperature * std::pow(levelPressure[index] / pressure, Kappa);
            }
            else
            {
                parcelTemperature = SaturatedTemperatureFromMse(lclMse, levelHeight[index], levelPressure[index], guess);
                guess = parcelTemperature;
                parcelVapor = SaturationMixingRatio(parcelTemperature, levelPressure[index]);
            }

            const double environment = VirtualTemperature(levelTemperature[index], levelVapor[index]);
            const double buoyancy = Gravity * (VirtualTemperature(parcelTemperature, parcelVapor) - environment) / environment;
            const double layer = levelHeight[index] - previousHeight;

            // The area between the two levels, split where the buoyancy changes sign.
            if(buoyancy > 0.0 && previousBuoyancy <= 0.0)
            {
                const double fraction = previousBuoyancy < 0.0 ? -previousBuoyancy / (buoyancy - previousBuoyancy) : 0.0;
                const double crossing = previousHeight + fraction * layer;

                if(!positiveSeen && levelHeight[index] >= lclHeight)
                {
                    parcel.lfcHeight = (std::max)(crossing, lclHeight);
                    parcel.cin = negativeArea + 0.5 * previousBuoyancy * fraction * layer;
                    positiveSeen = true;
                }

                if(positiveSeen)
                {
                    parcel.cape += 0.5 * buoyancy * (1.0 - fraction) * layer;
                }
                else
                {
                    negativeArea += 0.5 * previousBuoyancy * fraction * layer;
                }
            }
            else if(buoyancy <= 0.0 && previousBuoyancy > 0.0)
            {
                const double fraction = previousBuoyancy / (previousBuoyancy - buoyancy);

                if(positiveSeen)
                {
                    parcel.cape += 0.5 * previousBuoyancy * fraction * layer;
                    parcel.equilibriumHeight = previousHeight + fraction * layer;
                    parcel.equilibriumTemperature = levelTemperature[index];
                }

                negativeArea += 0.5 * buoyancy * (1.0 - fraction) * layer;
            }
            else if(buoyancy > 0.0)
            {
                if(positiveSeen)
                {
                    parcel.cape += 0.5 * (buoyancy + previousBuoyancy) * layer;
                }
            }
            else if(!positiveSeen)
            {
                negativeArea += 0.5 * (buoyancy + previousBuoyancy) * layer;
            }

            previousHeight = levelHeight[index];
            previousBuoyancy = buoyancy;
        }

        // Still buoyant at the top: the top is its equilibrium level.
        if(positiveSeen && previousBuoyancy > 0.0)
        {
            parcel.equilibriumHeight = previousHeight;
            parcel.equilibriumTemperature = levelTemperature.front();
        }

        parcel.cin = positiveSeen ? -(std::min)(parcel.cin, 0.0) : 0.0;
        return parcel;
    }

    void ColumnPhysics::Step(Column& column, Surface& surface, const Sunlight& sun, double dt, ColumnDiagnostics& diagnostics) const
    {
        thread_local Geometry geometry;
        Measure(column, surface, geometry);
        diagnostics.surfaceRain = 0.0;
        diagnostics.surfaceSnow = 0.0;
        diagnostics.runoff = 0.0;
        diagnostics.convectiveMassFlux = 0.0;
        diagnostics.convectivePrecipitation = 0.0;
        diagnostics.deepConvection = false;
        double surfaceShortwave = 0.0;
        double surfaceLongwaveDown = 0.0;

        if(m_parameters.radiation)
        {
            Radiation(column, surface, geometry, sun, dt, diagnostics, surfaceShortwave, surfaceLongwaveDown);
        }

        if(m_parameters.surface || m_parameters.boundaryLayer)
        {
            Measure(column, surface, geometry);
            SurfaceAndBoundaryLayer(column, surface, geometry, dt, surfaceShortwave, surfaceLongwaveDown, diagnostics);
        }

        if(m_parameters.convection)
        {
            Measure(column, surface, geometry);
            Convection(column, geometry, surface, dt, diagnostics);
        }

        if(m_parameters.microphysics)
        {
            Measure(column, surface, geometry);
            Microphysics(column, surface, geometry, dt, diagnostics);
        }

        Measure(column, surface, geometry);
        Diagnostics(column, surface, geometry, diagnostics);
    }

    void ColumnPhysics::Diagnose(const Column& column, const Surface& surface, ColumnDiagnostics& diagnostics) const
    {
        Geometry geometry;
        Measure(column, surface, geometry);
        Diagnostics(column, surface, geometry, diagnostics);
    }

    // ---- 1. Radiation -------------------------------------------------------------------------------------------------------------

    void ColumnPhysics::Radiation(Column& column, Surface& surface, const Geometry& geometry, const Sunlight& sun, double dt,
        ColumnDiagnostics& diagnostics, double& surfaceShortwave, double& surfaceLongwaveDown) const
    {
        const std::size_t levels = geometry.mass.size();
        thread_local std::vector<double> heatingScratch;
        thread_local std::vector<double> coverScratch;
        thread_local std::vector<double> cloudPathScratch;
        std::vector<double>& heating = Zeroed(heatingScratch, levels);
        std::vector<double>& cover = Zeroed(coverScratch, levels);
        std::vector<double>& cloudPath = Zeroed(cloudPathScratch, levels);

        for(std::size_t k = 0; k < levels; ++k)
        {
            const double condensate = column.cloud[k];

            if(condensate > 1.0e-7)
            {
                cover[k] = LevelCover(column, geometry, k, diagnostics, false);
                // In-cloud condensate path (kg/m^2).
                cloudPath[k] = geometry.mass[k] * condensate / cover[k];
            }
        }

        // Shortwave: down through the layers, reflected by the clouds, absorbed by vapour and clouds; the surface reflects the rest
        // back up through them once.
        surfaceShortwave = 0.0;
        double absorbed = 0.0;

        if(sun.irradiance > 0.0)
        {
            const double mu = (std::max)(sun.cosZenith, 0.05);
            thread_local std::vector<double> reflectScratch;
            thread_local std::vector<double> absorbScratch;
            std::vector<double>& reflect = Zeroed(reflectScratch, levels);
            std::vector<double>& absorb = Zeroed(absorbScratch, levels);

            for(std::size_t k = 0; k < levels; ++k)
            {
                const double vaporAbsorb = 1.0 - std::exp(-VaporAbsorption * geometry.mass[k] * column.vapor[k] / mu);
                double cloudReflect = 0.0;
                double cloudAbsorb = 0.0;

                if(cover[k] > 0.0)
                {
                    const double ice = IceFraction(geometry.temperature[k]);
                    const double radius = LiquidRadius * (1.0 - ice) + IceRadius * ice;
                    const double depth = 1.5 * cloudPath[k] / (WaterDensity * radius);
                    const double scaled = (1.0 - CloudAsymmetry) * depth;
                    cloudReflect = scaled / (2.0 * mu + scaled);
                    cloudAbsorb = 0.05 * (1.0 - std::exp(-depth / 5.0));
                }

                reflect[k] = cover[k] * cloudReflect;
                absorb[k] = std::clamp(vaporAbsorb + cover[k] * cloudAbsorb, 0.0, 1.0 - reflect[k]);
            }

            double down = sun.irradiance * (1.0 - ClearReflection);

            for(std::size_t k = 0; k < levels; ++k)
            {
                const double taken = down * absorb[k];
                heating[k] += taken;
                absorbed += taken;
                down *= 1.0 - absorb[k] - reflect[k];
            }

            const double albedo = SurfaceAlbedo(surface, mu);
            surfaceShortwave = down * (1.0 - albedo);
            absorbed += surfaceShortwave;
            double up = down * albedo;

            for(std::size_t index = levels; index-- > 0;)
            {
                const double taken = up * absorb[index];
                heating[index] += taken;
                absorbed += taken;
                // What a cloud sends back down reaches the surface once more.
                const double back = up * reflect[index] * (1.0 - albedo);
                surfaceShortwave += back;
                absorbed += back;
                up *= 1.0 - absorb[index] - reflect[index];
            }
        }

        // Longwave: two bands, two streams of gray layers.
        double outgoing = 0.0;
        surfaceLongwaveDown = 0.0;
        const double surfaceTemperature = surface.kind == SurfaceKind::Sea ? surface.seaTemperature : surface.skinTemperature;
        const double surfaceEmission = 0.98 * StefanBoltzmann * std::pow(surfaceTemperature, 4.0);

        for(int band = 0; band < 2; ++band)
        {
            const double share = band == 0 ? 1.0 - WindowShare : WindowShare;
            thread_local std::vector<double> emissivityScratch;
            std::vector<double>& emissivity = Zeroed(emissivityScratch, levels);

            for(std::size_t k = 0; k < levels; ++k)
            {
                const double path = geometry.mass[k] * column.vapor[k];
                const double sigmaThickness = m_grid.sigmaHalf[k + 1] - m_grid.sigmaHalf[k];
                const double clearDepth = band == 0 ? BandVapor * path + BandMixed * sigmaThickness :
                    WindowVapor * path + WindowMixed * sigmaThickness;
                const double clear = 1.0 - std::exp(-Diffusivity * clearDepth);
                const double cloudy = 1.0 - (1.0 - clear) * std::exp(-Diffusivity * CloudAbsorption * cloudPath[k]);
                emissivity[k] = (1.0 - cover[k]) * clear + cover[k] * cloudy;
            }

            thread_local std::vector<double> downwardScratch;
            std::vector<double>& downward = Zeroed(downwardScratch, levels + 1);

            for(std::size_t k = 0; k < levels; ++k)
            {
                const double planck = share * StefanBoltzmann * std::pow(geometry.temperature[k], 4.0);
                downward[k + 1] = downward[k] * (1.0 - emissivity[k]) + emissivity[k] * planck;
            }

            thread_local std::vector<double> upwardScratch;
            std::vector<double>& upward = Zeroed(upwardScratch, levels + 1);
            upward[levels] = share * surfaceEmission + 0.02 * downward[levels];

            for(std::size_t index = levels; index-- > 0;)
            {
                const double planck = share * StefanBoltzmann * std::pow(geometry.temperature[index], 4.0);
                upward[index] = upward[index + 1] * (1.0 - emissivity[index]) + emissivity[index] * planck;
            }

            for(std::size_t k = 0; k < levels; ++k)
            {
                heating[k] += downward[k] - downward[k + 1] + upward[k + 1] - upward[k];
            }

            outgoing += upward[0];
            surfaceLongwaveDown += downward[levels];
        }

        for(std::size_t k = 0; k < levels; ++k)
        {
            const double change = heating[k] * dt / (HeatCapacity * geometry.mass[k]);
            column.theta[k] += change / Exner(geometry.pressure[k]);
        }

        diagnostics.outgoingLongwave = outgoing;
        diagnostics.absorbedShortwave = absorbed;
    }

    // ---- 2-3. Surface and boundary layer ----------------------------------------------------------------------------------------

    void ColumnPhysics::SurfaceAndBoundaryLayer(Column& column, Surface& surface, Geometry& geometry, double dt, double surfaceShortwave,
        double surfaceLongwaveDown, ColumnDiagnostics& diagnostics) const
    {
        const std::size_t levels = geometry.mass.size();
        const std::size_t bottom = levels - 1;
        const double lowestHeight = (std::max)(geometry.height[bottom] - surface.elevation, 2.0);
        const double airTemperature = geometry.temperature[bottom];
        const double airVapor = column.vapor[bottom];
        const double density = geometry.pressure[bottom] / (DryGasConstant * VirtualTemperature(airTemperature, airVapor));
        const double wind = std::hypot(column.u[bottom], column.v[bottom]);
        const double roughness = surface.kind == SurfaceKind::Sea ? 2.0e-4 : (std::max)(surface.roughness, 1.0e-4);
        const double logMomentum = std::log(lowestHeight / roughness);
        const double logHeat = std::log(lowestHeight / (roughness * 0.1));
        const double neutralMomentum = Square(Karman / logMomentum);
        const double neutralHeat = Karman * Karman / (logMomentum * logHeat);
        const double surfacePressure = column.surfacePressure;
        const double surfaceTemperature = surface.kind == SurfaceKind::Sea ? surface.seaTemperature : surface.skinTemperature;

        // Louis stability from the bulk Richardson number between the surface and the lowest level.
        const double speed = (std::max)(wind, 0.5) + 1.0;
        const double thetaAir = column.theta[bottom] * (1.0 + 0.61 * airVapor);
        const double thetaSurface = PotentialTemperature(surfaceTemperature, surfacePressure) *
            (1.0 + 0.61 * SaturationMixingRatio(surfaceTemperature, surfacePressure) * EvaporationEfficiency(surface));
        const double richardson = Gravity * lowestHeight * (thetaAir - thetaSurface) / (thetaAir * speed * speed);
        double stability = 1.0;

        if(richardson > 0.0)
        {
            stability = 1.0 / (1.0 + 10.0 * richardson * (1.0 + 8.0 * richardson));
        }
        else
        {
            stability = 1.0 - 10.0 * richardson / (1.0 + 75.0 * neutralMomentum * std::sqrt(lowestHeight / roughness * -richardson));
        }

        const double dragCoefficient = neutralMomentum * stability;
        const double heatCoefficient = neutralHeat * stability;
        const double exchange = density * heatCoefficient * speed;
        const double efficiency = EvaporationEfficiency(surface);
        // The air's temperature brought to the surface (dry adiabat over the lowest level's height).
        const double airAtSurface = airTemperature + Gravity * lowestHeight / HeatCapacity;
        double skin = surfaceTemperature;
        const double latentAtSurface = surface.snowWater > 0.0 || surface.kind == SurfaceKind::Ice ? LatentSublimation :
            LatentVaporization;

        if(m_parameters.surface && surface.kind != SurfaceKind::Sea)
        {
            // Implicit skin temperature: C dTs/dt = SW + LWdown - eps sigma Ts^4 - H - LE - G (linearized about Ts).
            const auto balance = [&](double temperature)
            {
                const double emission = 0.98 * StefanBoltzmann * std::pow(temperature, 4.0);
                const double sensible = HeatCapacity * exchange * (temperature - airAtSurface);
                const double latent = latentAtSurface * exchange * efficiency *
                    (SaturationMixingRatio(temperature, surfacePressure) - airVapor);
                const double ground = SoilCoupling * (temperature - surface.deepTemperature);
                return surfaceShortwave + 0.98 * surfaceLongwaveDown - emission - sensible - latent - ground + surface.extraHeat;
            };

            const double flux = balance(skin);
            const double slope = (balance(skin + 0.05) - balance(skin - 0.05)) / 0.1;
            const double capacity = surface.kind == SurfaceKind::Forest ? 0.5 * SkinCapacity : SkinCapacity;
            double next = skin + dt * flux / (capacity - dt * (std::min)(slope, -1.0e-3));

            // Melting snow holds the skin at 0 C, spending the extra energy on melt.
            if(next > Freezing && surface.snowWater > 0.0)
            {
                const double energy = (next - Freezing) * (capacity - dt * slope);
                const double melt = (std::min)(surface.snowWater, energy / LatentFusion);
                surface.snowWater -= melt;
                surface.surfaceWater += melt;
                next = surface.snowWater > 0.0 ? Freezing : next - melt * LatentFusion / (capacity - dt * slope);
            }

            skin = std::clamp(next, 180.0, 350.0);
            surface.skinTemperature = skin;
            surface.deepTemperature += (skin - surface.deepTemperature) * (1.0 - std::exp(-dt / DeepSoilTime));
        }
        else if(m_parameters.surface && surface.slabOcean)
        {
            const double capacity = WaterDensity * 4186.0 * SlabDepth;
            const double emission = 0.98 * StefanBoltzmann * std::pow(skin, 4.0);
            const double sensible = HeatCapacity * exchange * (skin - airAtSurface);
            const double latent = LatentVaporization * exchange * (SaturationMixingRatio(skin, surfacePressure) - airVapor);
            const double flux = surfaceShortwave + 0.98 * surfaceLongwaveDown - emission - sensible - latent + surface.extraHeat;
            skin += dt * flux / capacity;
            skin += (surface.seaClimateTemperature - skin) * (1.0 - std::exp(-dt / SlabRelaxation));
            surface.seaTemperature = skin;
        }

        // Fluxes with the new skin, into the lowest level.
        double sensible = HeatCapacity * exchange * (skin - airAtSurface) + surface.extraHeat;
        double evaporation = exchange * efficiency * (SaturationMixingRatio(skin, surfacePressure) - airVapor);

        // Dew takes at most half the lowest level's vapour; evaporation from land at most what the surface holds.
        evaporation = (std::max)(evaporation, -0.5 * airVapor * geometry.mass[bottom] / dt);

        if(surface.kind != SurfaceKind::Sea && surface.kind != SurfaceKind::Ice && evaporation > 0.0)
        {
            const double available = (surface.soilMoisture + surface.surfaceWater + surface.snowWater) / dt;
            evaporation = (std::min)(evaporation, available);
        }

        if(!m_parameters.surface)
        {
            sensible = 0.0;
            evaporation = 0.0;
        }

        const double latentFlux = latentAtSurface * evaporation;
        diagnostics.sensibleHeat = sensible;
        diagnostics.latentHeat = latentFlux;
        diagnostics.evaporation = evaporation;

        // The surface's water: evaporation from the film first, then snow, then the soil; the film drains into the soil.
        if(surface.kind != SurfaceKind::Sea && surface.kind != SurfaceKind::Ice)
        {
            double taken = evaporation * dt;

            if(taken >= 0.0)
            {
                const double fromFilm = (std::min)(taken, surface.surfaceWater);
                surface.surfaceWater -= fromFilm;
                taken -= fromFilm;
                const double fromSnow = (std::min)(taken, surface.snowWater);
                surface.snowWater -= fromSnow;
                taken -= fromSnow;
                surface.soilMoisture = (std::max)(surface.soilMoisture - taken, 0.0);
            }
            else
            {
                surface.surfaceWater -= taken;
            }

            const double drained = (std::min)(surface.surfaceWater, FilmDrainage * dt);
            surface.surfaceWater -= drained;
            surface.soilMoisture += drained;
            diagnostics.runoff += SpillSurfaceWater(surface);
        }

        column.theta[bottom] += sensible * dt / (HeatCapacity * geometry.mass[bottom]) / Exner(geometry.pressure[bottom]);
        column.vapor[bottom] += (evaporation + surface.extraMoisture) * dt / geometry.mass[bottom];
        column.vapor[bottom] = (std::max)(column.vapor[bottom], 0.0);
        geometry.temperature[bottom] = TemperatureFromTheta(column.theta[bottom], geometry.pressure[bottom]);

        // Surface drag on the lowest level (implicit).
        const double drag = density * dragCoefficient * speed * dt / geometry.mass[bottom];
        column.u[bottom] /= 1.0 + drag;
        column.v[bottom] /= 1.0 + drag;

        // The mixed layer's depth: a buoyant parcel by day, the bulk Richardson number by night.
        const double buoyancyFlux = Gravity / thetaAir * (sensible / (density * HeatCapacity) + 0.61 * column.theta[bottom] *
            evaporation / density);
        const double frictionVelocity = std::sqrt(dragCoefficient) * speed;
        double height = lowestHeight;
        thread_local std::vector<double> thetaVirtualScratch;
        std::vector<double>& thetaVirtual = Zeroed(thetaVirtualScratch, levels);

        for(std::size_t k = 0; k < levels; ++k)
        {
            thetaVirtual[k] = column.theta[k] * (1.0 + 0.61 * column.vapor[k] - column.cloud[k]);
        }

        if(buoyancyFlux > 0.0)
        {
            const double excess = std::clamp(sensible / (density * HeatCapacity * 0.5), 0.2, 2.0);
            const double parcel = thetaVirtual[bottom] + excess;

            for(std::size_t index = bottom; index-- > 0;)
            {
                const double above = geometry.height[index] - surface.elevation;

                if(thetaVirtual[index] > parcel)
                {
                    const double below = geometry.height[index + 1] - surface.elevation;
                    const double fraction = std::clamp((parcel - thetaVirtual[index + 1]) / (thetaVirtual[index] - thetaVirtual[index + 1]),
                        0.0, 1.0);
                    height = below + fraction * (above - below);
                    break;
                }

                height = above;
            }

            // The dry mixed layer ends at the surface air's condensation level: above it the thermals are cumulus, which the shallow
            // convection carries (mixing to saturation instead would spread a grid-wide deck over every convective afternoon).
            // The mixed layer's mean air (mass-weighted below the parcel's height) lifted from the lowest level.
            double layerMass = 0.0;
            double layerTheta = 0.0;
            double layerVapor = 0.0;

            for(std::size_t k = bottom + 1; k-- > 0;)
            {
                if(k != bottom && geometry.height[k] - surface.elevation > height)
                {
                    break;
                }

                layerMass += geometry.mass[k];
                layerTheta += geometry.mass[k] * column.theta[k];
                layerVapor += geometry.mass[k] * column.vapor[k];
            }

            const double meanTemperature = TemperatureFromTheta(layerTheta / layerMass, geometry.pressure[bottom]);
            double lclTemperature = 0.0;
            double lclPressure = 0.0;
            LiftingCondensationLevel(meanTemperature, layerVapor / layerMass, geometry.pressure[bottom], lclTemperature, lclPressure);
            const double condensationHeight = lowestHeight + HeatCapacity * (meanTemperature - lclTemperature) / Gravity;
            height = (std::min)(height, (std::max)(condensationHeight, lowestHeight));
        }
        else
        {
            for(std::size_t index = bottom; index-- > 0;)
            {
                const double above = geometry.height[index] - surface.elevation;
                const double shear = Square(column.u[index]) + Square(column.v[index]) + 0.1;
                const double number = Gravity * above * (thetaVirtual[index] - thetaSurface) / (thetaSurface * shear);

                if(number > 0.25)
                {
                    break;
                }

                height = above;
            }
        }

        height = std::clamp(height, 30.0, 4000.0);
        const double convectiveVelocity = buoyancyFlux > 0.0 ? std::cbrt(buoyancyFlux * height) : 0.0;
        diagnostics.boundaryLayerHeight = height;
        diagnostics.ground.gustMetersPerSecond = float(std::sqrt(Square(2.3 * frictionVelocity) + Square(0.6 * convectiveVelocity)));

        if(!m_parameters.boundaryLayer)
        {
            return;
        }

        // Mixing toward the mixed layer's mass-weighted mean: dry static energy, vapour, condensate, wind.
        std::size_t top = bottom;

        while(top > 0 && geometry.height[top - 1] - surface.elevation < height)
        {
            --top;
        }

        // A convective layer mixes within a fraction of its turnover time (the surface fluxes reach its top in one turnover; the
        // levels' relaxation toward the mean stands for that).
        const double mixing = buoyancyFlux > 0.0 ? (std::max)(ConvectiveMixingShare * height / (std::max)(convectiveVelocity, 0.3),
            MinimumConvectiveMixing) : StableMixing;
        const double fraction = 1.0 - std::exp(-dt / mixing);

        if(top < bottom)
        {
            // Mixed conservatively in total water and liquid-water static energy (cp T + g z - L q_c); each level then condenses only
            // what is over saturation, so the mixing never carries cloud into unsaturated air.
            double mass = 0.0;
            double staticEnergy = 0.0;
            double water = 0.0;
            double eastward = 0.0;
            double northward = 0.0;

            const auto liquidStaticEnergy = [&](std::size_t k)
            {
                return HeatCapacity * geometry.temperature[k] + Gravity * geometry.height[k] -
                    LatentHeat(geometry.temperature[k]) * column.cloud[k];
            };

            for(std::size_t k = top; k <= bottom; ++k)
            {
                mass += geometry.mass[k];
                staticEnergy += geometry.mass[k] * liquidStaticEnergy(k);
                water += geometry.mass[k] * (column.vapor[k] + column.cloud[k]);
                eastward += geometry.mass[k] * column.u[k];
                northward += geometry.mass[k] * column.v[k];
            }

            for(std::size_t k = top; k <= bottom; ++k)
            {
                const double ownEnergy = liquidStaticEnergy(k);
                const double energy = ownEnergy + (staticEnergy / mass - ownEnergy) * fraction;
                const double ownWater = column.vapor[k] + column.cloud[k];
                double vapor = ownWater + (water / mass - ownWater) * fraction;
                double temperature = (energy - Gravity * geometry.height[k]) / HeatCapacity;
                double cloud = 0.0;

                if(vapor > SaturationMixingRatio(temperature, geometry.pressure[k]))
                {
                    SaturationAdjust(temperature, vapor, cloud, geometry.pressure[k]);
                }

                column.theta[k] = PotentialTemperature(temperature, geometry.pressure[k]);
                column.vapor[k] = vapor;
                column.cloud[k] = cloud;
                column.u[k] += (eastward / mass - column.u[k]) * fraction;
                column.v[k] += (northward / mass - column.v[k]) * fraction;
            }
        }

        // Forced lift through the mixed layer (a Nudge volume): adiabatic cooling of its air.
        if(surface.lift != 0.0)
        {
            for(std::size_t k = top; k <= bottom; ++k)
            {
                const double cooling = Gravity / HeatCapacity * surface.lift * dt;
                column.theta[k] -= cooling / Exner(geometry.pressure[k]);
            }
        }

        // The inversion capping the mixed layer: its height and the potential temperature jump across the level above it.
        diagnostics.inversionHeight = height + surface.elevation;
        diagnostics.inversionStrength = top > 0 ? (std::max)(column.theta[top - 1] - column.theta[top], 0.0) : 0.0;
    }

    // ---- 4. Convection ------------------------------------------------------------------------------------------------------------

    void ColumnPhysics::Convection(Column& column, Geometry& geometry, const Surface& surface, double dt,
        ColumnDiagnostics& diagnostics) const
    {
        // The cumulus layer fades over ~20 minutes once its plume stops.
        diagnostics.cumulusCover *= std::exp(-dt / 1200.0);

        // Clouds pass 2: a growing layer starts below a hundredth (see the growth below), so only a vanishing one is dropped.
        if(diagnostics.cumulusCover < 0.001)
        {
            diagnostics.cumulusCover = 0.0;
        }

        const std::size_t levels = geometry.mass.size();
        const std::size_t bottom = levels - 1;

        // The source: the mixed layer (levels below the boundary-layer top), as one parcel.
        std::size_t sourceTop = bottom;

        while(sourceTop > 0 && geometry.height[sourceTop - 1] - surface.elevation < diagnostics.boundaryLayerHeight)
        {
            --sourceTop;
        }

        // At least one level above the source.
        sourceTop = (std::max)(sourceTop, std::size_t(1));
        double sourceMass = 0.0;
        double sourceEnergy = 0.0;
        double sourceVapor = 0.0;

        for(std::size_t k = sourceTop; k <= bottom; ++k)
        {
            sourceMass += geometry.mass[k];
            sourceEnergy += geometry.mass[k] * (HeatCapacity * geometry.temperature[k] + Gravity * geometry.height[k]);
            sourceVapor += geometry.mass[k] * column.vapor[k];
        }

        sourceEnergy /= sourceMass;
        sourceVapor /= sourceMass;

        // The undilute parcel from the lowest level (CAPE, CIN, LCL for the diagnostics and the deep closure).
        const Parcel parcel = LiftParcel(geometry.temperature[bottom], column.vapor[bottom], geometry.pressure[bottom],
            geometry.height[bottom], geometry.pressure, geometry.height, geometry.temperature, column.vapor);
        diagnostics.cape = parcel.cape;
        diagnostics.cin = parcel.cin;
        diagnostics.lclHeight = parcel.lclHeight;

        const double density = geometry.pressure[bottom] / (DryGasConstant * geometry.temperature[bottom]);
        const double buoyancyFlux = Gravity / column.theta[bottom] * (diagnostics.sensibleHeat / (density * HeatCapacity));
        const double convectiveVelocity = buoyancyFlux > 0.0 ? std::cbrt(buoyancyFlux * diagnostics.boundaryLayerHeight) : 0.0;
        const double boundaryTop = diagnostics.boundaryLayerHeight + surface.elevation;
        const bool deepCandidate = parcel.cape > 100.0 && parcel.cin < 100.0 && parcel.lfcHeight > 0.0 &&
            parcel.lfcHeight - boundaryTop < 1500.0;
        // Fair-weather cumulus: a convective mixed layer that reaches its own condensation level.
        const bool shallowCandidate = convectiveVelocity > 0.5 && boundaryTop > parcel.lclHeight - 100.0;

        if(!deepCandidate && !shallowCandidate)
        {
            return;
        }

        struct Plume
        {
            std::vector<double> flux;
            std::vector<double> energy;
            std::vector<double> vapor;
            std::vector<double> water;
            std::vector<double> temperature;
            std::vector<double> condensed;
            std::vector<double> rained;
            std::vector<double> buoyancy;
            std::size_t top = 0;
            bool reached = false;
        };

        // The plume for a unit base mass flux: entraining, condensing by its moist static energy, raining a share of its water,
        // rising while its kinetic energy lasts.
        const auto rise = [&](double entrainment, double efficiency, Plume& plume)
        {
            Zeroed(plume.flux, levels);
            Zeroed(plume.energy, levels);
            Zeroed(plume.vapor, levels);
            Zeroed(plume.water, levels);
            Zeroed(plume.temperature, levels);
            Zeroed(plume.condensed, levels);
            Zeroed(plume.rained, levels);
            Zeroed(plume.buoyancy, levels);
            plume.top = 0;
            plume.reached = false;
            double flux = 1.0;
            double vapor = sourceVapor;
            double water = 0.0;
            // Moist static energy, with a small excess.
            double energy = sourceEnergy + HeatCapacity * 0.3 + LatentVaporization * vapor;
            double kinetic = Square(1.0 + convectiveVelocity);
            double previousHeight = geometry.height[sourceTop];
            double guess = geometry.temperature[sourceTop];
            bool inCloud = false;

            for(std::size_t index = sourceTop; index-- > 0;)
            {
                const double layer = geometry.height[index] - previousHeight;
                const double grown = flux * std::exp(entrainment * layer);
                const double entrained = grown - flux;
                const double environmentEnergy = HeatCapacity * geometry.temperature[index] + Gravity * geometry.height[index] +
                    LatentVaporization * column.vapor[index];
                energy = (flux * energy + entrained * environmentEnergy) / grown;
                vapor = (flux * vapor + entrained * column.vapor[index]) / grown;
                water = flux * water / grown;
                flux = grown;

                // Unsaturated: the energy gives the temperature; saturated: condense to the saturated temperature.
                double temperature = (energy - Gravity * geometry.height[index] - LatentVaporization * vapor) / HeatCapacity;
                double condensed = 0.0;

                if(vapor > SaturationMixingRatio(temperature, geometry.pressure[index]))
                {
                    // Re-express with the mixed-phase latent heat for the saturated solve.
                    const double mse = energy - LatentVaporization * vapor + LatentHeat(temperature) * vapor;
                    temperature = SaturatedTemperatureFromMse(mse, geometry.height[index], geometry.pressure[index], guess);
                    const double saturated = SaturationMixingRatio(temperature, geometry.pressure[index]);
                    condensed = (std::max)(vapor - saturated, 0.0);
                    vapor -= condensed;
                    water += condensed;
                    energy = HeatCapacity * temperature + Gravity * geometry.height[index] + LatentVaporization * vapor;
                }

                guess = temperature;
                const double rained = water * efficiency * (1.0 - std::exp(-layer / 1500.0));
                water -= rained;

                const double environment = VirtualTemperature(geometry.temperature[index], column.vapor[index]);
                double buoyancy = Gravity * (VirtualTemperature(temperature, vapor, water) - environment) / environment;
                // Below its condensation level the plume is the mixed layer's thermals, which the trigger already found able to reach
                // it: only cloud above the base pays for negative buoyancy.
                // Only up to the condensation level, though: a plume that has not condensed by then is dry air and pays as well.
                inCloud = inCloud || condensed > 0.0;

                if(!inCloud && geometry.height[index] < parcel.lclHeight + 200.0)
                {
                    buoyancy = (std::max)(buoyancy, 0.0);
                }

                // w^2 / 2 with buoyancy (virtual mass 2/3) and entrainment drag, the drag implicit over the layer.
                kinetic = (kinetic + 2.0 * layer * 2.0 / 3.0 * buoyancy) / (1.0 + 4.0 * entrainment * layer);

                if(kinetic <= 0.0)
                {
                    break;
                }

                plume.flux[index] = flux;
                plume.energy[index] = energy;
                plume.vapor[index] = vapor;
                plume.water[index] = water;
                plume.temperature[index] = temperature;
                plume.condensed[index] = condensed * flux;
                plume.rained[index] = rained * flux;
                plume.buoyancy[index] = buoyancy;
                plume.top = index;
                plume.reached = true;
                previousHeight = geometry.height[index];
            }

            // Overshoot: above the level of neutral buoyancy the plume detrains, its flux falling linearly with height to nothing at
            // its top (otherwise the whole flux would turn over at the top level and chill it far below its surroundings).
            if(plume.reached)
            {
                std::size_t neutral = sourceTop;

                for(std::size_t index = sourceTop; index-- > plume.top;)
                {
                    if(plume.buoyancy[index] >= 0.0)
                    {
                        neutral = index;
                    }
                }

                const double neutralHeight = geometry.height[(std::min)(neutral, sourceTop - 1)];
                const double topHeight = geometry.height[plume.top] + 0.5 * (geometry.height[plume.top > 0 ? plume.top - 1 :
                    plume.top] - geometry.height[plume.top]);

                for(std::size_t index = plume.top; index < neutral; ++index)
                {
                    const double share = std::clamp((topHeight - geometry.height[index]) / (std::max)(topHeight - neutralHeight, 1.0),
                        0.0, 1.0);
                    plume.flux[index] *= share;
                    plume.condensed[index] *= share;
                    plume.rained[index] *= share;
                }
            }
        };

        // The environment's tendencies (per second) of a plume with base flux `base` (kg/m^2/s): fluxes M (phi_u - phi_env above)
        // through the interfaces from the source's top to the plume's top, the condensation's heating and vapour sink, the rained
        // water to the precipitation.
        struct Tendencies
        {
            std::vector<double> temperature;
            std::vector<double> vapor;
            std::vector<double> cloud;
            std::vector<double> rain;
            std::vector<double> snow;
            double precipitation = 0.0;
        };

        const auto tendencies = [&](const Plume& plume, double base, Tendencies& result)
        {
            Zeroed(result.temperature, levels);
            Zeroed(result.vapor, levels);
            Zeroed(result.cloud, levels);
            Zeroed(result.rain, levels);
            Zeroed(result.snow, levels);
            result.precipitation = 0.0;
            const auto staticEnergy = [&](std::size_t k)
            {
                return HeatCapacity * geometry.temperature[k] + Gravity * geometry.height[k];
            };

            // Interface fluxes: [k] is the interface above level k (between k and k - 1).
            thread_local std::vector<double> energyFluxScratch;
            thread_local std::vector<double> vaporFluxScratch;
            thread_local std::vector<double> waterFluxScratch;
            std::vector<double>& energyFlux = Zeroed(energyFluxScratch, levels + 1);
            std::vector<double>& vaporFlux = Zeroed(vaporFluxScratch, levels + 1);
            std::vector<double>& waterFlux = Zeroed(waterFluxScratch, levels + 1);

            // The source's top: the source air (with its excess) against the level above.
            const double sourceStatic = sourceEnergy + HeatCapacity * 0.3;
            energyFlux[sourceTop] = base * (sourceStatic - staticEnergy(sourceTop - 1));
            vaporFlux[sourceTop] = base * (sourceVapor - column.vapor[sourceTop - 1]);

            for(std::size_t k = sourceTop; k-- > plume.top + 1;)
            {
                // The plume at level k against the level above.
                const double updraftStatic = plume.energy[k] - LatentVaporization * plume.vapor[k];
                energyFlux[k] = base * plume.flux[k] * (updraftStatic - staticEnergy(k - 1));
                vaporFlux[k] = base * plume.flux[k] * (plume.vapor[k] - column.vapor[k - 1]);
                waterFlux[k] = base * plume.flux[k] * (plume.water[k] - column.cloud[k - 1]);
            }

            for(std::size_t k = plume.top; k < sourceTop; ++k)
            {
                const double mass = geometry.mass[k];
                // The level's own temperature sets the condensate's phase (and the cloud it becomes), so its enthalpy is conserved.
                const double latent = LatentHeat(geometry.temperature[k]);
                const double condensed = base * plume.condensed[k];
                const double rained = base * plume.rained[k];
                // Condensate carried in from warmer levels takes this level's phase: its freezing (or melting) heat.
                const double carried = waterFlux[k + 1] - waterFlux[k];
                result.temperature[k] = ((energyFlux[k + 1] - energyFlux[k]) + latent * condensed +
                    LatentFusion * IceFraction(geometry.temperature[k]) * carried) / (HeatCapacity * mass);
                result.vapor[k] = ((vaporFlux[k + 1] - vaporFlux[k]) - condensed) / mass;
                result.cloud[k] = ((waterFlux[k + 1] - waterFlux[k]) + condensed - rained) / mass;

                // The precipitation keeps the phase its condensation heating counted (the mixed phase's ice share is snow).
                const double ice = IceFraction(geometry.temperature[k]);
                result.snow[k] = rained * ice / mass;
                result.rain[k] = rained * (1.0 - ice) / mass;

                result.precipitation += rained;
            }

            // The source gives the base flux's properties up, spread over its mass.
            for(std::size_t k = sourceTop; k <= bottom; ++k)
            {
                result.temperature[k] = -energyFlux[sourceTop] / (HeatCapacity * sourceMass);
                result.vapor[k] = -vaporFlux[sourceTop] / sourceMass;
            }

        };

        const auto apply = [&](Column& target, const Tendencies& change, double seconds)
        {
            for(std::size_t k = 0; k < levels; ++k)
            {
                target.theta[k] += change.temperature[k] * seconds / Exner(geometry.pressure[k]);
                target.vapor[k] += change.vapor[k] * seconds;
                target.cloud[k] += change.cloud[k] * seconds;
                target.rain[k] += change.rain[k] * seconds;
                target.snow[k] += change.snow[k] * seconds;
            }
        };

        // The largest base flux keeping every mixing ratio non-negative and moving at most 80% of any level's mass in the step.
        const auto limit = [&](const Plume& plume, const Tendencies& unit, double base)
        {
            double scale = 1.0;

            for(std::size_t k = 0; k < levels; ++k)
            {
                const double flux = k >= sourceTop ? 1.0 : plume.flux[k];
                const double moved = base * flux * dt / (k >= sourceTop ? sourceMass : geometry.mass[k]);

                if(moved > 0.8)
                {
                    scale = (std::min)(scale, 0.8 / moved);
                }

                for(const auto& [rate, value] : {std::pair{unit.vapor[k], column.vapor[k]}, std::pair{unit.cloud[k], column.cloud[k]}})
                {
                    const double change = rate * base * dt;

                    // Rounding-level negatives (the flux form's cancellation) are clipped afterwards, not limited.
                    if(change < -1.0e-9 && value + change < -1.0e-9)
                    {
                        scale = (std::min)(scale, 0.9 * value / -change);
                    }
                }
            }

            return base * (std::max)(scale, 0.0);
        };

        bool deep = false;
        double base = 0.0;
        thread_local Plume plumeScratch;
        thread_local Tendencies trial;
        thread_local Tendencies unit;
        thread_local Tendencies change;
        Plume& plume = plumeScratch;
        plume.top = 0;
        plume.reached = false;

        if(deepCandidate)
        {
            rise(m_parameters.deepEntrainment, m_parameters.precipitationEfficiency, plume);

            if(plume.reached)
            {
                // CAPE closure: a trial flux's CAPE change, scaled to remove CAPE (1 - exp(-dt / tau)) in this step.
                constexpr double Trial = 0.01;
                tendencies(plume, Trial, trial);
                thread_local Column changed;
                changed = column;
                apply(changed, trial, dt);
                thread_local Geometry trialGeometry;
                Measure(changed, surface, trialGeometry);
                const Parcel after = LiftParcel(trialGeometry.temperature[bottom], changed.vapor[bottom], trialGeometry.pressure[bottom],
                    trialGeometry.height[bottom], trialGeometry.pressure, trialGeometry.height, trialGeometry.temperature, changed.vapor);
                const double removed = parcel.cape - after.cape;

                if(removed > 1.0)
                {
                    const double wanted = parcel.cape * (1.0 - std::exp(-dt / m_parameters.convectionTimescale));
                    tendencies(plume, 1.0, unit);
                    base = limit(plume, unit, Trial * wanted / removed);
                    deep = base > 0.0;
                }
            }
        }

        if(!deep && shallowCandidate)
        {
            // Fair-weather cumulus: Grant's closure, 0.03 rho w*; no rain below 2 km of depth.
            rise(m_parameters.shallowEntrainment, 0.0, plume);

            if(plume.reached)
            {
                const double depth = geometry.heightHalf[plume.top] - parcel.lclHeight;

                if(depth > 2000.0)
                {
                    rise(m_parameters.shallowEntrainment, 0.3 * m_parameters.precipitationEfficiency, plume);
                }

                tendencies(plume, 1.0, unit);
                base = limit(plume, unit, 0.03 * density * convectiveVelocity);
            }
        }

        if(base <= 0.0 || !plume.reached)
        {
            return;
        }

        tendencies(plume, base, change);
        apply(column, change, dt);

        for(std::size_t k = 0; k < levels; ++k)
        {
            column.vapor[k] = (std::max)(column.vapor[k], 0.0);
            column.cloud[k] = (std::max)(column.cloud[k], 0.0);
        }

        diagnostics.deepConvection = deep;
        diagnostics.convectiveMassFlux = base;
        diagnostics.convectivePrecipitation = change.precipitation;
        diagnostics.convectiveBase = (std::max)(parcel.lclHeight, boundaryTop - 200.0);
        diagnostics.convectiveTop = geometry.heightHalf[plume.top];

        if(!deep)
        {
            diagnostics.cumulusBase = diagnostics.convectiveBase;
            diagnostics.cumulusTop = diagnostics.convectiveTop;
            // Clouds pass 2: the cover grows toward the plume's over ~5 minutes (it was set at once: a 2 km column went from clear
            // to as much as 0.6 cover in one 45 s step, and cells popped in over a minute where fair-weather cumulus build over
            // 5-10). The ~20 minute fade above is unchanged.
            const double plumeCover = std::clamp(5.0 * base, 0.03, 0.6);
            const double growth = 1.0 - std::exp(-dt / CumulusGrowthSeconds);
            diagnostics.cumulusCover = (std::max)(diagnostics.cumulusCover,
                diagnostics.cumulusCover + (plumeCover - diagnostics.cumulusCover) * growth);
        }
    }

    bool ColumnPhysics::InCumulusLayer(const ColumnDiagnostics& diagnostics, double height)
    {
        return diagnostics.cumulusCover > 0.0 && height >= diagnostics.cumulusBase - 150.0 && height <= diagnostics.cumulusTop + 300.0;
    }

    double ColumnPhysics::LevelCover(const Column& column, const Geometry& geometry, std::size_t k, const ColumnDiagnostics& diagnostics,
        bool nearGround) const
    {
        const double condensate = column.cloud[k];
        const double relative = RelativeHumidity(column.vapor[k], geometry.temperature[k], geometry.pressure[k]);

        if(condensate <= 1.0e-7)
        {
            // A5 (front sequence): ice cloud is sub-grid. Settling empties the grid's ice within the hour, but cirrus covers part of an
            // upper-tropospheric grid box well before the box saturates (Sundqvist's relation, against ice, above 500 hPa and colder
            // than -20 C). Diagnostic only: without condensate it has no optical depth in the radiation.
            const bool iceRegime = geometry.pressure[k] < IceCloudPressure && geometry.temperature[k] < Freezing - 20.0;

            if(!iceRegime || relative <= m_parameters.criticalHumidity)
            {
                return 0.0;
            }

            const double iceCover = relative >= 1.0 ? 1.0 : 1.0 - std::sqrt((1.0 - relative) / (1.0 - m_parameters.criticalHumidity));
            return iceCover >= 0.05 ? iceCover : 0.0;
        }

        const double groundShare = nearGround ? std::clamp((m_grid.sigmaHalf[k + 1] - 0.85) / 0.15, 0.0, 1.0) : 0.0;
        const double critical = m_parameters.criticalHumidity + (m_parameters.criticalHumiditySurface - m_parameters.criticalHumidity) *
            groundShare;
        const double fromHumidity = relative >= 1.0 ? 1.0 : relative > critical ? 1.0 - std::sqrt((1.0 - relative) / (1.0 - critical)) :
            0.0;
        double cover = std::clamp((std::max)(fromHumidity, 0.5 * std::sqrt(condensate / 2.0e-4)), 0.05, 1.0);

        if(InCumulusLayer(diagnostics, geometry.height[k]))
        {
            cover = (std::min)(cover, (std::max)(diagnostics.cumulusCover, 0.05));
        }

        return cover;
    }

    // ---- 5-6. Condensation, cloud cover and microphysics ----------------------------------------------------------------------

    void ColumnPhysics::Microphysics(Column& column, Surface& surface, Geometry& geometry, double dt, ColumnDiagnostics& diagnostics) const
    {
        const std::size_t levels = geometry.mass.size();

        for(std::size_t k = 0; k < levels; ++k)
        {
            double temperature = geometry.temperature[k];
            const double pressure = geometry.pressure[k];
            double& vapor = column.vapor[k];
            double& cloud = column.cloud[k];

            // Grid-scale saturation: condense the excess.
            if(vapor > SaturationMixingRatio(temperature, pressure))
            {
                double none = 0.0;
                const double before = cloud;
                SaturationAdjust(temperature, vapor, none, pressure);
                cloud = before + none;
            }
            else if(cloud > 0.0)
            {
                // Cloud evaporates at its edges, faster the drier the air (Sundqvist).
                const double relative = RelativeHumidity(vapor, temperature, pressure);
                const double rate = (1.0 - relative) / (1.0 - m_parameters.criticalHumidity) / CloudEvaporationTime;
                const double deficit = (SaturationMixingRatio(temperature, pressure) - vapor) /
                    (1.0 + LatentHeat(temperature) / HeatCapacity * SaturationMixingRatioSlope(temperature, pressure));
                const double evaporated = (std::min)({cloud * (1.0 - std::exp(-(std::max)(rate, 0.0) * dt)), deficit, cloud});
                cloud -= evaporated;
                vapor += evaporated;
                temperature -= LatentHeat(temperature) / HeatCapacity * evaporated;
            }

            // Autoconversion (liquid and ice thresholds) and accretion by the precipitation already there.
            const double ice = IceFraction(temperature);
            const double liquidCloud = cloud * (1.0 - ice);
            const double iceCloud = cloud * ice;
            // ns-front (2026-12-18), the stratiform enhancements of Sundqvist (1989) as in the IFS cloud scheme (Tiedtke 1993): collection
            // by the precipitation falling in from above (seeder-feeder, F1 = 1 + 100 sqrt(P), P in kg/m^2/s) and the Bergeron-Findeisen
            // process below -5 C (F2 = 1 + 0.5 sqrt(268 K - T)). The rate rises and the threshold falls by their product. Without them
            // a saturated -10 C deck held its supercooled share below the warm-rain threshold and drizzled 0.1 mm/h.
            const double above = k > 0 ? geometry.pressure[k - 1] / (DryGasConstant * geometry.temperature[k - 1]) *
                (m_parameters.rainFallSpeed * column.rain[k - 1] + m_parameters.snowFallSpeed * column.snow[k - 1]) : 0.0;
            const double bergeron = temperature < BergeronTemperature ? 1.0 + 0.5 * std::sqrt(BergeronTemperature - temperature) : 1.0;
            // Stratiform cloud only: grid cloud inside the shallow cumulus layer is the cumulus' (its own plume rains it out).
            const bool stratiformCloud = !InCumulusLayer(diagnostics, geometry.height[k]);
            const bool enhanced = m_parameters.stratiformEnhancements && stratiformCloud;
            const double enhance = enhanced ? (1.0 + 100.0 * std::sqrt((std::max)(above, 0.0))) * bergeron : 1.0;

            const double toLiquidPrecipitation = (std::max)(liquidCloud - m_parameters.autoconversionThreshold / enhance, 0.0) *
                (1.0 - std::exp(-m_parameters.autoconversionRate * enhance * dt));
            // Below -5 C the supercooled share that precipitates does so as snow (Bergeron), freezing as it goes.
            const bool glaciates = enhanced && temperature < BergeronTemperature;
            const double toRain = glaciates ? 0.0 : toLiquidPrecipitation;
            const double toSnow = (std::max)(iceCloud - m_parameters.iceAutoconversionThreshold / enhance, 0.0) *
                (1.0 - std::exp(-m_parameters.autoconversionRate * enhance * dt)) + (glaciates ? toLiquidPrecipitation : 0.0);

            const double collector = column.rain[k] + column.snow[k];
            const double remaining = cloud - toRain - toSnow;
            const double accreted = collector > 0.0 ? remaining * (1.0 - std::exp(-2.2 * std::pow(collector, 0.875) * dt)) : 0.0;
            cloud = (std::max)(remaining - accreted, 0.0);
            // Below -5 C snow collecting supercooled droplets rimes (snow, not supercooled rain).
            const double rimed = glaciates ? accreted * (1.0 - ice) : 0.0;
            column.rain[k] += toRain + accreted * (1.0 - ice) - rimed;
            column.snow[k] += toSnow + accreted * ice + rimed;

            if(glaciates)
            {
                temperature += LatentFusion / HeatCapacity * (toLiquidPrecipitation + rimed);
            }

            // Water that turns to snow from liquid cloud freezes (the cloud's ice share was already counted at condensation).
            column.theta[k] = PotentialTemperature(temperature, pressure);
            geometry.temperature[k] = temperature;
        }

        // Precipitation falls (implicit upwind, exact for any step), evaporating into subsaturated air and melting above 0 C.
        double rainFlux = 0.0;
        double snowFlux = 0.0;

        for(std::size_t k = 0; k < levels; ++k)
        {
            const double mass = geometry.mass[k];
            const double density = geometry.pressure[k] / (DryGasConstant * geometry.temperature[k]);
            const double layer = geometry.heightHalf[k] - geometry.heightHalf[k + 1];
            double& rain = column.rain[k];
            double& snow = column.snow[k];
            rain = (mass * rain + dt * rainFlux) / (mass + dt * density * m_parameters.rainFallSpeed);
            snow = (mass * snow + dt * snowFlux) / (mass + dt * density * m_parameters.snowFallSpeed);
            // What leaves through the level's bottom this step (before melting and evaporation change what stays).
            rainFlux = density * m_parameters.rainFallSpeed * rain;
            snowFlux = density * m_parameters.snowFallSpeed * snow;

            double temperature = geometry.temperature[k];
            const double pressure = geometry.pressure[k];

            // Melting: snow in air above 0 C melts within ~1 km K, never cooling the air below 0 C.
            if(temperature > Freezing && snow > 0.0)
            {
                const double share = (std::min)(1.0, (temperature - Freezing) * layer / 1000.0);
                const double melted = (std::min)(snow * share, HeatCapacity * (temperature - Freezing) / LatentFusion);
                snow -= melted;
                rain += melted;
                temperature -= LatentFusion / HeatCapacity * melted;
            }

            // Evaporation below cloud (Klemp-Wilhelmson rain, half that for snow), at most to saturation.
            const double saturation = SaturationMixingRatio(temperature, pressure);

            if(column.vapor[k] < saturation && rain + snow > 0.0)
            {
                const double deficit = (saturation - column.vapor[k]) /
                    (1.0 + LatentHeat(temperature) / HeatCapacity * SaturationMixingRatioSlope(temperature, pressure));
                const double grams = 1.0e-3 * density;
                const double dryness = (saturation - column.vapor[k]) / (grams * saturation);
                const double resistance = 2.55e8 / (pressure * saturation) + 5.4e5;
                const double rainRate = (1.6 + 124.9 * std::pow(grams * rain, 0.2046)) * std::pow(grams * rain, 0.525) / resistance *
                    dryness;
                const double snowRate = 0.5 * (1.6 + 124.9 * std::pow(grams * snow, 0.2046)) * std::pow(grams * snow, 0.525) /
                    resistance * dryness;
                double rainEvaporated = (std::min)(rain, rainRate * dt);
                double snowEvaporated = (std::min)(snow, snowRate * dt);
                const double total = rainEvaporated + snowEvaporated;

                if(total > deficit && total > 0.0)
                {
                    rainEvaporated *= deficit / total;
                    snowEvaporated *= deficit / total;
                }

                rain -= rainEvaporated;
                snow -= snowEvaporated;
                column.vapor[k] += rainEvaporated + snowEvaporated;
                temperature -= (LatentVaporization * rainEvaporated + LatentSublimation * snowEvaporated) / HeatCapacity;
            }

            column.theta[k] = PotentialTemperature(temperature, pressure);
            geometry.temperature[k] = temperature;
        }

        // Ice crystals settle (~0.5 m/s): the cloud's ice share moves down a level at a time (implicit), takes the phase of the level
        // it reaches (its fusion heat counted, so enthalpy stays exact) and sublimates or melts there; out of the lowest level it is
        // snow on the ground. Without it, detrained cirrus would persist indefinitely.
        {
            double falling = 0.0;
            double fallingIceShare = 0.0;

            for(std::size_t k = 0; k < levels; ++k)
            {
                const double mass = geometry.mass[k];
                const double share = IceFraction(geometry.temperature[k]);

                if(falling > 0.0)
                {
                    // Arrives as this level's condensate: freezing or melting heat for the change of its ice share.
                    const double heating = LatentFusion * (share - fallingIceShare) * falling;
                    geometry.temperature[k] += heating / (HeatCapacity * mass);
                    column.theta[k] = PotentialTemperature(geometry.temperature[k], geometry.pressure[k]);
                    column.cloud[k] += falling / mass;
                }

                const double density = geometry.pressure[k] / (DryGasConstant * geometry.temperature[k]);
                const double thickness = mass / density;
                const double ice = column.cloud[k] * IceFraction(geometry.temperature[k]);
                const double leaving = ice * mass * (1.0 - std::exp(-IceFallSpeed * dt / thickness));
                column.cloud[k] -= leaving / mass;
                falling = leaving;
                fallingIceShare = IceFraction(geometry.temperature[k]);
            }

            if(falling > 0.0)
            {
                // Out of the lowest level: snow at the ground, all ice (the snowfall's fusion term counts it as ice): its liquid share
                // freezes, releasing its fusion heat.
                const std::size_t bottom = levels - 1;
                geometry.temperature[bottom] += LatentFusion * (1.0 - fallingIceShare) * falling / (HeatCapacity * geometry.mass[bottom]);
                column.theta[bottom] = PotentialTemperature(geometry.temperature[bottom], geometry.pressure[bottom]);
                snowFlux += falling / dt;
            }
        }

        // Fog drip: the lowest level's liquid cloud deposits on the ground (droplet settling and turbulent deposition), which
        // keeps fog's water content near observed values (0.05-0.3 g/m^3).
        {
            const std::size_t bottom = levels - 1;
            const double density = geometry.pressure[bottom] / (DryGasConstant * geometry.temperature[bottom]);
            const double thickness = geometry.mass[bottom] / density;
            const double liquid = column.cloud[bottom] * (1.0 - IceFraction(geometry.temperature[bottom]));
            const double deposited = liquid * (1.0 - std::exp(-FogDeposition * dt / thickness));
            column.cloud[bottom] -= deposited;
            rainFlux += deposited * geometry.mass[bottom] / dt;
        }

        // At the ground: rain wets the surface and soaks in, snow builds up (both leave the column; the sea takes them).
        diagnostics.surfaceRain = rainFlux;
        diagnostics.surfaceSnow = snowFlux;

        if(surface.kind != SurfaceKind::Sea)
        {
            surface.surfaceWater += rainFlux * dt;
            surface.snowWater += snowFlux * dt;
            diagnostics.runoff += SpillSurfaceWater(surface);
        }
    }

    // ---- Diagnostics: slots and ground --------------------------------------------------------------------------------------------

    void ColumnPhysics::Diagnostics(const Column& column, const Surface& surface, const Geometry& geometry,
        ColumnDiagnostics& diagnostics) const
    {
        const std::size_t levels = geometry.mass.size();
        const std::size_t bottom = levels - 1;
        diagnostics.cover.assign(levels, 0.0);

        for(std::size_t k = 0; k < levels; ++k)
        {
            diagnostics.cover[k] = LevelCover(column, geometry, k, diagnostics, true);
        }

        const double surfaceRainMmPerHour = (diagnostics.surfaceRain + diagnostics.surfaceSnow) * 3600.0;

        // S1: the convective plume, or the cumulus layer it left.
        SlotSample convective;

        if(diagnostics.convectiveMassFlux <= 0.0 && diagnostics.cumulusCover >= 0.02)
        {
            convective.baseKm = float(diagnostics.cumulusBase / 1000.0);
            convective.depthKm = float((std::max)(diagnostics.cumulusTop - diagnostics.cumulusBase, 100.0) / 1000.0);
            convective.cover = float(diagnostics.cumulusCover);
            convective.genus = CloudGenus::Cumulus;
            convective.densityScale = 1.0f;
        }

        if(diagnostics.convectiveMassFlux > 0.0)
        {
            const double depth = (std::max)(diagnostics.convectiveTop - diagnostics.convectiveBase, 100.0);
            // The top's temperature: the level nearest the plume's top.
            std::size_t topLevel = 0;

            while(topLevel + 1 < levels && geometry.height[topLevel] > diagnostics.convectiveTop)
            {
                ++topLevel;
            }

            const double precipitation = diagnostics.convectivePrecipitation * 3600.0;
            convective.baseKm = float(diagnostics.convectiveBase / 1000.0);
            convective.depthKm = float(depth / 1000.0);
            // Clouds pass 2: shallow plumes draw the layer's cover, which grows toward the plume's (Convection).
            convective.cover = float(diagnostics.deepConvection ? std::clamp(0.25 + 6.0 * diagnostics.convectiveMassFlux, 0.2, 0.9) :
                diagnostics.cumulusCover);
            convective.instability = float(std::clamp(diagnostics.cape / 2500.0, 0.0, 1.0));
            convective.precipitationMmPerHour = float(precipitation);
            convective.genus = ClassifyConvective(m_genera, depth, geometry.temperature[topLevel], precipitation);
            convective.anvil = convective.genus == CloudGenus::Cumulonimbus ? 1.0f : 0.0f;
            // In-cloud water against a typical cumulus' 0.5 g/m^3.
            convective.densityScale = 1.0f;
        }

        // Wind and shear between two heights (east, north).
        const auto windAt = [&](double height, double& east, double& north)
        {
            std::size_t index = bottom;

            while(index > 0 && geometry.height[index] < height)
            {
                --index;
            }

            east = column.u[index];
            north = column.v[index];
        };

        if(convective.cover > 0.0f)
        {
            const double cloudBase = double(convective.baseKm) * 1000.0;
            const double cloudTop = cloudBase + double(convective.depthKm) * 1000.0;
            double baseEast = 0.0;
            double baseNorth = 0.0;
            double topEast = 0.0;
            double topNorth = 0.0;
            windAt(cloudBase, baseEast, baseNorth);
            windAt(cloudTop, topEast, topNorth);
            convective.windX = float(0.5 * (baseEast + topEast));
            convective.windZ = float(0.5 * (baseNorth + topNorth));
            convective.shear = float(std::hypot(topEast - baseEast, topNorth - baseNorth) / (std::max)(double(convective.depthKm), 0.1));
        }

        diagnostics.slots[0] = convective;

        // S2-S4: the stratiform cloud of each pressure band.
        const double bandTops[3] = {m_genera.lowTopPressure, m_genera.midTopPressure, 0.0};
        const double bandBottoms[3] = {1.0e9, m_genera.lowTopPressure, m_genera.midTopPressure};
        bool rainAssigned = false;
        // ns-front (2026-12-18): a deck is one cloud however many bands it crosses. Stratiform cloud per level, and the deck (the
        // unbroken run of cloudy levels) around a level: a nimbostratus from 0.8 to 5 km is cut at the low band's top into a low and a
        // mid slot, but its genus is the whole deck's (its depth, its base and the rain under it), not each part's.
        thread_local std::vector<bool> stratiform;
        stratiform.assign(levels, false);

        for(std::size_t k = 0; k < levels; ++k)
        {
            stratiform[k] = diagnostics.cover[k] >= 0.02 && !InCumulusLayer(diagnostics, geometry.height[k]);
        }

        const auto deckTop = [&](std::size_t level)
        {
            while(level > 0 && stratiform[level - 1])
            {
                --level;
            }

            return geometry.heightHalf[level];
        };
        const auto deckBase = [&](std::size_t level)
        {
            while(level + 1 < levels && stratiform[level + 1])
            {
                ++level;
            }

            return geometry.heightHalf[level + 1];
        };
        // The low slot's rain and its top level, for the mid slot of the same deck.
        double lowDeckRain = 0.0;
        std::size_t lowTopLevel = levels;

        for(std::size_t band = 0; band < 3; ++band)
        {
            SlotSample slot;
            double base = 0.0;
            double top = 0.0;
            double cover = 0.0;
            double path = 0.0;
            double cloudyMass = 0.0;
            bool found = false;
            std::size_t topLevel = levels;
            std::size_t bottomLevel = 0;

            for(std::size_t k = 0; k < levels; ++k)
            {
                if(geometry.pressure[k] > bandBottoms[band] || geometry.pressure[k] <= bandTops[band] || diagnostics.cover[k] < 0.02 ||
                    InCumulusLayer(diagnostics, geometry.height[k]))
                {
                    continue;
                }

                if(!found)
                {
                    top = geometry.heightHalf[k];
                    topLevel = k;
                }

                base = geometry.heightHalf[k + 1];
                bottomLevel = k;
                cover = (std::max)(cover, diagnostics.cover[k]);
                path += geometry.mass[k] * column.cloud[k];
                cloudyMass += geometry.mass[k] * diagnostics.cover[k];
                found = true;
            }

            if(found)
            {
                const double depth = (std::max)(top - base, 50.0);
                const double baseAboveGround = base - surface.elevation;
                // The layer's stability: its lapse rate against the moist adiabat's (~6 K/km): unstable layers are cellular.
                double instability = 0.0;
                std::size_t upper = 0;
                std::size_t lower = bottom;

                while(upper < bottom && geometry.heightHalf[upper + 1] > top)
                {
                    ++upper;
                }

                while(lower > 0 && geometry.heightHalf[lower] < base)
                {
                    --lower;
                }

                if(lower > upper)
                {
                    const double lapse = (geometry.temperature[lower] - geometry.temperature[upper]) /
                        (std::max)(geometry.height[upper] - geometry.height[lower], 1.0) * 1000.0;
                    instability = std::clamp((lapse - 6.0) / 3.0, 0.0, 1.0);
                }

                // In-cloud condensate against the slot's typical value (g/m^3): stratus 0.25, mid 0.1, ice 0.02.
                const double reference = band == 0 ? 0.25e-3 : band == 1 ? 0.1e-3 : 0.02e-3;
                const double density = geometry.pressure[bottom] / (DryGasConstant * geometry.temperature[bottom]);
                const double inCloud = cloudyMass > 0.0 ? path / cloudyMass * density : 0.0;
                const double precipitation = !rainAssigned ? surfaceRainMmPerHour - diagnostics.convectivePrecipitation * 3600.0 : 0.0;
                rainAssigned = true;
                slot.baseKm = float(base / 1000.0);
                slot.depthKm = float(depth / 1000.0);
                slot.cover = float(cover);
                slot.instability = float(instability);
                slot.precipitationMmPerHour = float((std::max)(precipitation, 0.0));
                slot.densityScale = float(std::clamp(inCloud / reference, 0.3, 2.0));
                double east = 0.0;
                double north = 0.0;
                windAt(0.5 * (base + top), east, north);
                slot.windX = float(east);
                slot.windZ = float(north);

                if(band == 0)
                {
                    // The low deck's depth reaches up through the bands while its cloud is unbroken.
                    const double deckDepth = deckTop(topLevel) - deckBase(topLevel);
                    slot.genus = ClassifyLow(m_genera, cover, (std::max)(deckDepth, depth), baseAboveGround, slot.precipitationMmPerHour);
                    lowDeckRain = slot.precipitationMmPerHour;
                    lowTopLevel = topLevel;
                }
                else if(band == 1)
                {
                    // The upper part of a deck that starts in the low band (its cloud unbroken down to the low slot's top): the
                    // deck's depth, base and rain.
                    const double deckBottom = deckBase(bottomLevel);
                    const bool lowerPart = lowTopLevel < levels && bottomLevel + 1 < levels && stratiform[bottomLevel + 1] &&
                        deckBottom <= geometry.heightHalf[lowTopLevel] + 1.0;
                    const double deckDepth = lowerPart ? deckTop(topLevel) - deckBottom : depth;
                    slot.genus = ClassifyMid(m_genera, cover, (std::max)(deckDepth, depth), instability,
                        lowerPart ? lowDeckRain : double(slot.precipitationMmPerHour),
                        lowerPart ? deckBottom - surface.elevation : baseAboveGround);
                }
                else
                {
                    slot.genus = ClassifyHigh(m_genera, cover, depth, instability);
                    slot.anvil = float(std::clamp(1.0 - cover, 0.0, 1.0));
                }
            }

            diagnostics.slots[band + 1] = slot;
        }

        // Ground channels.
        GroundSample& ground = diagnostics.ground;
        const double lowestHeight = (std::max)(geometry.height[bottom] - surface.elevation, 2.0);
        const double roughness = surface.kind == SurfaceKind::Sea ? 2.0e-4 : (std::max)(surface.roughness, 1.0e-4);
        const double windScale = std::log(10.0 / roughness) / std::log((std::max)(lowestHeight, 10.0) / roughness);
        const double skin = surface.kind == SurfaceKind::Sea ? surface.seaTemperature : surface.skinTemperature;
        const double heatScale = std::log(2.0 / (0.1 * roughness)) / std::log(lowestHeight / (0.1 * roughness));
        const double temperature2m = skin + (geometry.temperature[bottom] + Gravity * lowestHeight / HeatCapacity - skin) *
            std::clamp(heatScale, 0.0, 1.0);
        ground.rainMmPerHour = float(diagnostics.surfaceRain * 3600.0);
        ground.snowMmPerHour = float(diagnostics.surfaceSnow * 3600.0);
        ground.wetness = float(surface.kind == SurfaceKind::Sea ? 1.0 : std::clamp(surface.surfaceWater / FilmCapacity, 0.0, 1.0));
        ground.snowCover = float(SnowCover(surface));
        ground.windX = float(column.u[bottom] * std::clamp(windScale, 0.0, 1.5));
        ground.windZ = float(column.v[bottom] * std::clamp(windScale, 0.0, 1.5));
        ground.temperatureK = float(temperature2m);
        ground.relativeHumidity = float(std::clamp(RelativeHumidity(column.vapor[bottom], temperature2m, column.surfacePressure), 0.0,
            1.0));
        ground.pressurePa = float(column.surfacePressure);
        // Fog: cloud in the lowest level (Kunkel: visibility km = 0.027 / LWC^0.88, LWC in g/m^3).
        const double lowestDensity = geometry.pressure[bottom] / (DryGasConstant * geometry.temperature[bottom]);
        const double water = column.cloud[bottom] * lowestDensity * 1000.0;
        ground.fogExtinctionPerMeter = water > 1.0e-3 ? float(3.912 / (1000.0 * 0.027 / std::pow(water, 0.88))) : 0.0f;
        ground.boundaryLayerHeightMeters = float(diagnostics.boundaryLayerHeight);
        ground.capeJoulesPerKilogram = float(diagnostics.cape);
        const SlotSample& cell = diagnostics.slots[0];
        ground.lightning = cell.genus == CloudGenus::Cumulonimbus ?
            float(std::clamp((diagnostics.cape - 500.0) / 2000.0, 0.0, 1.0) * std::clamp(double(cell.precipitationMmPerHour) / 5.0, 0.0, 1.0)) :
            0.0f;
        double clear = 1.0;

        for(const SlotSample& slot : diagnostics.slots)
        {
            clear *= 1.0 - double(slot.cover);
        }

        ground.totalCover = float(1.0 - clear);
    }
}
