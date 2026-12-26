/*
gl_draw.c - orthogonal drawing stuff
Copyright (C) 2010 Uncle Mike

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.
*/

#include "r_local.h"
#include "sw_encoding.h"

/*
=============
R_GetImageParms
=============
*/
void R_GetTextureParms( int *w, int *h, int texnum )
{
	image_t *glt = R_GetTexture( texnum );

	if( w )
		*w = glt->srcWidth;
	if( h )
		*h = glt->srcHeight;
}

/*
=============
Draw_StretchPicImplementation
=============
*/
static void R_DrawStretchPicImplementation( int x, int y, int w, int h, int s1, int t1, int s2, int t2, image_t *pic )
{
	int      skip;
	qboolean transparent = false;
	pixel_t  *buffer;

	if( x < 0 )
	{
		s1 += ( -x ) * ( s2 - s1 ) / w;
		x = 0;
	}
	if( x + w > vid.width )
	{
		s2 -= ( x + w - vid.width ) * ( s2 - s1 ) / w;
		w = vid.width - x;
	}
	if( y + h > vid.height )
	{
		t2 -= ( y + h - vid.height ) * ( t2 - t1 ) / h;
		h = vid.height - y;
	}

	if( !pic->pixels[0] || s1 >= s2 || t1 >= t2 )
		return;

	// gEngfuncs.Con_Printf ("pixels is %p\n", pic->pixels[0] );

	unsigned int height = h;

	if( y < -h ) // out of display, out of bounds
		return;

	if( y < 0 )
	{
		skip = -y;
		height += y;
		y = 0;
	}
	else
		skip = 0;

	if( pic->alpha_pixels )
	{
		buffer = pic->alpha_pixels;
		transparent = true;
	}
	else
		buffer = pic->pixels[0];


#pragma omp parallel for schedule(static)
	for( int v = 0; v < height; v++ )
	{
		int     alpha1 = vid.alpha;
		pixel_t *dest = vid.buffer + ( y + v ) * vid.rowbytes + x;
		uint    sv = ( skip + v ) * ( t2 - t1 ) / h + t1;
		pixel_t *source = buffer + sv * pic->width + s1;

		uint f = 0;
		uint fstep = (( s2 - s1 ) << 16 ) / w;

		for( uint u = 0; u < w; u++ )
		{
			pixel_t src = source[f >> 16];
			int     alpha = alpha1;
			f += fstep;

			if( transparent )
			{
				alpha = ( alpha * ( src >> 13 ) + 3 ) / 7;
				src = PIXEL_UNPACK_ALPHA( src );
			}

			if( alpha == 0 )
				continue;

			if( vid.color != COLOR_WHITE )
				src = BLEND_COLOR( src, vid.color );

			if( vid.rendermode == kRenderTransAdd )
			{
				pixel_t screen = dest[u];
				dest[u] = BLEND_ADD( src, screen );
			}
			else if( vid.rendermode == kRenderScreenFadeModulate )
			{
				pixel_t screen = dest[u];
				dest[u] = BLEND_COLOR( screen, vid.color );
			}
			else if( alpha < 7 ) // && (vid.rendermode == kRenderTransAlpha || vid.rendermode == kRenderTransTexture ) )
			{
				pixel_t screen = dest[u];                    //  | 0xff & screen & src ;
				dest[u] = BLEND_ALPHA( alpha, src, screen );
			}
			else
				dest[u] = src;

		}
	}
}


void Draw_Fill( int x, int y, int w, int h );

/*
=============
R_DrawStretchPic
=============
*/
void GAME_EXPORT R_DrawStretchPic( float x, float y, float w, float h, float s1, float t1, float s2, float t2, int texnum )
{
	image_t *pic = R_GetTexture( texnum );
	int     width = pic->width, height = pic->height;
//	GL_Bind( XASH_TEXTURE0, texnum );
	if( s2 > 1.0f || t2 > 1.0f )
		return;
	if( s1 < 0.0f || t1 < 0.0f )
		return;
	if( w < 1.0f || h < 1.0f )
		return;

	// the white texture is how the engine asks for a flat colour (screen fades)
	if( texnum == tr.whiteTexture && ( vid.rendermode == kRenderTransTexture || vid.rendermode == kRenderTransAdd || vid.rendermode == kRenderScreenFadeModulate ))
	{
		Draw_Fill( x + vid.offset2d[0], y + vid.offset2d[1], w, h );
		return;
	}

	R_DrawStretchPicImplementation( x + vid.offset2d[0], y + vid.offset2d[1], w, h, width * s1, height * t1, width * s2, height * t2, pic );
}

