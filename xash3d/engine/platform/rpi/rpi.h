/*
rpi.h - Raspberry Half-Life's platform code, private parts

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.
*/
#ifndef PLATFORM_RPI_H
#define PLATFORM_RPI_H

void RPi_BeginFrame( void );
void RPi_DrawStats( void );
void RPi_ForgetCursor( void );

// slow_rpi.c: what a frame's time goes to. Phases nest: each is charged with its
// own time, without that of those inside it
typedef enum
{
	RP_OTHER,
	RP_INPUT,
	RP_COMMANDS,
	RP_GAME,     // the server: monsters, physics
	RP_CLIENT,
	RP_VIEW,     // the 3D view, up to
	RP_DRAWING,  // filling its pixels, on all cores
	RP_HUD,
	RP_SCALING,
	RP_WAIT,     // for the screen
	RP_SOUND,
	RP_SAVING,
	RP_FILES,
	RP_MODELS,
	RP_COUNT
} rpi_phase_t;

void RPi_Enter( rpi_phase_t phase );
void RPi_Leave( void );
void RPi_LoadedFile( const char *name, double seconds );
void RPi_SlowFrameEnd( void );
void RPi_SlowFrameStart( void );
void RPi_SlowShutdown( void );
extern qboolean rpi_measuring;     // a script plays: no frame of it counts
void RPi_Measured( const char *table ); // what it found, for slow-frames.txt
int FS_FailedWrites( void ); // (filesystem_engine.c)
struct fs_api_t;
void RPi_TimeFiles( struct fs_api_t *api );

#endif // PLATFORM_RPI_H
