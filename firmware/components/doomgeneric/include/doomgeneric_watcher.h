// doomgeneric (GPL-2.0, github.com/ozkl/doomgeneric) as an ESP-IDF component for Watcher Lab's toy.doom.
// This is the only engine header the app sees: the engine's own headers (config.h, info.h, tables.h, ...)
// stay private to the component.
//
// Built with CMAP256 at 320x200: the engine draws 8-bit palette indices; the app converts them itself.
// Nothing in the engine can write files: fopen/mkdir/remove/rename are stubbed for the whole component
// (src/dg_watcher.h), savegames are disabled, and there is no sound.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DG_RESX 320
#define DG_RESY 200

// ---- Engine entry points ----
void doomgeneric_Create(int argc, char **argv);  // runs D_DoomMain up to and including the first tick
void doomgeneric_Tick(void);                     // one pass of the game loop (runs >= 1 tic, draws a frame)

// ---- Implemented by the app (doomgeneric's platform interface) ----
void DG_Init(void);
void DG_DrawFrame(void);  // the frame is in DG_VideoBuffer()
void DG_SleepMs(uint32_t ms);
uint32_t DG_GetTicksMs(void);
int DG_GetKey(int *pressed, unsigned char *key);  // 1 and fills both if a key event is pending
void DG_SetWindowTitle(const char *title);

// ---- Watcher additions, implemented by the app ----
void DG_StartTic(void);                                         // once per ticcmd, before DG_GetKey polling
void DG_Exited(int code, const char *msg) __attribute__((noreturn));  // engine called exit() / I_Error
void DG_Log(const char *line);                                  // one complete line of engine output

// ---- Provided by the component (src/dg_watcher.c) ----
// The WAD the engine opens when asked for `name` (e.g. "doom1.wad"). Lumps are used in place (the engine's
// "mapped" WAD path), so `data` must stay valid and readable until the engine has stopped. Read-only is fine.
void DG_SetWad(const char *name, const void *data, size_t len);
// Or: no mapping, lumps are read on demand through `read` (from the game task) into the zone, where DOOM
// caches them (purgeable) as it did from disk. `read` returns the bytes read.
void DG_SetWadReader(const char *name, size_t len, size_t (*read)(unsigned int offset, void *buf, size_t len));
size_t DG_WadBytesRead(void);             // bytes the engine has read from the WAD so far
size_t DG_WadLength(void);                // length given to DG_SetWad / DG_SetWadReader
void DG_ZoneUsage(size_t *used, size_t *locked);  // zone in use; of that, not purgeable (game task / paused)
const uint8_t *DG_VideoBuffer(void);      // DG_RESX x DG_RESY palette indices
bool DG_TakePalette(uint16_t lut[256]);   // palette changed since last call: fill big-endian RGB565, true
void DG_PostMouseTurn(int dx);            // turn like a mouse moving dx (positive = right); game task only
void DG_RestartLevel(void);               // restart the current level from scratch; game task only
int DG_GameTic(void);                     // tics played since the engine started
void DG_FreeAll(void);                    // free every engine allocation; only once the engine task is gone
size_t DG_ZoneBytes(void);                // size of the zone heap (0 before Z_Init)
size_t DG_HeapBytes(void);                // engine allocations outstanding, zone included
bool DG_VideoInternal(void);              // the framebuffer landed in internal RAM

// ---- Key codes (doomkeys.h) ----
#define DG_KEY_RIGHTARROW 0xae
#define DG_KEY_LEFTARROW 0xac
#define DG_KEY_UPARROW 0xad
#define DG_KEY_DOWNARROW 0xaf
#define DG_KEY_STRAFE_L 0xa0
#define DG_KEY_STRAFE_R 0xa1
#define DG_KEY_USE 0xa2
#define DG_KEY_FIRE 0xa3
#define DG_KEY_RSHIFT (0x80 + 0x36)  // run

#ifdef __cplusplus
}
#endif
