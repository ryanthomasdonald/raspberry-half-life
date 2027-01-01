/*
in_rpi.c - Raspberry Half-Life input: keyboard and mouse from the kernel (evdev,
through src/platform), and the menus' mouse cursor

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
#if XASH_INPUT == INPUT_RPI
#include <linux/input-event-codes.h>
#include "common.h"
#include "input.h"
#include "keydefs.h"
#include "client.h"
#include "vgui_draw.h"
#include "rpi.h"
#include "hw/input.h"

static struct
{
	qboolean up;
	qboolean lshift, rshift, lctrl, rctrl, lalt, ralt, lwin, rwin, caps, numlock;
	int      cursor_x, cursor_y; // in the menus
	qboolean cursor_placed;
	qboolean grab;
	VGUI_DefaultCursor cursor;
} in = { .numlock = true, .cursor = dc_arrow };

/*
==============
RPi_MapKey

Linux KEY_* code to the engine's key (0: none). The keyboard's layout is US
==============
*/
static int RPi_MapKey( int code )
{
	static const char row1[] = "1234567890-=";
	static const char row2[] = "qwertyuiop[]";
	static const char row3[] = "asdfghjkl;'`";
	static const char row4[] = "zxcvbnm,./";

	if( code >= KEY_1 && code <= KEY_EQUAL )
		return row1[code - KEY_1];
	if( code >= KEY_Q && code <= KEY_RIGHTBRACE )
		return row2[code - KEY_Q];
	if( code >= KEY_A && code <= KEY_GRAVE )
		return row3[code - KEY_A];
	if( code >= KEY_Z && code <= KEY_SLASH )
		return row4[code - KEY_Z];
	if( code >= KEY_F1 && code <= KEY_F10 )
		return K_F1 + code - KEY_F1;

	switch( code )
	{
	case KEY_ESC: return K_ESCAPE;
	case KEY_BACKSPACE: return K_BACKSPACE;
	case KEY_TAB: return K_TAB;
	case KEY_ENTER: return K_ENTER;
	case KEY_SPACE: return K_SPACE;
	case KEY_BACKSLASH:
	case KEY_102ND: return '\\';
	case KEY_LEFTCTRL:
	case KEY_RIGHTCTRL: return K_CTRL;
	case KEY_LEFTSHIFT:
	case KEY_RIGHTSHIFT: return K_SHIFT;
	case KEY_LEFTALT:
	case KEY_RIGHTALT: return K_ALT;
	case KEY_LEFTMETA:
	case KEY_RIGHTMETA: return K_WIN;
	case KEY_CAPSLOCK: return K_CAPSLOCK;
	case KEY_SCROLLLOCK: return K_SCROLLLOCK;
	case KEY_NUMLOCK: return K_KP_NUMLOCK;
	case KEY_PAUSE: return K_PAUSE;
	case KEY_F11: return K_F11;
	case KEY_F12: return K_F12;
	case KEY_UP: return K_UPARROW;
	case KEY_DOWN: return K_DOWNARROW;
	case KEY_LEFT: return K_LEFTARROW;
	case KEY_RIGHT: return K_RIGHTARROW;
	case KEY_HOME: return K_HOME;
	case KEY_END: return K_END;
	case KEY_PAGEUP: return K_PGUP;
	case KEY_PAGEDOWN: return K_PGDN;
	case KEY_INSERT: return K_INS;
	case KEY_DELETE: return K_DEL;
	case KEY_KP0: return K_KP_INS;
	case KEY_KP1: return K_KP_END;
	case KEY_KP2: return K_KP_DOWNARROW;
	case KEY_KP3: return K_KP_PGDN;
	case KEY_KP4: return K_KP_LEFTARROW;
	case KEY_KP5: return K_KP_5;
	case KEY_KP6: return K_KP_RIGHTARROW;
	case KEY_KP7: return K_KP_HOME;
	case KEY_KP8: return K_KP_UPARROW;
	case KEY_KP9: return K_KP_PGUP;
	case KEY_KPDOT: return K_KP_DEL;
	case KEY_KPENTER: return K_KP_ENTER;
	case KEY_KPSLASH: return K_KP_SLASH;
	case KEY_KPMINUS: return K_KP_MINUS;
	case KEY_KPPLUS: return K_KP_PLUS;
	case KEY_KPASTERISK: return '*';
	}

	return 0;
}

