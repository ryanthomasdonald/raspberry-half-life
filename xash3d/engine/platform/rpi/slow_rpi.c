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

#include <link.h>
#include <pthread.h>
#include <signal.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>
#include "common.h"
#include "client.h"
#include "library.h"
#include "rpi.h"
#include "hw/video.h"

#define SLOW_MS     16.7
#define MAX_LINES   500
#define MAX_MAPS    64
#define WRITE_FIRST 5.0 // seconds into the game: so that the file is never an old one
#define WRITE_EVERY 60.0

static const char *const names[RP_COUNT] =
{
	"other", "input", "commands", "game", "client", "view", "drawing", "hud", "scaling", "waiting", "sound", "saving", "files", "models",
};

typedef struct
{
	char   map[48]; // with the resolution, and whether it was the menu
	uint   frames, slow;
	double total, worst, spent[RP_COUNT];
} slowmap_t;

typedef struct
{
	char   text[200], map[48];
	int    cause;  // what took longest
	double work;
	uint   more;   // slow frames like it, right after it
	double worst;  // of those
	uint   last;   // the last one's frame
} slowline_t;

static struct
{
	int      on; // -1 no, 1 yes
	pthread_t main;
	int      stack[32], depth;
	double   since;            // the phase on top runs since
	double   spent[RP_COUNT];  // in this frame
	int      screens;          // drawn in this frame: more than one while loading
	int      loads;            // files read in this frame, and the slowest
	double   slowest;
	char     slowest_name[64];
	double   started;
	double   picture, memory;  // seconds to read a megabyte of each (SL_MeasureMemory)

	slowmap_t maps[MAX_MAPS];
	int      nummaps;
	slowline_t lines[MAX_LINES];
	uint     numlines; // ever
	qboolean unsaved, saved; // something new; written at all
	double   began;
	double   written;
	FILE     *csv;
	double   *ref_drawing; // libref_soft's own account
	double   last_drawing;
	double   *ref_late, last_late; // of that, while the HUD was drawn
} sl;

/*
==============
What the main thread is doing, 1000 times a second: a signal notes where it is. The notes of
frames that were too slow in play are kept, and written out as places in our libraries.
Where a Pi loses its time a PC can't tell: it waits for the memory at other places.
RHL_PROFILE=0 turns it off
==============
*/
#define PROF_FRAME  64   // notes of a frame
#define PROF_PLACES 2048
#define PROF_SHIFT  6    // bytes of code: 64 are one place

typedef struct
{
	byte   cause, module; // what took longest in its frame
	uint   place, count;
} profplace_t;

static struct
{
	int       on; // -1 no, 1 yes
	timer_t   timer;
	volatile int count;
	uintptr_t at[PROF_FRAME];
	struct { uintptr_t start, end, base; char name[24]; } modules[24];
	int       nummodules;
	profplace_t places[PROF_PLACES];
	uint      frames[RP_COUNT], notes[RP_COUNT];
} prof;

static void PR_Signal( int sig, siginfo_t *info, void *context )
{
#ifdef __aarch64__
	const uintptr_t pc = ((ucontext_t *)context )->uc_mcontext.pc;
#elif defined( __x86_64__ )
	const uintptr_t pc = ((ucontext_t *)context )->uc_mcontext.gregs[REG_RIP];
#else
	const uintptr_t pc = 0;
#endif
	const int n = prof.count;

	if( n < PROF_FRAME )
	{
		prof.at[n] = pc;
		prof.count = n + 1;
	}
}

static void PR_Start( void )
{
	const char *e = getenv( "RHL_PROFILE" );
	struct sigaction act = { 0 };
	struct sigevent  ev = { 0 };
	const struct itimerspec every = { { 0, 1000000 }, { 0, 1000000 } };

	prof.on = -1;
	if( e && *e && !atoi( e ))
		return;

	act.sa_sigaction = PR_Signal;
	act.sa_flags = SA_SIGINFO | SA_RESTART;
	sigemptyset( &act.sa_mask );
	ev.sigev_notify = SIGEV_THREAD_ID;
	ev.sigev_signo = SIGPROF;
	ev._sigev_un._tid = syscall( SYS_gettid );
	if( sigaction( SIGPROF, &act, NULL ) || timer_create( CLOCK_MONOTONIC, &ev, &prof.timer ))
		return;
	if( timer_settime( prof.timer, 0, &every, NULL ))
		timer_delete( prof.timer );
	else prof.on = 1;
}

