# doomgeneric (GPL-2.0, github.com/ozkl/doomgeneric @ e257a09), the engine sources for toy.doom.
# Copied from doomgeneric/doomgeneric/: the Makefile's SRC_DOOM list minus the X11 backend and
# w_file_stdc.c, plus src/dg_watcher.c (Watcher glue). Engine edits are few and marked "WATCHER:".
# The app (main/toy_doom.c) implements the DG_* platform functions; see include/doomgeneric_watcher.h.
file(GLOB doom_srcs "${CMAKE_CURRENT_LIST_DIR}/src/*.c")

idf_component_register(
    SRCS ${doom_srcs}
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "src"
    PRIV_REQUIRES heap
    LDFRAGMENTS "linker.lf")

target_compile_definitions(${COMPONENT_LIB} PRIVATE
    DOOMGENERIC_RESX=320 DOOMGENERIC_RESY=200 CMAP256=1 NORMALUNIX LINUX _DEFAULT_SOURCE)
# Old C: warnings off for this component only, GCC 14's new default errors downgraded (-fpermissive),
# x86-style signed char and no strict-aliasing assumptions, as DOOM was written for.
# dg_watcher.h is force-included into every file: it stubs every file-writing libc call (see there).
target_compile_options(${COMPONENT_LIB} PRIVATE
    -w -fpermissive -fsigned-char -fno-strict-aliasing
    -include "${CMAKE_CURRENT_LIST_DIR}/src/dg_watcher.h")
