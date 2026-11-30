# No REQUIRES list, matching Seeed's examples: the Watcher BSP relies on main seeing every
# component (its header pulls in esp_io_expander, esp_codec_dev, ... transitively).
# Wake-word models compiled in. hey_rock.tflite appears once training/train_overnight.sh has run.
set(lab_models "../models/hey_jarvis.tflite")
if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/../models/hey_rock.tflite")
    list(APPEND lab_models "../models/hey_rock.tflite")
endif()

# Espressif's esp_new_jpeg as a second JPEG decoder (toy.mirror decoder=1/2): LAB_NEW_JPEG=1 tools/lab.sh build hw.
# Off by default: ~5 ms faster per 416 px frame but costs ~7 KB of internal RAM (measured 2026-11-20), and the
# camera, not decoding, sets Camera FX's frame rate. After changing it, touch this file (CMake reads env at configure).
set(lab_jpeg_new_src "")
if(DEFINED ENV{LAB_NEW_JPEG} AND "$ENV{LAB_NEW_JPEG}" STREQUAL "1")
    set(lab_jpeg_new_src "jpeg_new.c")
endif()

idf_component_register(
    SRCS "lab_main.c" "lab_proto.c" "lab_registry.c" "tests_core.c"
         "tests_hw.c" "tests_radio.c" "lab_ui_port.c" "lab_qemu.c" "tests_wake.c" "mww.cc" "face_db.c"
         "lab_panel.c" "lab_sense.c" "tests_bench.c" "tests_toy.c" "toy_doom.c" "tests_himax_toys.c" ${lab_jpeg_new_src}
         "../../ui/ui.c"
    INCLUDE_DIRS "." "../../ui"
    EMBED_TXTFILES "../../protocol/catalog.json"
    EMBED_FILES ${lab_models})
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-format)

if(lab_jpeg_new_src)
    # Espressif's esp_new_jpeg (in the build as esp-dl's dependency) next to Seeed's esp_jpeg_simd: both define jpeg_dec_*.
    # Make a copy of esp_new_jpeg's library with every global it defines renamed lab_<name>, and link that (jpeg_new.c).
    set(lab_newjpeg_src "${CMAKE_CURRENT_LIST_DIR}/../managed_components/espressif__esp_new_jpeg/lib/${IDF_TARGET}/libesp_new_jpeg.a")
    set(lab_newjpeg_lib "${CMAKE_CURRENT_BINARY_DIR}/libesp_new_jpeg_lab.a")
    add_custom_command(
        OUTPUT "${lab_newjpeg_lib}"
        COMMAND sh "${CMAKE_CURRENT_LIST_DIR}/rename_syms.sh" "${CMAKE_NM}" "${CMAKE_OBJCOPY}" "${lab_newjpeg_src}" "${lab_newjpeg_lib}" lab_
        DEPENDS "${lab_newjpeg_src}" "${CMAKE_CURRENT_LIST_DIR}/rename_syms.sh"
        VERBATIM)
    add_custom_target(lab_newjpeg DEPENDS "${lab_newjpeg_lib}")
    add_dependencies(${COMPONENT_LIB} lab_newjpeg)
    target_link_libraries(${COMPONENT_LIB} PRIVATE "${lab_newjpeg_lib}")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE LAB_NEW_JPEG=1)
endif()

if(CONFIG_LAB_PLATFORM_QEMU)
    # QEMU doesn't model the ESP32-S3 ADC, and esp_adc's startup constructor busy-waits on it
    # forever. Replace the per-channel calibration with a no-op (see lab_qemu.c).
    target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=adc_calc_hw_calibration_code" "-u __wrap_adc_calc_hw_calibration_code")
endif()
