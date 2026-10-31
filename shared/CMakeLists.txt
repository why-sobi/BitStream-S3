# shared/ is header-only and used by both sides:
#  - host:     the root CMakeLists.txt adds shared/include to its include path (this file isn't used there)
#  - firmware: firmware/CMakeLists.txt lists this directory in EXTRA_COMPONENT_DIRS, so ESP-IDF
#              registers it as a component named "shared" (`REQUIRES shared` in a component to use it)
if(ESP_PLATFORM)
    idf_component_register(INCLUDE_DIRS "include")
    # The firmware's counterpart of BITSTREAM_BUILD_HOST (host/CMakeLists.txt): selects the ESP32 side of the
    # shared headers. INTERFACE = applies to every component that REQUIRES shared.
    target_compile_definitions(${COMPONENT_LIB} INTERFACE BITSTREAM_BUILD_ESP32)
endif()
