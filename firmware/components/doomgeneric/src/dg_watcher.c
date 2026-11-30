// Watcher glue on the engine side: the in-memory WAD class, the libc stubs from dg_watcher.h, tracked
// allocations, and small accessors for the app (doomgeneric_watcher.h). Builds for ESP-IDF and, for the
// host test harness, for macOS/Linux (no ESP_PLATFORM).
#include "doomtype.h"
#include "d_event.h"
#include "i_video.h"
#include "w_file.h"
#include "doomstat.h"
#include "g_game.h"

// Use the real libc in this file.
#undef fopen
#undef mkdir
#undef remove
#undef rename
#undef system
#undef exit
#undef printf
#undef vprintf
#undef fprintf
#undef vfprintf
#undef puts
#undef putchar
#undef fflush
#undef malloc
#undef calloc
#undef realloc
#undef free
#undef strdup

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#define DG_CAPS_PSRAM (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
static void *raw_alloc(size_t n) { return heap_caps_malloc(n, DG_CAPS_PSRAM); }
static void *raw_realloc(void *p, size_t n) { return heap_caps_realloc(p, n, DG_CAPS_PSRAM); }
static void raw_free(void *p) { heap_caps_free(p); }
#else
static void *raw_alloc(size_t n) { return malloc(n); }
static void *raw_realloc(void *p, size_t n) { return realloc(p, n); }
static void raw_free(void *p) { free(p); }
#endif

// ---------------------------------------------------------------- tracked allocations
// Every engine malloc goes through here, so DG_FreeAll can release whatever the engine never freed
// (DOOM frees little: it expects the process to exit). Only the game task allocates; DG_FreeAll runs
// after that task is gone, so no locking.

typedef struct blk {
    struct blk *prev, *next;
    size_t size;
    uint32_t pad;  // header stays 16 bytes: keeps the caller's pointer 16-byte aligned if the heap's is
} blk_t;

static blk_t *s_blocks;
static size_t s_heap_bytes, s_zone_bytes;

static void link_blk(blk_t *b)
{
    b->prev = NULL;
    b->next = s_blocks;
    if (s_blocks) s_blocks->prev = b;
    s_blocks = b;
    s_heap_bytes += b->size;
}

static void unlink_blk(blk_t *b)
{
    if (b->prev) b->prev->next = b->next;
    else s_blocks = b->next;
    if (b->next) b->next->prev = b->prev;
    s_heap_bytes -= b->size;
}

void *DG_malloc(size_t n)
{
    blk_t *b = raw_alloc(sizeof(blk_t) + n);
    if (!b) return NULL;
    b->size = n;
    link_blk(b);
    return b + 1;
}

void *DG_calloc(size_t n, size_t size)
{
    size_t total = n * size;
    if (size && total / size != n) return NULL;
    void *p = DG_malloc(total);
    if (p) memset(p, 0, total);
    return p;
}

void DG_free(void *p)
{
    if (!p) return;
    blk_t *b = (blk_t *)p - 1;
    unlink_blk(b);
    raw_free(b);
}

void *DG_realloc(void *p, size_t n)
{
    if (!p) return DG_malloc(n);
    if (!n) {
        DG_free(p);
        return NULL;
    }
    blk_t *b = (blk_t *)p - 1;
    unlink_blk(b);
    blk_t *nb = raw_realloc(b, sizeof(blk_t) + n);
    if (!nb) {
        link_blk(b);  // the old block is still valid
        return NULL;
    }
    nb->size = n;
    link_blk(nb);
    return nb + 1;
}

char *DG_strdup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *d = DG_malloc(n);
    if (d) memcpy(d, s, n);
    return d;
}

// ---------------------------------------------------------------- zone heap and framebuffer

// toy.doom keeps the engine (and so the zone) alive between launches, paused, so the zone is a fixed size
// rather than "whatever is free". Lumps are read from flash into the zone and cached there, as vanilla DOOM
// did from disk; DG_ZONE_KB (host test) overrides. Sizing measured on the host: see doomgeneric_watcher.h.
#ifndef DG_ZONE_KB_DEFAULT
#define DG_ZONE_KB_DEFAULT 3072
#endif
#define ZONE_MIN (2 * 1024 * 1024)

