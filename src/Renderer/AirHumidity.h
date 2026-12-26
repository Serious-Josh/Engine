#pragma once

// AIR humidity H2 (build/airhumidity/RC_Brief_H2.md): the CPU side of the AIR field's water (AirHumidity.hlsli, AirMist.hlsl
// CSHumidityStep). The saturation formulas are Weather::Thermo's (WeatherThermo.cpp), written out in the shader's single precision, so
// the tests can check the shader's copy against the weather's own.

#include <algorithm>
#include <cmath>

namespace AirHumidity
{
    // The time constants of condensation (a supersaturated excess settles in about this) and of droplet evaporation (w (1 - RH) / tau).
    inline constexpr double CondensationSeconds = 0.1;
    inline constexpr double EvaporationSeconds = 1.0;
    // Decision HD2 a: kelvin of warming per g/m^3 condensed: L / (rho_air c_p) = 2.501e6 x 1e-3 / (1.2 x 1005).
    inline constexpr double LatentKelvinPerGram = 2.07;
    inline constexpr double VaporGasConstant = 461.5;
    // The ambient relative humidity inside the AIR window is capped here, so ambient air never condenses on its own.
    inline constexpr double MaximumAmbientRelativeHumidity = 0.99;
    // Water's density (kg/m^3), for the droplets' extinction 3 LWC / (rho_w r_eff).
    inline constexpr double WaterDensity = 1000.0;

    // AirSaturationPressure (AirHumidity.hlsli): Pa over water (Bolton) and ice (Magnus), blended from 0 C to -20 C.
    inline double SaturationPressure(double temperature)
    {
        const double celsius = temperature - 273.15;
        const double water = 611.2 * std::exp(17.67 * celsius / (temperature - 29.65));
        const double ice = 611.2 * std::exp(22.46 * celsius / (temperature - 0.53));
        const double iceShare = std::clamp((273.15 - temperature) / 20.0, 0.0, 1.0);
        return water + (ice - water) * iceShare;
    }

    // g/m^3 of vapour at saturation: e_s / (R_v T).
    inline double SaturationVaporDensity(double temperature)
    {
        return 1000.0 * SaturationPressure(temperature) / (VaporGasConstant * temperature);
    }

    // The droplets' extinction (1/m) per g/m^3 of liquid water at an effective radius in micrometres: 3 x 1e-3 / (rho_w r).
    inline double ExtinctionPerGram(double dropletMicrometres)
    {
        return 3.0e-3 / (WaterDensity * (std::max)(dropletMicrometres, 0.1) * 1.0e-6);
    }

    // One CSHumidityStep for one parcel (the tests' reference): excess vapour `v` and liquid `w` (g/m^3) and ΔT (K) at ambient
    // temperature `ambient` (K) and ambient vapour density `ambientVapor` (g/m^3), over `seconds`, without the vapour's relaxation.
    inline void Step(double& v, double& w, double& deltaT, double ambient, double ambientVapor, double seconds)
    {
        const double temperature = (std::max)(ambient + deltaT, 150.0);
        const double saturation = SaturationVaporDensity(temperature);
        const double vapor = (std::max)(ambientVapor + v, 0.0);
        const double slope = saturation * (17.67 * 243.5 / ((temperature - 29.65) * (temperature - 29.65)) - 1.0 / temperature);
        const double settle = 1.0 / (1.0 + LatentKelvinPerGram * (std::max)(slope, 0.0));
        const double excess = vapor - saturation;
        double condensed = 0.0;

        if(excess > 0.0)
        {
            condensed = excess * settle * (1.0 - std::exp(-seconds / CondensationSeconds));
        }
        else if(w > 0.0)
        {
            const double relative = saturation > 0.0 ? std::clamp(vapor / saturation, 0.0, 1.0) : 1.0;
            condensed = -(std::min)((std::min)(w * (1.0 - relative) * (1.0 - std::exp(-seconds / EvaporationSeconds)), w), -excess * settle);
        }

        v -= condensed;
        w = (std::max)(w + condensed, 0.0);
        deltaT += LatentKelvinPerGram * condensed;
    }

