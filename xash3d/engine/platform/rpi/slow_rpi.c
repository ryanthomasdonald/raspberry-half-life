/*
slow_rpi.c - Raspberry Half-Life: what slow frames were busy with

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.
*/

/*
For test images: a dip on the Pi can't be seen from here. With RHL_SLOW_LOG=1 the
engine keeps an account of each frame's work by what it was spent on, and writes
those that took longer than the screen gives them (a list, and a summary for each
map) to slow-frames.txt in the game's folder, at most once a minute.

RHL_FRAME_CSV=file: every frame, for tests on a PC.
*/

#include <pthread.h>
#include <time.h>
#include "common.h"
#include "client.h"
#include "library.h"
#include "rpi.h"

#define SLOW_MS     16.7
#define MAX_LINES   500
#define MAX_MAPS    32
#define WRITE_FIRST 5.0 // seconds into the game: so that the file is never an old one
#define WRITE_EVERY 60.0

static const char *const names[RP_COUNT] =
{
	"other", "input", "commands", "game", "client", "view", "drawing", "hud", "scaling", "waiting", "sound", "saving", "files", "models",
};

typedef struct
{
	char   map[32];
	uint   frames, slow;
	double total, worst, spent[RP_COUNT];
} slowmap_t;

static struct
{
	int      on; // -1 no, 1 yes
	pthread_t main;
	int      stack[32], depth;
	double   since;            // the phase on top runs since
	double   spent[RP_COUNT];  // in this frame
	int      loads;            // files read in this frame, and the slowest
	double   slowest;
	char     slowest_name[64];
	double   started;

	slowmap_t maps[MAX_MAPS];
	int      nummaps;
	char     lines[MAX_LINES][200];
	uint     numlines; // ever
	qboolean unsaved, saved; // something new; written at all
	double   began;
	double   written;
	FILE     *csv;
	double   *ref_drawing; // libref_soft's own account
	double   last_drawing;
} sl;

static double SL_Now( void )
{
	struct timespec t;

	clock_gettime( CLOCK_MONOTONIC, &t );
	return t.tv_sec + t.tv_nsec * 1e-9;
}

static void SL_Charge( double now )
{
	sl.spent[sl.depth ? sl.stack[sl.depth - 1] : RP_OTHER] += now - sl.since;
	sl.since = now;
}

void RPi_Enter( rpi_phase_t phase )
{
	if( sl.on != 1 || !pthread_equal( pthread_self(), sl.main ))
		return;
	SL_Charge( SL_Now( ));
	if( sl.depth < (int)ARRAYSIZE( sl.stack ))
		sl.stack[sl.depth] = phase;
	sl.depth++;
}

void RPi_Leave( void )
{
	if( sl.on != 1 || !pthread_equal( pthread_self(), sl.main ))
		return;
	SL_Charge( SL_Now( ));
	if( sl.depth > 0 )
		sl.depth--;
}

void RPi_LoadedFile( const char *name, double seconds )
{
	sl.loads++;
	if( seconds > sl.slowest )
	{
		sl.slowest = seconds;
		Q_strncpy( sl.slowest_name, name, sizeof( sl.slowest_name ));
	}
}

static void SL_Write( void )
{
	file_t *f = FS_Open( "slow-frames.txt", "w", true );

	sl.written = SL_Now();
	sl.unsaved = false;
	sl.saved = true;
	if( !f )
		return;

	const char *engine = getenv( "RHL_ENGINE" ); // the launcher knows

	FS_Printf( f, "Raspberry Half-Life: where the time goes (ms a frame; %.1f is 60 FPS)\n", SLOW_MS );
	FS_Printf( f, "Engine: %s. Running for %.1f minutes.\n", COM_StringEmptyOrNULL( engine ) ? "?" : engine, ( sl.written - sl.began ) / 60.0 );
	FS_Printf( f, "(A new file each time the game starts. The Pi has no clock: ignore the file's date.)\n\n" );
	for( int i = 0; i < sl.nummaps; i++ )
	{
		const slowmap_t *m = &sl.maps[i];

		FS_Printf( f, "%-10s %6u frames, %5u too slow, average %5.1f, worst %5.1f:", m->map, m->frames, m->slow, m->total / m->frames * 1e3, m->worst * 1e3 );
		for( int p = 0; p < RP_COUNT; p++ )
		{
			if( p != RP_WAIT && m->spent[p] / m->frames > 0.00005 )
				FS_Printf( f, " %s %.1f", names[p], m->spent[p] / m->frames * 1e3 );
		}
		FS_Printf( f, "\n" );
	}
	FS_Printf( f, "\nSlow frames (map, seconds into it, ms):\n" );
	for( uint i = sl.numlines > MAX_LINES ? sl.numlines - MAX_LINES : 0; i < sl.numlines; i++ )
		FS_Printf( f, "%s\n", sl.lines[i % MAX_LINES] );
	FS_Close( f );
}