unsigned char *DG_ZoneBase(int *size)
{
    size_t want = (size_t)DG_ZONE_KB_DEFAULT * 1024;
#ifndef ESP_PLATFORM
    if (getenv("DG_ZONE_KB")) want = (size_t)atoi(getenv("DG_ZONE_KB")) * 1024;
#endif
    unsigned char *p = DG_malloc(want);
    while (!p && want > ZONE_MIN) {  // fragmented PSRAM: settle for less (more lump reloads, same game)
        want -= 256 * 1024;
        p = DG_malloc(want);
    }
    if (!p) {
        DG_printf("Unable to allocate %u KB of PSRAM for the zone heap\n", (unsigned)(want / 1024));
        DG_exit(-1);
    }
    s_zone_bytes = want;
    *size = (int)want;
    DG_printf("zone memory: %u KB\n", (unsigned)(want / 1024));
    return p;
}

static void *s_video;
static bool s_video_internal;

void *DG_AllocVideoBuffer(size_t n)
{
#ifdef ESP_PLATFORM
    // PSRAM: the engine stays allocated while toy.doom is paused between launches, and 64 KB of internal
    // RAM held that long would starve Wi-Fi and the other tests.
    s_video = heap_caps_malloc(n, DG_CAPS_PSRAM);
#else
    s_video = malloc(n);
#endif
    if (!s_video) {
        DG_printf("Unable to allocate the %u-byte framebuffer\n", (unsigned)n);
        DG_exit(-1);
    }
    memset(s_video, 0, n);
    return s_video;
}

void DG_FreeAll(void)
{
    while (s_blocks) {
        blk_t *b = s_blocks;
        unlink_blk(b);
        raw_free(b);
    }
    s_heap_bytes = 0;
    s_zone_bytes = 0;
    if (s_video) {
#ifdef ESP_PLATFORM
        heap_caps_free(s_video);
#else
        free(s_video);
#endif
    }
    s_video = NULL;
    s_video_internal = false;
}

size_t DG_ZoneBytes(void) { return s_zone_bytes; }
size_t DG_HeapBytes(void) { return s_heap_bytes; }
bool DG_VideoInternal(void) { return s_video_internal; }

// ---------------------------------------------------------------- the WAD, used in place

static const char *s_wad_name;
static const void *s_wad_data;
static size_t s_wad_len;
static size_t (*s_wad_reader)(unsigned int offset, void *buf, size_t len);
static size_t s_wad_read_bytes;
static wad_file_t s_wad;
extern wad_file_class_t dg_wad_file;

void DG_SetWad(const char *name, const void *data, size_t len)
{
    s_wad_name = name;
    s_wad_data = data;
    s_wad_len = len;
}

void DG_SetWadReader(const char *name, size_t len, size_t (*read)(unsigned int offset, void *buf, size_t len))
{
    s_wad_name = name;
    s_wad_data = NULL;
    s_wad_len = len;
    s_wad_reader = read;
}

size_t DG_WadBytesRead(void) { return s_wad_read_bytes; }
size_t DG_WadLength(void) { return s_wad_len; }

int DG_WadAvailable(const char *name)
{
    return (s_wad_data || s_wad_reader) && s_wad_name && !strcasecmp(name, s_wad_name);
}

static wad_file_t *wad_open(char *path)
{
    if (!DG_WadAvailable(path)) return NULL;
    s_wad.file_class = &dg_wad_file;
    // Mapped: lumps used in place (the engine only reads them; checked with a read-only mmap on the host).
    // Reader: mapped = NULL, so W_CacheLumpNum reads each lump into the zone, purgeable, like vanilla DOOM.
    s_wad.mapped = (byte *)s_wad_data;
    s_wad.length = (unsigned int)s_wad_len;
    return &s_wad;
}

static void wad_close(wad_file_t *f) { (void)f; }

static size_t wad_read(wad_file_t *f, unsigned int offset, void *buf, size_t len)
{
    if (offset >= f->length) return 0;
    if (len > f->length - offset) len = f->length - offset;
    s_wad_read_bytes += len;
    if (f->mapped) {
        memcpy(buf, f->mapped + offset, len);
        return len;
    }
    return s_wad_reader(offset, buf, len);
}

wad_file_class_t dg_wad_file = {wad_open, wad_close, wad_read};

// ---------------------------------------------------------------- tables kept out of internal RAM

// Initialised tables the engine modifies (or might) live as a const image in flash plus a zeroed copy in
// .bss, which linker.lf puts in PSRAM; as plain initialised .data they'd take ~60 KB of internal RAM.
// Each patched file ("WATCHER: run-time copy") has an init function that copies its images.
void DG_Init_d_items(void);
void DG_Init_f_finale(void);
void DG_Init_g_game(void);
void DG_Init_hu_stuff(void);
void DG_Init_info(void);
void DG_Init_p_spec(void);
void DG_Init_r_draw(void);
void DG_Init_p_switch(void);
void DG_Init_r_bsp(void);
void DG_Init_wi_stuff(void);

