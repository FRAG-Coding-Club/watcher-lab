#include <stdio.h>

#include "m_argv.h"

#include "doomgeneric.h"

pixel_t* DG_ScreenBuffer = NULL;

void M_FindResponseFile(void);
void D_DoomMain (void);


void doomgeneric_Create(int argc, char **argv)
{
	// save arguments
    myargc = argc;
    myargv = argv;

#ifdef DOOM_WATCHER
	DG_InitTables();  // WATCHER: tables moved out of .data (info.c, sounds.c, m_config.c)
#endif
	M_FindResponseFile();

#ifdef DOOM_WATCHER
	// WATCHER: I_FinishUpdate hands I_VideoBuffer straight to DG_DrawFrame, so there is no second framebuffer.
	DG_ScreenBuffer = NULL;
#else
	DG_ScreenBuffer = malloc(DOOMGENERIC_RESX * DOOMGENERIC_RESY * sizeof(pixel_t));
#endif

	DG_Init();

	D_DoomMain ();
}