// the character a key types (US layout), 0 for none
static int RPi_KeyChar( int code )
{
	static const char plain[]   = "1234567890-=qwertyuiop[]asdfghjkl;'`\\zxcvbnm,./";
	static const char shifted[] = "!@#$%^&*()_+QWERTYUIOP{}ASDFGHJKL:\"~|ZXCVBNM<>?";
	const qboolean shift = in.lshift || in.rshift;
	int key;

	if( in.numlock )
	{
		switch( code )
		{
		case KEY_KP0: return '0';
		case KEY_KP1: return '1';
		case KEY_KP2: return '2';
		case KEY_KP3: return '3';
		case KEY_KP4: return '4';
		case KEY_KP5: return '5';
		case KEY_KP6: return '6';
		case KEY_KP7: return '7';
		case KEY_KP8: return '8';
		case KEY_KP9: return '9';
		case KEY_KPDOT: return '.';
		}
	}

	switch( code )
	{
	case KEY_SPACE: return ' ';
	case KEY_KPSLASH: return '/';
	case KEY_KPASTERISK: return '*';
	case KEY_KPMINUS: return '-';
	case KEY_KPPLUS: return '+';
	}

	key = RPi_MapKey( code );
	if( key <= ' ' || key >= 127 )
		return 0;

	for( int i = 0; plain[i]; i++ )
	{
		if( plain[i] != key )
			continue;
		if( key >= 'a' && key <= 'z' )
			return shift != in.caps ? shifted[i] : key;
		return shift ? shifted[i] : key;
	}

	return 0;
}

static void RPi_KeyDown( int code, qboolean repeat )
{
	const int key = RPi_MapKey( code );

	// a key held down repeats in the console and menus only
	if( repeat && cls.key_dest == key_game )
		return;

	// text goes in as characters, the console's own key is always a key
	if( host.textmode && !( key == '`' && cls.key_dest == key_console ))
	{
		if( cls.key_dest != key_game && ( in.lctrl || in.rctrl ))
		{
			if( key >= 'a' && key <= 'z' ) // ctrl+c and the like
				CL_CharEvent( key - 'a' + 1 );
			return;
		}

		const int ch = RPi_KeyChar( code );

		if( ch )
		{
			const char text[2] = { (char)ch, 0 };

			VGui_ReportTextInput( text );
			CL_CharEvent( ch );
			return;
		}
	}

	if( key )
		Key_Event( key, true );
}

static void RPi_KeyState( int code, qboolean down )
{
	switch( code )
	{
	case KEY_LEFTSHIFT: in.lshift = down; break;
	case KEY_RIGHTSHIFT: in.rshift = down; break;
	case KEY_LEFTCTRL: in.lctrl = down; break;
	case KEY_RIGHTCTRL: in.rctrl = down; break;
	case KEY_LEFTALT: in.lalt = down; break;
	case KEY_RIGHTALT: in.ralt = down; break;
	case KEY_LEFTMETA: in.lwin = down; break;
	case KEY_RIGHTMETA: in.rwin = down; break;
	case KEY_CAPSLOCK: if( down ) in.caps = !in.caps; break;
	case KEY_NUMLOCK: if( down ) in.numlock = !in.numlock; break;
	}
}

static void RPi_PlaceCursor( int x, int y )
{
	in.cursor_x = bound( 0, x, refState.width - 1 );
	in.cursor_y = bound( 0, y, refState.height - 1 );
}

