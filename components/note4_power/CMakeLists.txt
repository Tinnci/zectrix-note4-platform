idf_component_register(
    SRCS "note4_power_service.cc" "note4_power_telemetry.cc"
    INCLUDE_DIRS "include"
    REQUIRES note4_log note4_board
)

target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_17)