    // ---- AIR humidity H3/H4 (RC_Brief_H3_H4.md, decisions HD3 a / HD4 a): the surface skin (AirMist.hlsl CSSurfaceSkin) ----
    // Each fluid cell beside solid sub-cells keeps one skin temperature Ts for the solid faces it touches. Per step:
    //   C dTs/dt = h (Tair - Ts) + L F_cond - L F_evap + G (Tbase - Ts)
    // with C the faces' thermal mass (J/m^2 K), h = 5 + 4 |v| W/m^2 K capped at 25, G the back conductance (an object that holds its
    // temperature: HeldConductance; else FreeConductance, the far side's air), F_cond = h_m (rho_v - rho_s(Ts)) > 0 (g/m^2 s) with
    // h_m = h / (rho c_p) Le^(-2/3), and F_evap = h_m (rho_s(Ts) - rho_v) > 0 from wet faces (H4). The air piece gets -h A (Tair - Ts)
    // of heat and loses (gains) the condensed (evaporated) vapour.
    inline constexpr double AirDensity = 1.2;
    inline constexpr double AirHeatCapacity = 1005.0;
    // J per gram of water condensed or evaporated.
    inline constexpr double LatentJoulesPerGram = 2501.0;
    // Le^(-2/3) for air and water vapour (Lewis number 0.85).
    inline constexpr double LewisFactor = 1.114;
    inline constexpr double HeldConductance = 200.0;
    inline constexpr double FreeConductance = 5.0;
    // Liquid water (droplets) reaches the faces at this deposition velocity (m/s): fog wets surfaces slowly.
    inline constexpr double DropletDepositionSpeed = 0.01;

    // The thermal masses of the Matter Surface "Thermal mass" choices (J/m^2 K): thin metal, glass, wood or plaster, stone or concrete.
    inline constexpr double ThermalMasses[4] = {4000.0, 8000.0, 30000.0, 200000.0};

    inline double HeatTransfer(double speed)
    {
        return (std::min)(5.0 + 4.0 * speed, 25.0);
    }

    inline double MassTransfer(double heatTransfer)
    {
        return heatTransfer / (AirDensity * AirHeatCapacity) * LewisFactor;
    }

    // One skin step over `seconds` for faces of area `area` (m^2) beside an air piece of volume `volume` (m^3) whose temperature is
    // ambient + deltaT and vapour ambientVapor + v (g/m^3), the faces wet with `film` grams available to evaporate (H4; 0: dry).
    // Returns the grams condensed (negative: evaporated) onto the faces; updates Ts, v and deltaT.
    inline double SkinStep(double& skin, double& v, double& deltaT, double& film, double ambient, double ambientVapor, double base,
        double thermalMass, double conductance, double area, double volume, double speed, double seconds)
    {
        const double h = HeatTransfer(speed);
        const double hm = MassTransfer(h);
        const double air = ambient + deltaT;
        const double vapor = (std::max)(ambientVapor + v, 0.0);
        const double surfaceSaturation = SaturationVaporDensity(skin);
        double flux = hm * (vapor - surfaceSaturation);

        if(flux < 0.0)
        {
            flux = -(std::min)(-flux, film / ((std::max)(area * seconds, 1.0e-12)));
        }

        // Never more than half the air's excess over the faces' saturation in one step (the step cannot overshoot the dew point).
        const double limit = 0.5 * std::abs(vapor - surfaceSaturation) * volume / ((std::max)(area * seconds, 1.0e-12));
        flux = std::clamp(flux, -limit, limit);
        const double grams = flux * area * seconds;
        const double heat = h * (air - skin);
        skin += seconds * (heat + LatentJoulesPerGram * flux + conductance * (base - skin)) / thermalMass;
        v -= grams / volume;
        film += grams;
        deltaT -= seconds * heat * area / (AirDensity * AirHeatCapacity * volume);
        return grams;
    }
}
