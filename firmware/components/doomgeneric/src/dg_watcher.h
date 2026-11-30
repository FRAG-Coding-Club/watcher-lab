// Force-included ahead of every engine source file (CMakeLists.txt: -include dg_watcher.h).
//
// Makes "the engine never writes flash" true by construction, whatever code path runs:
//   fopen / mkdir / remove / rename / system  -> stubs that fail (there is no filesystem for DOOM)
//   exit                                      -> DG_exit: hands the error to the app, never returns
//   printf / puts / putchar / fprintf / ...   -> whole lines to DG_Log (stdout carries the WLP protocol)
//   malloc / calloc / realloc / free / strdup -> tracked PSRAM allocations, all freed by DG_FreeAll
// The system headers are included first so their declarations are not renamed.
#pragma once
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "doomgeneric_watcher.h"

#define DOOM_WATCHER 1

FILE *DG_fopen(const char *path, const char *mode);
int DG_mkdir(const char *path, ...);
int DG_remove(const char *path);
int DG_rename(const char *from, const char *to);
int DG_system(const char *cmd);
void DG_exit(int code) __attribute__((noreturn));
int DG_printf(const char *fmt, ...);
int DG_vprintf(const char *fmt, va_list ap);
int DG_fprintf(FILE *f, const char *fmt, ...);
int DG_vfprintf(FILE *f, const char *fmt, va_list ap);
int DG_puts(const char *s);
int DG_putchar(int c);
int DG_fflush(FILE *f);
void *DG_malloc(size_t n);
void *DG_calloc(size_t n, size_t size);
void *DG_realloc(void *p, size_t n);
void DG_free(void *p);
char *DG_strdup(const char *s);

// Engine hooks (patched call sites are marked "WATCHER:" in the sources).
void *DG_AllocVideoBuffer(size_t n);
unsigned char *DG_ZoneBase(int *size);
int DG_WadAvailable(const char *name);
void DG_InitTables(void);        // run-time copies of the big initialised tables (dg_watcher.c)
void DG_InitInfoTables(void);    // info.c
void DG_InitSoundTables(void);   // sounds.c
void DG_InitConfigTables(void);  // m_config.c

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
#define fopen DG_fopen
#define mkdir DG_mkdir
#define remove DG_remove
#define rename DG_rename
#define system DG_system
#define exit DG_exit
#define printf DG_printf
#define vprintf DG_vprintf
#define fprintf DG_fprintf
#define vfprintf DG_vfprintf
#define puts DG_puts
#define putchar DG_putchar
#define fflush DG_fflush
#define malloc DG_malloc
#define calloc DG_calloc
#define realloc DG_realloc
#define free DG_free
#define strdup DG_strdup