static void PR_Stop( void )
{
	if( prof.on == 1 )
		timer_delete( prof.timer );
	prof.on = -1;
}

static int PR_AddModule( struct dl_phdr_info *info, size_t size, void *data )
{
	for( int i = 0; i < info->dlpi_phnum && prof.nummodules < ARRAYSIZE( prof.modules ); i++ )
	{
		const ElfW(Phdr) *ph = &info->dlpi_phdr[i];

		if( ph->p_type != PT_LOAD || !( ph->p_flags & PF_X ))
			continue;

		const char *name = Q_strrchr( info->dlpi_name, '/' );

		prof.modules[prof.nummodules].base = info->dlpi_addr;
		prof.modules[prof.nummodules].start = info->dlpi_addr + ph->p_vaddr;
		prof.modules[prof.nummodules].end = info->dlpi_addr + ph->p_vaddr + ph->p_memsz;
		Q_strncpy( prof.modules[prof.nummodules++].name, name ? name + 1 : info->dlpi_name[0] ? info->dlpi_name : "xash3d", sizeof( prof.modules[0].name ));
	}
	return 0;
}

static void PR_FrameDone( qboolean slow, int cause )
{
	const int n = prof.count;

	if( slow && prof.on == 1 )
	{
		if( !prof.nummodules )
			dl_iterate_phdr( PR_AddModule, NULL );

		prof.frames[cause]++;
		for( int i = 0; i < n; i++ )
		{
			int m;

			for( m = 0; m < prof.nummodules && ( prof.at[i] < prof.modules[m].start || prof.at[i] >= prof.modules[m].end ); m++ );
			if( m == prof.nummodules )
				continue;

			const uint place = ( prof.at[i] - prof.modules[m].base ) >> PROF_SHIFT;

			prof.notes[cause]++;
			for( uint h = place * 31 + m * 977 + cause, k = 0; k < 64; h++, k++ )
			{
				profplace_t *p = &prof.places[h % PROF_PLACES];

				if( p->count && ( p->place != place || p->module != m || p->cause != cause ))
					continue;
				p->place = place;
				p->module = m;
				p->cause = cause;
				p->count++;
				break;
			}
		}
	}
	prof.count = 0;
}

static int PR_Compare( const void *a, const void *b )
{
	const profplace_t *p = a, *q = b;

	return p->cause != q->cause ? p->cause - q->cause : p->count != q->count ? (int)q->count - (int)p->count : (int)p->place - (int)q->place;
}

static void PR_Write( file_t *f )
{
	static profplace_t sorted[PROF_PLACES];
	int n = 0;

	for( int i = 0; i < PROF_PLACES; i++ )
	{
		if( prof.places[i].count )
			sorted[n++] = prof.places[i];
	}
	if( !n )
		return;

	qsort( sorted, n, sizeof( sorted[0] ), PR_Compare );
	FS_Printf( f, "\nWhere the main thread was in slow frames (for the developer: module, place, times seen):" );
	for( int i = 0, cause = -1, inrow = 0, shown = 0; i < n; i++ )
	{
		if( sorted[i].cause != cause )
		{
			cause = sorted[i].cause;
			inrow = shown = 0;
			FS_Printf( f, "\n%s, %u frames, %u notes:", names[cause], prof.frames[cause], prof.notes[cause] );
		}
		if( shown++ >= 160 )
			continue;
		FS_Printf( f, "%s%c%x:%u", inrow++ % 16 ? " " : "\n", 'a' + sorted[i].module, sorted[i].place << PROF_SHIFT, sorted[i].count );
	}
	FS_Printf( f, "\nmodules:" );
	for( int m = 0; m < prof.nummodules; m++ )
	{
		for( int i = 0; i < n; i++ )
		{
			if( sorted[i].module != m )
				continue;
			FS_Printf( f, " %c=%s", 'a' + m, prof.modules[m].name );
			break;
		}
	}
	FS_Printf( f, "\n" );
}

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
	sl.screens += phase == RP_SCALING;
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

