# Atmosphere follow-up: the weather simulation's numerical core (thermodynamics, column physics, dynamical core, planet, Global and
# Local/Regional tiers). It runs minutes of CPU work per new game, so in Debug it is still compiled optimised (no /RTC, /O2) unless
# ENGINE_WEATHER_DEBUG_OPTIMIZED is OFF (for stepping through it in a debugger). The rest of the weather (the field, the system, the
# profiles) stays in EngineCore with the normal flags.
option(ENGINE_WEATHER_DEBUG_OPTIMIZED "Compile the weather simulation core optimised in Debug builds" ON)

if(MSVC AND ENGINE_WEATHER_DEBUG_OPTIMIZED)
    # Directory scope: only the targets below see this; /RTC1 cannot be combined with /O2.
    set(CMAKE_CXX_FLAGS_DEBUG "/O2 /Ob2")
endif()

add_library(EngineWeatherCore STATIC
    WeatherThermo.cpp
    WeatherColumn.cpp
    WeatherDynamics.cpp
    WeatherPlanet.cpp
    WeatherLocal.cpp
    WeatherGlobal.cpp
)
target_include_directories(EngineWeatherCore PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/..")
target_compile_features(EngineWeatherCore PUBLIC cxx_std_23)
# Follow-up item 2: climate bake snapshots are zstd frames.
target_link_libraries(EngineWeatherCore PRIVATE zstd)
