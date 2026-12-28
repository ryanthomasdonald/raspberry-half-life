/*
vid_rpi.c - Raspberry Half-Life video: the software renderer's frames go to
src/platform (DRM/KMS on the Pi, PPM files on a PC), scaled to the screen

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.
*/
#include "platform/platform.h"
#if XASH_VIDEO == VIDEO_RPI
#include "common.h"
#include "client.h"
#include "vid_common.h"
#include "library.h"
#include "rpi.h"
#include "hw/video.h"
#include "hw/input.h"
#include "hw/stats.h"

/*
The display always stays in its own native mode; a video mode here is only the
size of the game's frame, which the scaler fits to the screen.

The renderer draws straight into our frame (XRGB8888, as the screen's own: see
R_AllocScreen in ref/soft), and the scaler enlarges it onto the screen, on all cores.
*/

static vidmode_t vidmodes[] =
{
	{ "320 x 240", 320, 240 },
	{ "400 x 300", 400, 300 },
	{ "512 x 384", 512, 384 },
	{ "640 x 480", 640, 480 },
	{ "800 x 600", 800, 600 }, // an exact 2x on 1920x1200
	{ "1024 x 768", 1024, 768 },
	{ "1280 x 960", 1280, 960 },
	{ "640 x 360 (wide)", 640, 360 },
	{ "640 x 400 (wide)", 640, 400 },
	{ "960 x 540 (wide)", 960, 540 }, // an exact 2x on 1920x1080
	{ "960 x 600 (wide)", 960, 600 }, // an exact 2x on 1920x1200, all of it
	{ "1280 x 720 (wide)", 1280, 720 },
	{ "1280 x 800 (wide)", 1280, 800 },
};

#define DEFAULT_WIDTH  800
#define DEFAULT_HEIGHT 600

static struct
{
	qboolean up;
	rv_info  info;
	int      width, height;
	uint32_t *own;
	int      vsync;
	int      shown; // frames so far
	int saved_w, saved_h; // the mode in video.cfg
	int      failed; // writes to the card, as the panel says
	int      mouse_hz; // so too
	vidmode_t *modes[ARRAYSIZE( vidmodes )]; // those that fit on this screen
	int      num_modes;
} vid_rpi;

// the display's lines at the foot of the verbose stats panel
static void VID_StatsLines( void )
{
	rst_line l[RST_MAX_VIDEO];
	rv_timing t;
	rv_info *i = &vid_rpi.info;
	const uint white = 0xffffff, grey = 0xaaaaaa, yellow = 0xffd23c;
	int n = 0;

	const char *engine = getenv( "RHL_ENGINE" ); // which build this is: the launcher knows

	rv_get_timing( &t );
	rv_get_info( i );
#define LINE( lab, col, ... ) \
	do { l[n].label = lab; l[n].colour = col; Q_snprintf( l[n].value, sizeof( l[n].value ), __VA_ARGS__ ); n++; } while( 0 )
	if( engine && *engine )
	{
		LINE( "ENGINE", white, "%s", engine );
		for( char *c = l[n - 1].value; *c; c++ )
			*c = Q_toupper( *c );
	}
	if( vid_rpi.mouse_hz )
		LINE( "MOUSE", white, "%d HZ", vid_rpi.mouse_hz );
	if( vid_rpi.failed )
		LINE( "CARD", 0xff5040, "%d WRITES FAILED", vid_rpi.failed );
	LINE( "MONITOR", i->monitor[0] ? white : grey, "%s", i->monitor[0] ? i->monitor : "UNKNOWN" );
	LINE( "OUTPUT", white, "%s", i->connector );
	LINE( "MODE", i->preferred ? white : yellow, "%dX%d %d.%02dHZ", i->phys_w, i->phys_h, i->refresh_mhz / 1000, i->refresh_mhz % 1000 / 10 );
	LINE( "GAME", white, "%dX%d", vid_rpi.width, vid_rpi.height );
	LINE( "FIT", white, "%s", i->img_w == vid_rpi.width && i->img_h == vid_rpi.height ? "1:1 NATIVE" : i->filtered ? "BLENDED" : "INTEGER" );
	LINE( "IMAGE", white, "%dX%d AT %d,%d", i->img_w, i->img_h, i->off_x, i->off_y );
	LINE( "PRESENT", white, "%s, %s", i->no_copy ? "HARDWARE, NO COPY" : i->hardware ? "HARDWARE" : t.buffered ? "BUFFERED" : "DIRECT", i->vsync ? "VSYNC" : "NO VSYNC" );
#undef LINE
	rst_set_video( l, n );
}

