# Empty stand-in for Seeed's rlottie component (pulled in by their lvgl manifest).
# The lab doesn't use Lottie animations (LV_USE_RLOTTIE is off), and Seeed's real component
# passes an unquoted linker flag that breaks builds when the path contains a space.
idf_component_register()
