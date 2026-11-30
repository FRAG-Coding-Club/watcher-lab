cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# LVGL allocates through these (LV_MEM_CUSTOM=y, LV_MEM_CUSTOM_INCLUDE="esp_heap_caps.h" in sdkconfig.defaults):
# PSRAM first, internal RAM only if PSRAM is full. LVGL objects are small, so plain malloc() would put them
# all in internal RAM (SPIRAM_MALLOC_ALWAYSINTERNAL=1024).
idf_build_set_property(COMPILE_DEFINITIONS "LV_MEM_CUSTOM_ALLOC(s)=heap_caps_malloc_prefer(s,2,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT,MALLOC_CAP_DEFAULT)" APPEND)
idf_build_set_property(COMPILE_DEFINITIONS "LV_MEM_CUSTOM_REALLOC(p,s)=heap_caps_realloc_prefer(p,s,2,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT,MALLOC_CAP_DEFAULT)" APPEND)
idf_build_set_property(COMPILE_DEFINITIONS "LV_MEM_CUSTOM_FREE=free" APPEND)
# LCD QSPI clock. Seeed's BSP uses 40 MHz: full-screen fills 51 fps. 80 MHz gives 91 fps and looked clean on our
# Watcher (checked by eye 2026-11-19), so it's the default. Override: LAB_LCD_MHZ=40 tools/lab.sh build hw.
# CMake reads this only when it configures: after changing it, touch this file (or delete the build dir).
if(DEFINED ENV{LAB_LCD_MHZ})
  set(LAB_LCD_MHZ $ENV{LAB_LCD_MHZ})
else()
  set(LAB_LCD_MHZ 80)
endif()
idf_build_set_property(COMPILE_DEFINITIONS "DRV_LCD_PIXEL_CLK_HZ=(${LAB_LCD_MHZ}*1000*1000)" APPEND)
message(STATUS "watcher-lab: LCD QSPI clock ${LAB_LCD_MHZ} MHz")
# Audio DMA ring per direction: 4 blocks of 120 frames = 30 ms at 16 kHz (IDF default: 6 x 240 = 90 ms, which made
# played audio wait ~75 ms). Readers must come back within ~30 ms: WakeNet frames are 32 ms with a few ms of compute.
idf_build_set_property(COMPILE_DEFINITIONS "BSP_I2S_DMA_DESC_NUM=4" APPEND)
idf_build_set_property(COMPILE_DEFINITIONS "BSP_I2S_DMA_FRAME_NUM=120" APPEND)
project(watcher_lab)