static qboolean VID_Fits( int w, int h )
{
	return w >= VID_MIN_WIDTH && h >= VID_MIN_HEIGHT && w <= vid_rpi.info.log_w && h <= vid_rpi.info.log_h && w <= 1920 && h <= 1200;
}

qboolean R_Init_Video( ref_graphic_apis_t type )
{
	rv_config cfg;

	if( type != REF_SOFTWARE )
		return false;

	glw_state.software = true;
	refState.desktopBitsPixel = 32;

	if( !vid_rpi.up )
	{
		rv_default_config( &cfg, DEFAULT_WIDTH, DEFAULT_HEIGHT );
		cfg.true_colour = true;
		if( rv_init( &cfg ) < 0 )
		{
			Con_Printf( S_ERROR "couldn't open a display\n" );
			return false;
		}
		vid_rpi.up = true;
		vid_rpi.width = DEFAULT_WIDTH;
		vid_rpi.height = DEFAULT_HEIGHT;
		rv_get_info( &vid_rpi.info );
		vid_rpi.vsync = vid_rpi.info.vsync;
		Cvar_DirectSetValue( &gl_vsync, vid_rpi.vsync );
		ClearBits( gl_vsync.flags, FCVAR_CHANGED );

		vid_rpi.num_modes = 0;
		for( int i = 0; i < ARRAYSIZE( vidmodes ); i++ )
		{
			if( VID_Fits( vidmodes[i].width, vidmodes[i].height ))
				vid_rpi.modes[vid_rpi.num_modes++] = &vidmodes[i];
		}

		rst_start( rst_level_from_env(), vid_rpi.info.refresh_hz );
	}

	if( !VID_SetMode( ))
		return false;

	host.renderinfo_changed = false;
	return true;
}

void R_Free_Video( void )
{
	RPi_ForgetCursor();

	if( vid_rpi.up )
	{
		rst_stop();
		rv_set_overlay( NULL, 0, 0 );
		rv_shutdown();
		vid_rpi.up = false;
	}

	free( vid_rpi.own );
	vid_rpi.own = NULL;

	if( ref.dllFuncs.GL_ClearExtensions )
		ref.dllFuncs.GL_ClearExtensions();
}

// Nothing chosen yet: half the screen each way (960x600 on 1920x1200) fills it, and the
// display chip can enlarge it. A Pi 4 has time for that at 60 frames a second
static void VID_FirstMode( int *w, int *h )
{
	*w = DEFAULT_WIDTH;
	*h = DEFAULT_HEIGHT;

	for( int i = 0; i < vid_rpi.num_modes; i++ )
	{
		if( vid_rpi.modes[i]->width * 2 == vid_rpi.info.log_w && vid_rpi.modes[i]->height * 2 == vid_rpi.info.log_h )
		{
			*w = vid_rpi.modes[i]->width;
			*h = vid_rpi.modes[i]->height;
		}
	}
}

qboolean VID_SetMode( void )
{
	int w = window_width.value, h = window_height.value;

	if( !VID_Fits( w, h ))
		VID_FirstMode( &w, &h );

	return R_ChangeDisplaySettings( w, h, WINDOW_MODE_FULLSCREEN ) == rserr_ok;
}

rserr_t R_ChangeDisplaySettings( int width, int height, window_mode_t window_mode )
{
	int render_w, render_h;

	if( !VID_Fits( width, height ))
	{
		if( vid_rpi.num_modes == 0 )
			return rserr_invalid_mode;

		Con_Printf( S_ERROR "%dx%d doesn't fit on this %dx%d screen\n", width, height, vid_rpi.info.log_w, vid_rpi.info.log_h );
		width = vid_rpi.modes[0]->width;
		height = vid_rpi.modes[0]->height;
	}

	render_w = width;
	render_h = height;
	VID_SetDisplayTransform( &render_w, &render_h ); // the scaler rotates (RHL_ROTATE), not the renderer
	refState.window_mode = WINDOW_MODE_FULLSCREEN;
	R_SaveVideoMode( width, height, render_w, render_h, false );

	// (now: a Pi is unplugged more often than it is shut down)
	if( vid_rpi.up && vid_rpi.shown && ( width != vid_rpi.saved_w || height != vid_rpi.saved_h ))
		Host_WriteVideoConfig();
	vid_rpi.saved_w = width;
	vid_rpi.saved_h = height;

	return rserr_ok;
}

