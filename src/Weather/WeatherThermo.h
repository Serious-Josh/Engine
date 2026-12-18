#pragma once

// Atmosphere and weather S-20 (A1): moist thermodynamics shared by the column physics and the dynamics. SI units throughout:
// temperatures in K, pressures in Pa, mixing ratios in kg/kg, heights in m.

namespace Weather::Thermo
{
    inline constexpr double DryGasConstant = 287.04;
    inline constexpr double VaporGasConstant = 461.5;
    inline constexpr double HeatCapacity = 1004.64;
    inline constexpr double Gravity = 9.80665;
    inline constexpr double Kappa = DryGasConstant / HeatCapacity;
    inline constexpr double Epsilon = DryGasConstant / VaporGasConstant;
    inline constexpr double ReferencePressure = 100000.0;
    inline constexpr double LatentVaporization = 2.501e6;
    inline constexpr double LatentSublimation = 2.834e6;
    inline constexpr double LatentFusion = LatentSublimation - LatentVaporization;
    inline constexpr double Freezing = 273.15;
    inline constexpr double StefanBoltzmann = 5.670374e-8;
    inline constexpr double WaterDensity = 1000.0;
    inline constexpr double SolarConstant = 1361.0;
    inline constexpr double EarthRadius = 6.371e6;
    inline constexpr double EarthRotation = 7.2921e-5;

    // The ice share of condensate (0 above 0 C, 1 below -20 C, linear between: the mixed phase).
    double IceFraction(double temperature);
    // The latent heat of condensation at a temperature (vaporization and sublimation blended by the ice share).
    double LatentHeat(double temperature);
    // Saturation vapour pressure over water (Bolton 1980) and ice (Magnus), and over the mixed phase.
    double SaturationPressureWater(double temperature);
    double SaturationPressureIce(double temperature);
    double SaturationPressure(double temperature);
    // Saturation mixing ratio at a temperature and pressure (mixed phase), and its derivative with temperature.
    double SaturationMixingRatio(double temperature, double pressure);
    double SaturationMixingRatioSlope(double temperature, double pressure);

    double Exner(double pressure);
    double PotentialTemperature(double temperature, double pressure);
    double TemperatureFromTheta(double theta, double pressure);
    double VirtualTemperature(double temperature, double vapor, double condensate = 0.0);
    double DewPoint(double vapor, double pressure);
    double RelativeHumidity(double vapor, double temperature, double pressure);

    // The lifting condensation level of a parcel (Bolton 1980 eq. 15): its temperature (K) and pressure (Pa).
    void LiftingCondensationLevel(double temperature, double vapor, double pressure, double& lclTemperature, double& lclPressure);

    // Saturation adjustment at constant pressure and enthalpy: condenses supersaturation or evaporates condensate up to
    // saturation (two Newton steps). Returns the condensate change (positive: condensed).
    double SaturationAdjust(double& temperature, double& vapor, double& condensate, double pressure);

    // The temperature of saturated air with moist static energy h (cp T + g z + L qs(T, p)) at height z and pressure p.
    double SaturatedTemperatureFromMse(double mse, double height, double pressure, double guess);
}