/*
=============
Draw_Fill

One colour over a rectangle: the HUD's bars, the console's background, and the
screen fades. Blended exactly, with all 256 opacities (everything else has 8):
a fade from black must be smooth. Large fills go through a table of what becomes of each of the
65536 pixel values, made again only when the colour changes.
=============
*/
static struct
{
	qboolean built;
	int      decode5[32], decode6[64];       // a channel's bits -> shown value, 0..1023
	byte     encode5[1024], encode6[1024];
	pixel_t  map[65536];                     // the current colour's
	byte     rgba[4];
	int      mode;
	qboolean map_valid;
} fill;

static void Draw_FillInit( void )
{
	for( int i = 0; i < 32; i++ )
		fill.decode5[i] = SW_Decode( i, 31 ) * 1023.0 + 0.5;
	for( int i = 0; i < 64; i++ )
		fill.decode6[i] = SW_Decode( i, 63 ) * 1023.0 + 0.5;
	for( int i = 0; i < 1024; i++ )
	{
		fill.encode5[i] = SW_Encode( i / 1023.0, 31 );
		fill.encode6[i] = SW_Encode( i / 1023.0, 63 );
	}
	fill.built = true;
}

static inline int Draw_FillChannel( int shown, int mode, int c, int a )
{
	if( mode == kRenderTransAdd )
		return Q_min( shown + ( c * a * 1023 + 32512 ) / 65025, 1023 );
	if( mode == kRenderScreenFadeModulate )
		return ( shown * c + 127 ) / 255;
	return ( shown * 255 * ( 255 - a ) + c * a * 1023 + 32512 ) / 65025;
}

static inline pixel_t Draw_FillPixel( pixel_t screen, int mode, const uint *c, uint a )
{
	const int r = Draw_FillChannel( fill.decode5[screen >> 11], mode, c[0], a );
	const int g = Draw_FillChannel( fill.decode6[screen >> 5 & 63], mode, c[1], a );
	const int b = Draw_FillChannel( fill.decode5[screen & 31], mode, c[2], a );

	return fill.encode5[r] << 11 | fill.encode6[g] << 5 | fill.encode5[b];
}

void Draw_Fill( int x, int y, int w, int h )
{
	const uint c[3] = { vid.rgba[0], vid.rgba[1], vid.rgba[2] };
	const uint a = vid.rgba[3];
	const int  mode = vid.rendermode == kRenderTransAdd || vid.rendermode == kRenderScreenFadeModulate ? vid.rendermode : kRenderTransTexture;

	if( x < 0 )
	{
		w += x;
		x = 0;
	}
	if( y < 0 )
	{
		h += y;
		y = 0;
	}
	w = Q_min( w, vid.width - x );
	h = Q_min( h, vid.height - y );

	if( w <= 0 || h <= 0 || ( a == 0 && mode != kRenderScreenFadeModulate ))
		return;

	if( !fill.built )
		Draw_FillInit();

	if( a == 255 && mode == kRenderTransTexture )
	{
		const pixel_t solid = Draw_FillPixel( 0, mode, c, a );

		for( int v = 0; v < h; v++ )
		{
			pixel_t *dest = vid.buffer + ( y + v ) * vid.rowbytes + x;

			for( int u = 0; u < w; u++ )
				dest[u] = solid;
		}
		return;
	}

	if( w * h < 32768 )
	{
		for( int v = 0; v < h; v++ )
		{
			pixel_t *dest = vid.buffer + ( y + v ) * vid.rowbytes + x;

			for( int u = 0; u < w; u++ )
				dest[u] = Draw_FillPixel( dest[u], mode, c, a );
		}
		return;
	}

	if( !fill.map_valid || fill.mode != mode || memcmp( fill.rgba, vid.rgba, sizeof( fill.rgba )))
	{
		for( uint i = 0; i < 65536; i++ )
			fill.map[i] = Draw_FillPixel( i, mode, c, a );
		memcpy( fill.rgba, vid.rgba, sizeof( fill.rgba ));
		fill.mode = mode;
		fill.map_valid = true;
	}

	for( int v = 0; v < h; v++ )
	{
		pixel_t *dest = vid.buffer + ( y + v ) * vid.rowbytes + x;

		for( int u = 0; u < w; u++ )
			dest[u] = fill.map[dest[u]];
	}
}

/*
=============
GL_UpdateTexture
=============
*/
void GAME_EXPORT GL_UpdateTexture( int texnum, int cols, int rows, int width, int height, const byte *buffer, pixformat_t fmt )
{
}

/*
===============
R_Set2DMode
===============
*/
void GAME_EXPORT R_Set2DMode( qboolean enable )
{
	vid.color = COLOR_WHITE;
	memset( vid.rgba, 255, sizeof( vid.rgba ));
	vid.is2d = enable;
	vid.alpha = 7;

	if( enable )
	{
		RI.currententity = NULL;
		RI.currentmodel = NULL;
	}
}

/*
===============
R_Set2DOffset
===============
*/
void GAME_EXPORT R_Set2DOffset( float x, float y )
{
	Vector2Set( vid.offset2d, x, y );
}