int R_MaxVideoModes( void )
{
	return vid_rpi.num_modes;
}

vidmode_t *R_GetVideoMode( int num )
{
	if( num < 0 || num >= vid_rpi.num_modes )
		return NULL;

	return vid_rpi.modes[num];
}

void GL_UpdateSwapInterval( void )
{
	if( !FBitSet( gl_vsync.flags, FCVAR_CHANGED ))
		return;

	ClearBits( gl_vsync.flags, FCVAR_CHANGED );
	if( vid_rpi.up && vid_rpi.vsync != ( gl_vsync.value != 0 ))
	{
		vid_rpi.vsync = gl_vsync.value != 0;
		rv_set_vsync( vid_rpi.vsync );
		VID_StatsLines();
	}
}

qboolean SW_CreateBuffer( int width, int height, uint *stride, uint *bpp, uint *r, uint *g, uint *b )
{
	if( !vid_rpi.up )
		return false;

	if(( width != vid_rpi.width || height != vid_rpi.height ) && rv_resize( width, height, -1 ) < 0 )
		return false;

	free( vid_rpi.own );
	vid_rpi.own = NULL;
	if( !rv_frame( ) && !( vid_rpi.own = calloc( width * height, sizeof( *vid_rpi.own ))))
		return false;

	vid_rpi.width = width;
	vid_rpi.height = height;
	rv_get_info( &vid_rpi.info );

	*stride = width;
	*bpp = 4;
	*r = 0xff0000;
	*g = 0x00ff00;
	*b = 0x0000ff;

	VID_StatsLines();
	rst_loading(); // changing the mode isn't a stutter
	Con_Reportf( "Display: %s %dx%d@%d, game %dx%d shown at %dx%d\n", vid_rpi.info.connector, vid_rpi.info.phys_w,
		vid_rpi.info.phys_h, vid_rpi.info.refresh_hz, width, height, vid_rpi.info.img_w, vid_rpi.info.img_h );
	return true;
}

// where to draw the next frame: the display's own memory, a different part of it each
// time (rv_frame), or else a buffer of ours
void *SW_LockBuffer( void )
{
	return vid_rpi.own ? vid_rpi.own : rv_frame();
}

void SW_UnlockBuffer( void )
{
	if( !vid_rpi.up )
		return;

	if( rst_level() == RST_VERBOSE )
	{
		int w = 0, h = 0;
		const uint32_t *panel = rst_panel( &w, &h );

		static unsigned serial;

		rv_set_overlay( panel, w, h );
		if( serial != rst_panel_serial( ))
		{
			serial = rst_panel_serial();
			rv_overlay_changed();
		}
	}

	if( cls.state != ca_active && cls.state != ca_disconnected )
		rst_loading();

	RPi_Enter( RP_SCALING );
	rv_present( SW_LockBuffer( ));
	RPi_Leave();
	rst_frame();
	vid_rpi.shown++;
}

/*
==============
RPi_MeasureScript

An update may come with questions: engine/measure.txt on the card has commands for
RPi_TestCommands, that load a map and let the renderer time itself (ref/soft/r_measure.h).
The answers are kept in measured.txt and put in slow-frames.txt. Once for each engine
==============
*/
#define MEASURED_FILE "measured.txt"

qboolean rpi_measuring;

static const char *RPi_MeasureScript( void )
{
	static char script[1024];
	const char *path = getenv( "RHL_MEASURE" ), *engine = getenv( "RHL_ENGINE" );
	FILE *f = fopen( COM_StringEmptyOrNULL( path ) ? "/boot/engine/measure.txt" : path, "r" );
	char first[128];

	if( !f )
		return NULL;

	const size_t len = fread( script, 1, sizeof( script ) - 1, f );

	fclose( f );
	script[len] = 0;
	script[strcspn( script, "\r\n" )] = 0;
	if( !script[0] )
		return NULL;

	// known already?
	const int n = Q_snprintf( first, sizeof( first ), "%s\n", COM_StringEmptyOrNULL( engine ) ? "?" : engine );
	char *known = (char *)FS_LoadFile( MEASURED_FILE, NULL, true );

	if( known && !Q_strncmp( known, first, n ))
	{
		RPi_Measured( known + n );
		script[0] = 0;
	}
	if( known )
		Mem_Free( known );
	rpi_measuring = script[0] != 0;
	return script;
}

