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
				alpha &= src >> ( 16 - 3 );
				src = src << 3;
			}

			if( alpha == 0 )
				continue;

			if( vid.color != COLOR_WHITE )
				src = vid.modmap[( src & 0xff00 ) | ( vid.color >> 8 )] << 8 | ( src & vid.color & 0xff ) | (( src & 0xff ) >> 3 );

			if( vid.rendermode == kRenderTransAdd )
			{
				pixel_t screen = dest[u];
				dest[u] = vid.addmap[( src & 0xff00 ) | ( screen >> 8 )] << 8 | ( screen & 0xff ) | (( src & 0xff ) >> 0 );
			}
			else if( vid.rendermode == kRenderScreenFadeModulate )
			{
				pixel_t screen = dest[u];
				dest[u] = BLEND_COLOR( screen, vid.color );
			}
			else if( alpha < 7 ) // && (vid.rendermode == kRenderTransAlpha || vid.rendermode == kRenderTransTexture ) )
			{
				pixel_t screen = dest[u];                    //  | 0xff & screen & src ;
				dest[u] = BLEND_ALPHA( alpha, src, screen ); // vid.alphamap[( alpha << 16)|(src & 0xff00)|(screen>>8)] << 8 | (screen & 0xff) >> 3 | ((src & 0xff) >> 3);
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
screen fades. Done in full 565 precision: the blending tables everything else
uses have two bits of blue and seven opacities, which turned fades from black
purple and orange. Large fills go through a table of what becomes of each of the
65536 pixel values, made again only when the colour changes.
=============
*/
static struct
{
	qboolean built;
	pixel_t  to565[65536];   // pixel_t -> 565
	pixel_t  from565[65536];
	pixel_t  map[65536];     // the current colour's
	byte     rgba[4];
	int      mode;
	qboolean map_valid;
} fill;

static void Draw_FillInit( void )
{
	for( uint i = 0; i < 65536; i++ )
	{
		// as in R_BuildScreenMap
		const uint m = i >> 8, j = i & 255;
		const uint r = (( m >> 5 ) & 7 ) << 2 | MOVE_BIT( j, 5, 1 ) | MOVE_BIT( j, 2, 0 );
		const uint g = (( m >> 2 ) & 7 ) << 3 | MOVE_BIT( j, 7, 2 ) | MOVE_BIT( j, 4, 1 ) | MOVE_BIT( j, 1, 0 );
		const uint b = ( m & 3 ) << 3 | MOVE_BIT( j, 6, 2 ) | MOVE_BIT( j, 3, 1 ) | MOVE_BIT( j, 0, 0 );
		const pixel_t c = r << 11 | g << 5 | b;

		fill.to565[i] = c;
		fill.from565[c] = i;
	}
	fill.built = true;
}

static inline pixel_t Draw_FillPixel( pixel_t screen, int mode, const uint *c, uint a )
{
	const pixel_t s = fill.to565[screen];
	uint r = s >> 11, g = ( s >> 5 ) & 63, b = s & 31;

	if( mode == kRenderTransAdd )
	{
		r += ( c[0] * a * 31 + 32512 ) / 65025;
		g += ( c[1] * a * 63 + 32512 ) / 65025;
		b += ( c[2] * a * 31 + 32512 ) / 65025;
		r = Q_min( r, 31 );
		g = Q_min( g, 63 );
		b = Q_min( b, 31 );
	}
	else if( mode == kRenderScreenFadeModulate )
	{
		r = ( r * c[0] + 127 ) / 255;
		g = ( g * c[1] + 127 ) / 255;
		b = ( b * c[2] + 127 ) / 255;
	}
	else
	{
		r = ( r * 255 * ( 255 - a ) + c[0] * a * 31 + 32512 ) / 65025;
		g = ( g * 255 * ( 255 - a ) + c[1] * a * 63 + 32512 ) / 65025;
		b = ( b * 255 * ( 255 - a ) + c[2] * a * 31 + 32512 ) / 65025;
	}

	return fill.from565[r << 11 | g << 5 | b];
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
