idf_component_register(
    SRCS "decode_bench.cpp" "frame_store.cpp" "jpeg_slice.cpp"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES esp_partition esp_timer esp_psram esp_driver_tsens esp_driver_dma esp_rom lwip shared net_bench
    LDFRAGMENTS "esp_new_jpeg_iram.lf"
)

# Write the packed test frames into the `frames` partition as part of `idf.py flash`
# (`idf.py app-flash` skips it, so iterating on code doesn't re-upload ~6 MB).
set(frames_bin "${CMAKE_CURRENT_LIST_DIR}/../../bench/frames.bin")
if(EXISTS "${frames_bin}")
    esptool_py_flash_to_partition(flash "frames" "${frames_bin}")
else()
    message(WARNING "bench/frames.bin not found: run `python tools/pack_frames.py` (see DEVELOPMENT.md)")
endif()