static void SL_FrameDone( double now )
{
	const double work = now - sl.started;
	const qboolean playing = cls.state == ca_active && cls.signon == SIGNONS && !cls.changelevel;

	SL_Charge( now );

	// the drawing on all cores is timed by the renderer
	if( !sl.ref_drawing && ref.hInstance )
		sl.ref_drawing = COM_GetProcAddress( ref.hInstance, "r_drawing_seconds" );
	if( sl.ref_drawing )
	{
		const double drawing = *sl.ref_drawing - sl.last_drawing;

		sl.last_drawing = *sl.ref_drawing;
		if( drawing >= 0.0 && drawing <= sl.spent[RP_VIEW] )
		{
			sl.spent[RP_VIEW] -= drawing;
			sl.spent[RP_DRAWING] += drawing;
		}
	}

	if( sl.csv )
	{
		fprintf( sl.csv, "%u,%s,%.3f,%.3f", host.framecount, clgame.mapname, cl.time, work * 1e3 );
		for( int p = 0; p < RP_COUNT; p++ )
			fprintf( sl.csv, ",%.3f", sl.spent[p] * 1e3 );
		fprintf( sl.csv, ",%d,%s\n", sl.loads, sl.slowest_name );
	}

	if( !playing || !clgame.mapname[0] )
		return;

	slowmap_t *m = sl.nummaps ? &sl.maps[sl.nummaps - 1] : NULL;

	if( !m || Q_strcmp( m->map, clgame.mapname ))
	{
		if( sl.nummaps == MAX_MAPS )
			memmove( &sl.maps[0], &sl.maps[1], --sl.nummaps * sizeof( sl.maps[0] ));
		m = &sl.maps[sl.nummaps++];
		memset( m, 0, sizeof( *m ));
		Q_strncpy( m->map, clgame.mapname, sizeof( m->map ));
	}
	m->frames++;
	m->total += work;
	m->worst = Q_max( m->worst, work );
	for( int p = 0; p < RP_COUNT; p++ )
		m->spent[p] += sl.spent[p];

	if( !sl.saved )
		sl.unsaved = true;
	if( work * 1e3 <= SLOW_MS )
		return;

	char *line = sl.lines[sl.numlines++ % MAX_LINES];
	int len = Q_snprintf( line, sizeof( sl.lines[0] ), "%-9s %7.1f %6.1f:", clgame.mapname, cl.time, work * 1e3 );

	m->slow++;
	sl.unsaved = true;
	for( int p = 0; p < RP_COUNT && len > 0; p++ )
	{
		if( sl.spent[p] > 0.0005 )
			len += Q_max( 0, Q_snprintf( line + len, sizeof( sl.lines[0] ) - len, " %s %.1f", names[p], sl.spent[p] * 1e3 ));
	}
	if( sl.loads && len > 0 )
		Q_snprintf( line + len, sizeof( sl.lines[0] ) - len, " (%d: %s %.1f)", sl.loads, sl.slowest_name, sl.slowest * 1e3 );
}

// between two frames: before waiting for the screen, and after
void RPi_SlowFrameEnd( void )
{
	if( !sl.on )
	{
		const char *on = getenv( "RHL_SLOW_LOG" ), *csv = getenv( "RHL_FRAME_CSV" );

		if( csv && *csv )
			sl.csv = fopen( csv, "w" );
		if( sl.csv )
		{
			fprintf( sl.csv, "frame,map,time,work" );
			for( int p = 0; p < RP_COUNT; p++ )
				fprintf( sl.csv, ",%s", names[p] );
			fprintf( sl.csv, ",loads,slowest\n" );
		}
		sl.on = sl.csv || ( on && atoi( on )) ? 1 : -1;
		sl.main = pthread_self();
		sl.began = sl.written = SL_Now();
	}
	if( sl.on != 1 )
		return;

	const double now = SL_Now();

	if( sl.started )
		SL_FrameDone( now );

	// (not in the middle of play for each slow frame)
	if( sl.unsaved && now - sl.written > ( sl.saved ? WRITE_EVERY : WRITE_FIRST ))
		SL_Write();
}

void RPi_SlowFrameStart( void )
{
	if( sl.on != 1 )
		return;

	memset( sl.spent, 0, sizeof( sl.spent ));
	sl.loads = 0;
	sl.slowest = 0.0;
	sl.slowest_name[0] = 0;
	sl.depth = 0; // (an error may have left some)
	sl.started = sl.since = SL_Now();
}

void RPi_SlowShutdown( void )
{
	sl.ref_drawing = NULL;
	if( sl.on == 1 && sl.nummaps )
		SL_Write();
	if( sl.csv )
		fclose( sl.csv );
	sl.csv = NULL;
}

/*
Reading files goes through these (put in the filesystem's interface when it is loaded)
*/
static fs_api_t sl_fs;

static byte *SL_LoadFile( const char *path, fs_offset_t *size, qboolean gamedironly )
{
	if( sl.on != 1 )
		return sl_fs.LoadFile( path, size, gamedironly );
	RPi_Enter( RP_FILES );
	const double t = SL_Now();
	byte *p = sl_fs.LoadFile( path, size, gamedironly );
	if( pthread_equal( pthread_self(), sl.main ))
		RPi_LoadedFile( path, SL_Now() - t );
	RPi_Leave();
	return p;
}

static file_t *SL_Open( const char *path, const char *mode, qboolean gamedironly )
{
	if( sl.on != 1 )
		return sl_fs.Open( path, mode, gamedironly );
	RPi_Enter( RP_FILES );
	const double t = SL_Now();
	file_t *f = sl_fs.Open( path, mode, gamedironly );
	if( pthread_equal( pthread_self(), sl.main ))
		RPi_LoadedFile( path, SL_Now() - t );
	RPi_Leave();
	return f;
}

static search_t *SL_Search( const char *pattern, int caseinsensitive, int flags )
{
	RPi_Enter( RP_FILES );
	search_t *s = sl_fs.Search( pattern, caseinsensitive, flags );
	RPi_Leave();
	return s;
}

void RPi_TimeFiles( fs_api_t *api )
{
	sl_fs = *api;
	api->LoadFile = SL_LoadFile;
	api->Open = SL_Open;
	api->Search = SL_Search;
}
