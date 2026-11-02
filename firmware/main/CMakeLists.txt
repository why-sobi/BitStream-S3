idf_component_register(
    SRCS "main.cpp"
    INCLUDE_DIRS "."
    REQUIRES shared esp_psram spi_flash decode_bench net_bench
)