void Platform_RunEvents( void )
{
	ri_event ev;

	RPi_BeginFrame(); // the freshest input for the frame about to be drawn

	if( !in.up )
	{
		ri_init();
		in.up = true;
	}

	if( !in.cursor_placed && refState.width > 0 )
	{
		RPi_PlaceCursor( refState.width / 2, refState.height / 2 );
		in.cursor_placed = true;
	}

	while( ri_poll( &ev ))
	{
		switch( ev.type )
		{
		case RI_KEY_DOWN:
			RPi_KeyState( ev.code, true );
			RPi_KeyDown( ev.code, false );
			break;
		case RI_KEY_REPEAT:
			RPi_KeyDown( ev.code, true );
			break;
		case RI_KEY_UP:
			RPi_KeyState( ev.code, false );
			if( RPi_MapKey( ev.code ))
				Key_Event( RPi_MapKey( ev.code ), false );
			break;
		case RI_MOUSE_BUTTON:
			switch( ev.code )
			{
			case BTN_LEFT: IN_MouseEvent( 0, ev.value ); break;
			case BTN_RIGHT: IN_MouseEvent( 1, ev.value ); break;
			case BTN_MIDDLE: IN_MouseEvent( 2, ev.value ); break;
			case BTN_SIDE: case BTN_BACK: IN_MouseEvent( 3, ev.value ); break;
			case BTN_EXTRA: case BTN_FORWARD: IN_MouseEvent( 4, ev.value ); break;
			}
			break;
		case RI_MOUSE_MOTION:
			if( !in.grab ) // (the game takes it in Platform_MouseMove)
				RPi_PlaceCursor( in.cursor_x + ev.dx, in.cursor_y + ev.dy );
			break;
		case RI_MOUSE_WHEEL:
			IN_MWheelEvent( ev.value );
			break;
		}
	}
}

void Platform_MouseMove( float *x, float *y )
{
	ri_motion( x, y );
}

void GAME_EXPORT Platform_GetMousePos( int *x, int *y )
{
	if( x ) *x = in.cursor_x;
	if( y ) *y = in.cursor_y;
}

void GAME_EXPORT Platform_SetMousePos( int x, int y )
{
	RPi_PlaceCursor( x, y );
}

qboolean Platform_GetMouseGrab( void )
{
	return in.grab;
}

void Platform_SetMouseGrab( qboolean enable )
{
	float x, y;

	in.grab = enable;
	ri_motion( &x, &y ); // moved in the menu, not in the game
}

void Platform_SetCursorType( VGUI_DefaultCursor type )
{
	in.cursor = type;
}

void Platform_EnableTextInput( qboolean enable, int x, int y, int w, int h )
{
	// a real keyboard: nothing to show
}

key_modifier_t Platform_GetKeyModifiers( void )
{
	key_modifier_t mods = KeyModifier_None;

	if( in.lshift ) SetBits( mods, KeyModifier_LeftShift );
	if( in.rshift ) SetBits( mods, KeyModifier_RightShift );
	if( in.lctrl ) SetBits( mods, KeyModifier_LeftCtrl );
	if( in.rctrl ) SetBits( mods, KeyModifier_RightCtrl );
	if( in.lalt ) SetBits( mods, KeyModifier_LeftAlt );
	if( in.ralt ) SetBits( mods, KeyModifier_RightAlt );
	if( in.lwin ) SetBits( mods, KeyModifier_LeftSuper );
	if( in.rwin ) SetBits( mods, KeyModifier_RightSuper );
	if( in.numlock ) SetBits( mods, KeyModifier_NumLock );
	if( in.caps ) SetBits( mods, KeyModifier_CapsLock );

	return mods;
}

/*
==============
the cursor

There is no window system to show one: it's drawn over everything else, as large
on every screen (the game's frame is scaled up)
==============
*/
// An arrow, white with a black edge, in units of 1/480 of the screen's height. Made in the size
// it has on the screen: enlarging a small picture left black dots around it
#define CURSOR_W     13
#define CURSOR_H     20
#define CURSOR_EDGE  1.0f