void DG_InitTables(void)
{
    DG_InitInfoTables();    // states, mobjinfo
    DG_InitSoundTables();   // S_music, S_sfx
    DG_InitConfigTables();  // the config variable lists
    DG_Init_d_items();
    DG_Init_f_finale();
    DG_Init_g_game();
    DG_Init_hu_stuff();
    DG_Init_info();
    DG_Init_p_spec();
    DG_Init_r_draw();
    DG_Init_p_switch();
    DG_Init_r_bsp();
    DG_Init_wi_stuff();
}

// ---------------------------------------------------------------- frame and input helpers

extern byte *I_VideoBuffer;
extern boolean palette_changed;
extern struct color colors[256];

const uint8_t *DG_VideoBuffer(void) { return I_VideoBuffer; }

bool DG_TakePalette(uint16_t lut[256])
{
    if (!palette_changed) return false;
    palette_changed = false;
    for (int i = 0; i < 256; i++) {
        uint16_t v = (uint16_t)(((colors[i].r & 0xF8) << 8) | ((colors[i].g & 0xFC) << 3) | (colors[i].b >> 3));
        lut[i] = (uint16_t)((v >> 8) | (v << 8));  // the panel takes big-endian RGB565
    }
    return true;
}

void Z_WatcherStats(size_t *used, size_t *locked);
void DG_ZoneUsage(size_t *used, size_t *locked) { Z_WatcherStats(used, locked); }

void DG_RestartLevel(void)
{
    // The engine's own "new game" path, on the current episode/map/skill: a fresh player at the start.
    G_DeferedInitNew(gameskill, gameepisode, gamemap);
}

int DG_GameTic(void) { return gametic; }

void DG_PostMouseTurn(int dx)
{
    event_t ev = {0};
    ev.type = ev_mouse;
    ev.data1 = 0;  // no mouse buttons
    ev.data2 = dx;
    ev.data3 = 0;
    D_PostEvent(&ev);
}

// ---------------------------------------------------------------- libc stubs (see dg_watcher.h)

FILE *DG_fopen(const char *path, const char *mode)
{
    (void)path;
    (void)mode;
    errno = ENOENT;  // no filesystem: config, savegames, screenshots, demos all fail cleanly
    return NULL;
}

int DG_mkdir(const char *path, ...)
{
    (void)path;
    errno = EROFS;
    return -1;
}

int DG_remove(const char *path)
{
    (void)path;
    errno = EROFS;
    return -1;
}

int DG_rename(const char *from, const char *to)
{
    (void)from;
    (void)to;
    errno = EROFS;
    return -1;
}

int DG_system(const char *cmd)
{
    (void)cmd;
    return -1;
}

// Output: collected into whole lines. stderr text is also kept as the error message for DG_exit.
static char s_line[200];
static size_t s_line_len;
static char s_err[200];
static size_t s_err_len;

static void out_char(char c, bool err)
{
    if (err && s_err_len < sizeof(s_err) - 1 && !(c == '\n' && (s_err_len == 0 || s_err[s_err_len - 1] == ' '))) {
        s_err[s_err_len++] = c == '\n' ? ' ' : c;
        s_err[s_err_len] = 0;
    }
    if (c == '\n' || s_line_len == sizeof(s_line) - 1) {
        s_line[s_line_len] = 0;
        if (s_line_len) DG_Log(s_line);
        s_line_len = 0;
        if (c == '\n') return;
    }
    s_line[s_line_len++] = c;
}

static int out_v(bool err, const char *fmt, va_list ap)
{
    char tmp[512];
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    for (const char *p = tmp; *p; p++) out_char(*p, err);
    return n;
}

int DG_vprintf(const char *fmt, va_list ap) { return out_v(false, fmt, ap); }

int DG_printf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = out_v(false, fmt, ap);
    va_end(ap);
    return n;
}

int DG_vfprintf(FILE *f, const char *fmt, va_list ap) { return out_v(f == stderr, fmt, ap); }

int DG_fprintf(FILE *f, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = out_v(f == stderr, fmt, ap);
    va_end(ap);
    return n;
}

int DG_puts(const char *s)
{
    for (; *s; s++) out_char(*s, false);
    out_char('\n', false);
    return 1;
}

int DG_putchar(int c)
{
    out_char((char)c, false);
    return c;
}

int DG_fflush(FILE *f)
{
    (void)f;
    return 0;
}

void DG_exit(int code)
{
    if (s_line_len) out_char('\n', false);
    while (s_err_len && s_err[s_err_len - 1] == ' ') s_err[--s_err_len] = 0;
    DG_Exited(code, s_err_len ? s_err : (code ? "the engine stopped with an error" : "the engine quit"));
}
