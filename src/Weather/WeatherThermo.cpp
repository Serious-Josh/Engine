#include "Weather/WeatherThermo.h"

#include <algorithm>
#include <cmath>

namespace Weather::Thermo
{
    double IceFraction(double temperature)
    {
        return std::clamp((Freezing - temperature) / 20.0, 0.0, 1.0);
    }

    double LatentHeat(double temperature)
    {
        const double ice = IceFraction(temperature);
        return LatentVaporization * (1.0 - ice) + LatentSublimation * ice;
    }

    double SaturationPressureWater(double temperature)
    {
        const double celsius = temperature - Freezing;
        return 611.2 * std::exp(17.67 * celsius / (temperature - 29.65));
    }

    double SaturationPressureIce(double temperature)
    {
        const double celsius = temperature - Freezing;
        return 611.2 * std::exp(22.46 * celsius / (temperature - 0.53));
    }

    double SaturationPressure(double temperature)
    {
        const double ice = IceFraction(temperature);
        return SaturationPressureWater(temperature) * (1.0 - ice) + SaturationPressureIce(temperature) * ice;
    }

    double SaturationMixingRatio(double temperature, double pressure)
    {
        // Capped below the pressure itself (hot, high air): at most 0.5 of the air's mass as vapour.
        const double vaporPressure = (std::min)(SaturationPressure(temperature), 0.5 * pressure);
        return Epsilon * vaporPressure / (pressure - (1.0 - Epsilon) * vaporPressure);
    }

    double SaturationMixingRatioSlope(double temperature, double pressure)
    {
        constexpr double Step = 0.01;
        return (SaturationMixingRatio(temperature + Step, pressure) - SaturationMixingRatio(temperature - Step, pressure)) /
            (2.0 * Step);
    }

    double Exner(double pressure)
    {
        return std::pow(pressure / ReferencePressure, Kappa);
    }

    double PotentialTemperature(double temperature, double pressure)
    {
        return temperature / Exner(pressure);
    }

    double TemperatureFromTheta(double theta, double pressure)
    {
        return theta * Exner(pressure);
    }

    double VirtualTemperature(double temperature, double vapor, double condensate)
    {
        return temperature * (1.0 + vapor / Epsilon) / (1.0 + vapor) / (1.0 + condensate);
    }

    double DewPoint(double vapor, double pressure)
    {
        // Inverse of Bolton's water formula.
        const double vaporPressure = (std::max)(pressure * vapor / (Epsilon + (1.0 - Epsilon) * vapor), 1.0e-3);
        const double logRatio = std::log(vaporPressure / 611.2);
        return Freezing + 243.5 * logRatio / (17.67 - logRatio);
    }

    double RelativeHumidity(double vapor, double temperature, double pressure)
    {
        return vapor / SaturationMixingRatio(temperature, pressure);
    }

    void LiftingCondensationLevel(double temperature, double vapor, double pressure, double& lclTemperature, double& lclPressure)
    {
        const double dewPoint = (std::min)(DewPoint(vapor, pressure), temperature);
        lclTemperature = 1.0 / (1.0 / (dewPoint - 56.0) + std::log(temperature / dewPoint) / 800.0) + 56.0;
        lclTemperature = (std::min)(lclTemperature, temperature);
        lclPressure = pressure * std::pow(lclTemperature / temperature, 1.0 / Kappa);
    }

    double SaturationAdjust(double& temperature, double& vapor, double& condensate, double pressure)
    {
        double changed = 0.0;

        for(int iteration = 0; iteration < 2; ++iteration)
        {
            const double saturation = SaturationMixingRatio(temperature, pressure);
            const double excess = vapor - saturation;

            if(excess < 0.0 && condensate <= 0.0)
            {
                break;
            }

            const double latent = LatentHeat(temperature);
            const double slope = SaturationMixingRatioSlope(temperature, pressure);
            double delta = excess / (1.0 + latent / HeatCapacity * slope);
            // Evaporation takes at most the condensate there is.
            delta = (std::max)(delta, -condensate);
            vapor -= delta;
            condensate += delta;
            temperature += latent / HeatCapacity * delta;
            changed += delta;
        }

        return changed;
    }

    double SaturatedTemperatureFromMse(double mse, double height, double pressure, double guess)
    {
        double temperature = guess;

        for(int iteration = 0; iteration < 6; ++iteration)
        {
            const double saturation = SaturationMixingRatio(temperature, pressure);
            const double latent = LatentHeat(temperature);
            const double residual = HeatCapacity * temperature + Gravity * height + latent * saturation - mse;
            const double derivative = HeatCapacity + latent * SaturationMixingRatioSlope(temperature, pressure);
            const double step = residual / derivative;
            temperature -= step;

            if(std::abs(step) < 1.0e-4)
            {
                break;
            }
        }

        return temperature;
    }
}