/*
Glass, smoke, the HUD and the fades read what is there already. The picture is in
memory that the display reads from too, which should be as fast as any other. Is it?
*/
static double SL_ReadSeconds( const void *memory, size_t size )
{
	typedef unsigned int uint4 __attribute__(( vector_size( 16 )));
	const uint4   *p = memory;
	volatile uint sink;
	uint4         sum = { 0 };
	const double  from = SL_Now();

	for( size_t i = 0; i < size / sizeof( *p ); i += 4 )
		sum ^= p[i] ^ p[i + 1] ^ p[i + 2] ^ p[i + 3];
	sink = sum[0] ^ sum[1] ^ sum[2] ^ sum[3];
	(void)sink;
	return ( SL_Now() - from ) * ( 1 << 20 ) / size;
}

static void SL_MeasureMemory( void )
{
	const uint32_t *picture = rv_frame();
	const size_t   size = (size_t)refState.width * refState.height * 4 & ~(size_t)63;
	byte           *other;

	sl.picture = -1.0; // (it was asked)
	if( !picture || size < ( 1 << 20 ) || !( other = malloc( size * 2 )))
		return;
	memset( other, 1, size * 2 ); // (the first half isn't in the caches any more)
	sl.memory = SL_ReadSeconds( (const void *)(((uintptr_t)other + 63 ) & ~(uintptr_t)63 ), size );
	sl.picture = SL_ReadSeconds( picture, size );
	free( other );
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
	if( sl.picture > 0.0 )
		FS_Printf( f, "To read a megabyte: %.2f ms from the picture, %.2f from other memory.\n\n", sl.picture * 1e3, sl.memory * 1e3 );
	else if( sl.picture < 0.0 )
		FS_Printf( f, "The picture is drawn in other memory, and copied to the display.\n\n" );
	for( int i = 0; i < sl.nummaps; i++ )
	{
		const slowmap_t *m = &sl.maps[i];

		FS_Printf( f, "%-22s %6u frames, %5u too slow, average %5.1f, worst %5.1f:", m->map, m->frames, m->slow, m->total / m->frames * 1e3, m->worst * 1e3 );
		for( int p = 0; p < RP_COUNT; p++ )
		{
			if( p != RP_WAIT && m->spent[p] / m->frames > 0.00005 )
				FS_Printf( f, " %s %.1f", names[p], m->spent[p] / m->frames * 1e3 );
		}
		FS_Printf( f, "\n" );
	}
	FS_Printf( f, "\nSlow frames (seconds into the map, ms):\n" );
	for( uint i = sl.numlines > MAX_LINES ? sl.numlines - MAX_LINES : 0; i < sl.numlines; i++ )
	{
		const slowline_t *line = &sl.lines[i % MAX_LINES];

		FS_Printf( f, "%s\n", line->text );
		if( line->more )
			FS_Printf( f, "%-22s         ... and %u more like it, the slowest %.1f\n", "", line->more, line->worst * 1e3 );
	}
	PR_Write( f );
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
		// most of it waits for the HUD, and is drawn with it
		double late = 0.0;

		if( !sl.ref_late )
			sl.ref_late = COM_GetProcAddress( ref.hInstance, "r_drawing_2d_seconds" );
		if( sl.ref_late )
		{
			late = *sl.ref_late - sl.last_late;
			sl.last_late = *sl.ref_late;
		}
		if( late >= 0.0 && late <= sl.spent[RP_HUD] && drawing >= late && drawing - late <= sl.spent[RP_VIEW] )
		{
			sl.spent[RP_VIEW] -= drawing - late;
			sl.spent[RP_HUD] -= late;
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
	{
		PR_FrameDone( false, 0 );
		return;
	}

	// the menu is another matter, and so is each resolution
	char label[48];
	slowmap_t *m = NULL;

	Q_snprintf( label, sizeof( label ), "%s %dx%d%s", clgame.mapname, refState.width, refState.height, sl.spent[RP_VIEW] > 0.0001 ? "" : " menu" );
	for( int i = sl.nummaps - 1; i >= 0 && !m; i-- )
	{
		if( !Q_strcmp( sl.maps[i].map, label ))
			m = &sl.maps[i];
	}

	if( !m )
	{
		if( sl.nummaps == MAX_MAPS )
			memmove( &sl.maps[0], &sl.maps[1], --sl.nummaps * sizeof( sl.maps[0] ));
		m = &sl.maps[sl.nummaps++];
		memset( m, 0, sizeof( *m ));
		Q_strncpy( m->map, label, sizeof( m->map ));
	}
	m->frames++;
	m->total += work;
	m->worst = Q_max( m->worst, work );
	for( int p = 0; p < RP_COUNT; p++ )
		m->spent[p] += sl.spent[p];

	if( !sl.saved )
		sl.unsaved = true;
	if( work * 1e3 <= SLOW_MS )
	{
		PR_FrameDone( false, 0 );
		return;
	}

	m->slow++;
	sl.unsaved = true;

	int cause = RP_OTHER;
	for( int p = 0; p < RP_COUNT; p++ )
	{
		if( p != RP_WAIT && sl.spent[p] > sl.spent[cause] )
			cause = p;
	}

	// (in play, and not when it is known what it waited for)
	PR_FrameDone( sl.spent[RP_VIEW] > 0.0001 && !sl.loads && cause != RP_SAVING, cause );

	// a resolution that is too much for the Pi makes hundreds of them
	slowline_t *l = sl.numlines ? &sl.lines[( sl.numlines - 1 ) % MAX_LINES] : NULL;

	if( l && !sl.loads && l->cause == cause && !Q_strcmp( l->map, label ) && host.framecount - l->last <= 10
		&& work < l->work * 1.4 && work > l->work * 0.7 )
	{
		l->more++;
		l->worst = Q_max( l->worst, work );
		l->last = host.framecount;
		return;
	}

	l = &sl.lines[sl.numlines++ % MAX_LINES];
	memset( l, 0, sizeof( *l ));
	Q_strncpy( l->map, label, sizeof( l->map ));
	l->cause = cause;
	l->work = work;
	l->last = host.framecount;

	int len = Q_snprintf( l->text, sizeof( l->text ), "%-22s %7.1f %6.1f:", label, cl.time, work * 1e3 );

	for( int p = 0; p < RP_COUNT && len > 0; p++ )
	{
		if( sl.spent[p] > 0.0005 )
			len += Q_max( 0, Q_snprintf( l->text + len, sizeof( l->text ) - len, " %s %.1f", names[p], sl.spent[p] * 1e3 ));
	}
	if( sl.screens > 1 && len > 0 )
		len += Q_max( 0, Q_snprintf( l->text + len, sizeof( l->text ) - len, " (%d screens)", sl.screens ));
	if( sl.loads && len > 0 )
		Q_snprintf( l->text + len, sizeof( l->text ) - len, " (%d: %s %.1f)", sl.loads, sl.slowest_name, sl.slowest * 1e3 );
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
		if( sl.on == 1 && !sl.csv )
			PR_Start();
		sl.began = sl.written = SL_Now();
	}
	if( sl.on != 1 )
		return;

	const double now = SL_Now();

	if( sl.started )
		SL_FrameDone( now );

	// (not in the middle of play for each slow frame)
	if( sl.unsaved && !sl.saved && !sl.csv && sl.picture == 0.0 )
		SL_MeasureMemory();
	if( sl.unsaved && now - sl.written > ( sl.saved ? WRITE_EVERY : WRITE_FIRST ))
		SL_Write();
}

void RPi_SlowFrameStart( void )
{
	if( sl.on != 1 )
		return;

	memset( sl.spent, 0, sizeof( sl.spent ));
	prof.count = 0; // (not the wait for the screen)
	sl.screens = 0;
	sl.loads = 0;
	sl.slowest = 0.0;
	sl.slowest_name[0] = 0;
	sl.depth = 0; // (an error may have left some)
	sl.started = sl.since = SL_Now();
}

void RPi_SlowShutdown( void )
{
	sl.ref_drawing = NULL;
	sl.ref_late = NULL;
	PR_Stop();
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