static void RPi_MeasureDone( void )
{
	const char *table = ref.hInstance ? COM_GetProcAddress( ref.hInstance, "r_measured" ) : NULL, *engine = getenv( "RHL_ENGINE" );
	file_t *f;

	rpi_measuring = false;
	if( !table || !table[0] )
		return;
	RPi_Measured( table );
	if(( f = FS_Open( MEASURED_FILE, "w", true )) != NULL )
	{
		FS_Printf( f, "%s\n", COM_StringEmptyOrNULL( engine ) ? "?" : engine );
		FS_Write( f, table, Q_strlen( table ));
		FS_Close( f );
	}
}

/*
==============
RPi_TestCommands

For tests: RHL_TEST_COMMANDS="300:save a;420:map c1a1" runs console commands at
the given frames, counted as they are shown
==============
*/
static void RPi_TestCommands( void )
{
	static const char *next;
	static qboolean started;
	const int frame = vid_rpi.shown;

	if( !started )
	{
		next = getenv( "RHL_TEST_COMMANDS" );
		if( !next )
			next = RPi_MeasureScript();
	}
	started = true;
	if( rpi_measuring && cls.state == ca_active && frame % 30 == 0 )
		CL_CenterPrint( "MEASURING: PLEASE WAIT, IT TAKES HALF A MINUTE", 0.25f );

	while( next && *next && Q_atoi( next ) <= frame )
	{
		const char *cmd = Q_strchr( next, ':' ), *end;
		char buf[256];

		if( !cmd )
			break;
		cmd++;
		end = Q_strchr( cmd, ';' );
		Q_strncpy( buf, cmd, end ? Q_min( sizeof( buf ), end - cmd + 1 ) : sizeof( buf ));
		Con_Printf( "frame %d: %s\n", frame, buf );
		if( !Q_strcmp( buf, "measured" ))
			RPi_MeasureDone();
		else Cbuf_AddTextf( "%s\n", buf );
		next = end ? end + 1 : NULL;
	}
}

/*
==============
RPi_BeginFrame

Before anything of a frame is done, and above all before the input is read: waits
for the screen to take the previous one. The frame then starts right after a
vertical blank and is shown at the next one
==============
*/
void RPi_BeginFrame( void )
{
	RPi_SlowFrameEnd();
	RPi_TestCommands();

	// (the mouse's rate is measured, and never quite the same)
	const int hz = ri_mouse_hz();
	const qboolean other = abs( hz - vid_rpi.mouse_hz ) * 5 > vid_rpi.mouse_hz && host.framecount % 32 == 0;

	if( vid_rpi.up && ( vid_rpi.failed != FS_FailedWrites( ) || other ))
	{
		vid_rpi.failed = FS_FailedWrites();
		if( other )
			vid_rpi.mouse_hz = hz;
		VID_StatsLines();
	}

	if( vid_rpi.up )
		rv_wait_ready();
	RPi_SlowFrameStart();
}

// the simple stats, in the game's own font (called after everything else is drawn)
void RPi_DrawStats( void )
{
	const char *lines[4];
	rgba_t colour = { 255, 210, 60, 255 };

	if( !vid_rpi.up || rst_level() != RST_SIMPLE )
		return;

	const int n = rst_simple_lines( lines );
	for( int i = 0, y = 4; i < n; i++ )
	{
		int w = 0, h = 0;

		Con_DrawStringLen( lines[i], &w, &h );
		Con_DrawString( refState.width - w - 8, y, lines[i], colour );
		y += h;
	}
}

void VID_Info_f( void )
{
	const rv_info *i = &vid_rpi.info;

	Con_Printf( "Display: %s %s %dx%d@%d.%03d\n", i->connector, i->monitor, i->phys_w, i->phys_h, i->refresh_mhz / 1000, i->refresh_mhz % 1000 );
	Con_Printf( "Game: %dx%d, shown at %dx%d (%s)\n", vid_rpi.width, vid_rpi.height, i->img_w, i->img_h, i->filtered ? "smoothed" : "exact" );
}

platform_orientation_t Platform_GetDisplayOrientation( void )
{
	return ORIENTATION_LANDSCAPE;
}

ref_window_type_t R_GetWindowHandle( void **handle, ref_window_type_t type )
{
	return REF_WINDOW_TYPE_NULL;
}

// no window, no OpenGL
void Platform_Minimize_f( void ) { }
void GL_SwapBuffers( void ) { }
int GL_SetAttribute( int attr, int val ) { return 0; }
int GL_GetAttribute( int attr, int *val ) { return 0; }
void *GL_GetProcAddress( const char *name ) { return NULL; }
#endif // XASH_VIDEO == VIDEO_RPI
