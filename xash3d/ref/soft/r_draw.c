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
		// (as in OpenGL: a picture drawn the normal way hides all that is behind it. The
		// black of the loading picture is transparent, says its file)
		transparent = vid.rendermode != kRenderNormal;
	}
	else
		buffer = pic->pixels[0];

	R_KeepPicture();

	for( int v = 0; v < height; v++ )
	{
		pixel_t       *dest = vid.buffer + ( y + v ) * vid.rowbytes + x;
		const uint    sv = ( skip + v ) * ( t2 - t1 ) / h + t1;
		const pixel_t *source = buffer + sv * pic->width + s1;
		const uint    fstep = (( s2 - s1 ) << 16 ) / w;
		uint          f = 0;

		for( uint u = 0; u < w; u++, f += fstep )
		{
			pixel_t src = source[f >> 16];
			uint    alpha = transparent ? PIXEL_A( src ) : 255;

			if( alpha == 0 )
				continue;

			if( vid.color != COLOR_WHITE )
				src = BLEND_COLOR( src, vid.color );

			if( vid.rendermode == kRenderTransAdd )
			{
				// (the colour has its own alpha in it already: see _TriColor4f)
				if( alpha < 255 )
					src = PIXEL_LIT( src, alpha * 257, alpha * 257, alpha * 257 );
				dest[u] = BLEND_ADD( src, dest[u] );
			}
			else if( vid.rendermode == kRenderScreenFadeModulate )
				dest[u] = BLEND_COLOR( dest[u], vid.color );
			else
			{
				if( vid.alpha < 255 )
					alpha = ( alpha * vid.alpha + 127 ) / 255;
				dest[u] = alpha == 255 ? ( src | PIXEL_OPAQUE ) : BLEND_ALPHA( alpha, src, dest[u] );
			}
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
screen fades
=============
*/
void Draw_Fill( int x, int y, int w, int h )
{
	const pixel_t color = PIXEL_RGB( vid.rgba[0], vid.rgba[1], vid.rgba[2] );
	const uint alpha = vid.rgba[3];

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

	if( w <= 0 || h <= 0 || ( alpha == 0 && vid.rendermode != kRenderScreenFadeModulate ))
		return;

	R_KeepPicture();

	for( int v = 0; v < h; v++ )
	{
		pixel_t *dest = vid.buffer + ( y + v ) * vid.rowbytes + x;

		if( vid.rendermode == kRenderScreenFadeModulate )
		{
			for( int u = 0; u < w; u++ )
				dest[u] = BLEND_COLOR( dest[u], color );
		}
		else if( vid.rendermode == kRenderTransAdd ) // (alpha is in the colour already: see _TriColor4f)
		{
			for( int u = 0; u < w; u++ )
				dest[u] = BLEND_ADD( color, dest[u] );
		}
		else if( alpha < 255 )
		{
			for( int u = 0; u < w; u++ )
				dest[u] = BLEND_ALPHA( alpha, color, dest[u] );
		}
		else
		{
			for( int u = 0; u < w; u++ )
				dest[u] = color;
		}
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
	tri_color_valid = false;
	vid.color = COLOR_WHITE;
	memset( vid.rgba, 255, sizeof( vid.rgba ));
	vid.is2d = enable;
	vid.alpha = 255;

	if( enable )
	{
		R_FlushSpans(); // the view first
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