static const float cursor_shape[][2] =
{
	{ 1.0f, 1.8f }, { 1.0f, 13.6f }, { 3.8f, 10.9f }, { 6.3f, 16.9f }, { 8.2f, 16.1f }, { 5.7f, 10.2f }, { 9.4f, 10.2f },
};

static struct
{
	int   texture, w, h;
	float scale;
} cursor;

void RPi_ForgetCursor( void )
{
	cursor.texture = 0; // (the renderer was restarted)
}

// How far a point is from the arrow; inside it is less than 0
static float RPi_CursorDistance( float x, float y )
{
	const int n = ARRAYSIZE( cursor_shape );
	float     nearest = 1e9f;
	qboolean  inside = false;

	for( int i = 0, j = n - 1; i < n; j = i++ )
	{
		const float *a = cursor_shape[j], *b = cursor_shape[i];
		const float dx = b[0] - a[0], dy = b[1] - a[1];
		const float along = bound( 0.0f, (( x - a[0] ) * dx + ( y - a[1] ) * dy ) / ( dx * dx + dy * dy ), 1.0f );
		const float ex = x - a[0] - along * dx, ey = y - a[1] - along * dy;

		nearest = Q_min( nearest, ex * ex + ey * ey );
		if(( a[1] > y ) != ( b[1] > y ) && x < a[0] + ( y - a[1] ) * dx / dy )
			inside = !inside;
	}
	return inside ? -sqrt( nearest ) : sqrt( nearest );
}

static void RPi_LoadCursor( float scale )
{
	cursor.scale = scale;
	cursor.w = CURSOR_W * scale + 1;
	cursor.h = CURSOR_H * scale + 1;

	// (its straight left side begins with a whole pixel)
	const float left = scale - Q_rint( scale ) + 0.5f;
	byte *pixels = Mem_Malloc( host.mempool, cursor.w * cursor.h * 4 );

	for( int y = 0; y < cursor.h; y++ )
	{
		for( int x = 0; x < cursor.w; x++ )
		{
			const float d = RPi_CursorDistance(( x + left ) / scale, ( y + 0.5f ) / scale ) * scale; // in pixels
			const float white = bound( 0.0f, 0.5f - d, 1.0f );
			const float all = bound( 0.0f, 0.5f + CURSOR_EDGE * scale - d, 1.0f );
			byte       *px = &pixels[( y * cursor.w + x ) * 4];

			px[0] = px[1] = px[2] = all > 0.0f ? white / all * 255.0f + 0.5f : 0;
			px[3] = all * 255.0f + 0.5f;
		}
	}

	rgbdata_t pic = {
		.width = cursor.w,
		.height = cursor.h,
		.type = PF_RGBA_32,
		.size = cursor.w * cursor.h * 4,
		.flags = IMAGE_HAS_COLOR|IMAGE_HAS_ALPHA,
		.buffer = pixels,
	};

	if( cursor.texture )
		ref.dllFuncs.GL_FreeTexture( cursor.texture );
	cursor.texture = GL_LoadTextureInternal( "*rpi_cursor", &pic, TF_IMAGE|TF_NEAREST );
	Mem_Free( pixels );
}

void Platform_DrawCursor( void )
{
	RPi_DrawStats();

	if( in.grab || in.cursor == dc_none )
		return;

	const float scale = Q_max( 1.0f, refState.height / 480.0f );

	if( !cursor.texture || cursor.scale != scale )
		RPi_LoadCursor( scale );
	if( !cursor.texture )
		return;

	ref.dllFuncs.GL_SetRenderMode( kRenderTransAlpha );
	ref.dllFuncs.Color4ub( 255, 255, 255, 255 );
	ref.dllFuncs.R_DrawStretchPic( in.cursor_x, in.cursor_y, cursor.w, cursor.h, 0.0f, 0.0f, 1.0f, 1.0f, cursor.texture );
}
#endif // XASH_INPUT == INPUT_RPI
