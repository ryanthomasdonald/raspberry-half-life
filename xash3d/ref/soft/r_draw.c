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

#include <stdatomic.h>
#include "r_local.h"
#include "r_vector.h"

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
Pictures are queued, and drawn at the end of the frame, or before anything else needs them
to be there, by all cores: each takes strips of the screen, and draws what is in them in
the order it came. Reading what is there and writing it back is most of the work in the
menu, and one core can't get more than half of what the memory has to give
=============
*/
typedef enum
{
	PIC_PICTURE,
	PIC_FILL,
	PIC_KEEP, // the last frame's picture, see R_KeepPicture
} pickind_t;

typedef struct
{
	pickind_t     kind;
	int           x, y, w, h; // on the screen, all of it
	const pixel_t *texels, *last;
	int           pitch;
	uint          fstep;      // along a row, 16.16
	int           skip, th, ph; // rows: texel ( skip + v ) * th / ph
	qboolean      transparent; // the picture's own alpha counts
	int           rendermode;
	pixel_t       color;
	byte          alpha;
} picture_t;

#define MAX_PICTURES 2048
#define PIC_STRIP    32 // lines

static picture_t  pictures[MAX_PICTURES];
static int        numpictures;
static atomic_int nextstrip;

/*
=============
R_DrawRow

A row of a picture, or of one colour. The menu is a million pixels of this a frame,
so what they have in common is decided first, and then four are done at once
=============
*/
#define ROW_PIXELS 128 // at a time

typedef enum
{
	ROW_COPY,     // as it is
	ROW_BLEND,    // by its alpha, and the 2D alpha
	ROW_ADD,
	ROW_MODULATE, // darkens what is there
} row_style_t;

static inline __attribute__(( always_inline )) uint4 R_RowPixels4( uint4 src, uint4 dst, const row_style_t style, const qboolean tinted, const qboolean faded, const color8_t color, uint4 alpha )
{
	uint4 a = src >> 24;
	uint4 p = tinted ? R_Color4( src, color ) : src;

	if( style == ROW_COPY )
		return p | PIXEL_OPAQUE;

	const uint4 none = (uint4)( a == 0 );

	if( style == ROW_MODULATE )
		p = R_Color4( dst, color );
	else if( style == ROW_ADD ) // (the colour has its own alpha in it already: see _TriColor4f)
		p = R_Add4( R_Fade4( p, a ), dst );
	else
	{
		if( faded ) // times the 2D alpha / 255
		{
			const ushort8 x = (ushort8)a * (ushort8)alpha + 127;

			a = (uint4)(( x + 1 + ( x >> 8 )) >> 8 ) & 0xFF;
		}
		p = R_Blend4( a, p, dst );
	}

	return ( p & ~none ) | ( dst & none );
}

static inline __attribute__(( always_inline )) void R_RowStyle( pixel_t *dest, const pixel_t *src, int count, uint opaque, const row_style_t style, const qboolean tinted, const qboolean faded, const picture_t *pic )
{
	const color8_t color = R_SetColor8( pic->color );
	const uint4    alpha = (uint4){ 0 } + pic->alpha;
	uint4          s, d = { 0 };

	for( ; count >= 4; count -= 4, src += 4, dest += 4 )
	{
		memcpy( &s, src, sizeof( s ));
		if( style != ROW_COPY )
			memcpy( &d, dest, sizeof( d ));
		d = R_RowPixels4( s | opaque, d, style, tinted, faded, color, alpha );
		memcpy( dest, &d, sizeof( d ));
	}

	if( count > 0 )
	{
		s = d = (uint4){ 0 };
		memcpy( &s, src, count * sizeof( *src ));
		memcpy( &d, dest, count * sizeof( *dest ));
		d = R_RowPixels4( s | opaque, d, style, tinted, faded, color, alpha );
		memcpy( dest, &d, count * sizeof( *dest ));
	}
}

static void R_DrawRow( pixel_t *dest, const pixel_t *source, const picture_t *pic )
{
	const uint     fstep = pic->fstep;
	const qboolean transparent = pic->transparent;
	int            count = pic->w;
	const uint     opaque = transparent ? 0 : PIXEL_OPAQUE;
	const qboolean tinted = pic->color != COLOR_WHITE;
	pixel_t        row[ROW_PIXELS];

	if( fstep != 0x10000 && !tinted && !transparent && pic->alpha == 255 && pic->rendermode != kRenderTransAdd && pic->rendermode != kRenderScreenFadeModulate )
	{
		for( uint u = 0, f = 0; u < count; u++, f += fstep )
			dest[u] = source[f >> 16] | PIXEL_OPAQUE;
		return;
	}

	for( uint f = 0; count > 0; )
	{
		const int     n = Q_min( count, ROW_PIXELS );
		const pixel_t *src = row;

		if( fstep == 0x10000 )
			src = source + ( f >> 16 );
		else
		{
			for( uint u = 0; u < n; u++ )
				row[u] = source[( f + u * fstep ) >> 16];
		}

		if( pic->rendermode == kRenderTransAdd )
			R_RowStyle( dest, src, n, opaque, ROW_ADD, tinted, false, pic );
		else if( pic->rendermode == kRenderScreenFadeModulate )
			R_RowStyle( dest, src, n, opaque, ROW_MODULATE, false, false, pic );
		else if( pic->alpha < 255 )
			R_RowStyle( dest, src, n, opaque, ROW_BLEND, true, true, pic );
		else if( transparent && tinted )
			R_RowStyle( dest, src, n, opaque, ROW_BLEND, true, false, pic );
		else if( transparent )
			R_RowStyle( dest, src, n, opaque, ROW_BLEND, false, false, pic );
		else if( tinted )
			R_RowStyle( dest, src, n, opaque, ROW_COPY, true, false, pic );
		else R_RowStyle( dest, src, n, opaque, ROW_COPY, false, false, pic );

		f += n * fstep;
		dest += n;
		count -= n;
	}
}

/*
=============
R_SmallPicture

The menu's background is 2560 pixels wide, in 77 pieces. To draw it at 960 all of it
came through the memory, every frame, for one texel in seven. A picture that is drawn
a good deal smaller than it is, and the same way twice, is made that size once: each
pixel the average of the texels it stands for, which looks better as well
=============
*/
#define SMALL_TEXELS ( 1 << 19 ) // a frame: the menu opens over some frames, not after a pause

uint r_smalltexels; // this frame

void R_FreeSmallPicture( image_t *pic )
{
	if( pic->small.pixels )
		R_FinishPictures(); // (it may be in the queue)
	if( pic->small.pixels )
		Mem_Free( pic->small.pixels );
	memset( &pic->small, 0, sizeof( pic->small ));
}

static void R_SumRow( uint64_t *column, const pixel_t *src, int count )
{
	const byte16 zero = { 0 };

	for( ; count >= 4; count -= 4, src += 4, column += 4 )
	{
		byte16  p;
		ushort8 lo, hi;

		memcpy( &p, src, sizeof( p ));
		memcpy( &lo, column, sizeof( lo ));
		memcpy( &hi, column + 2, sizeof( hi ));
		lo += (ushort8)__builtin_shuffle( p, zero, (byte16){ 0, 16, 1, 17, 2, 18, 3, 19, 4, 20, 5, 21, 6, 22, 7, 23 } );
		hi += (ushort8)__builtin_shuffle( p, zero, (byte16){ 8, 24, 9, 25, 10, 26, 11, 27, 12, 28, 13, 29, 14, 30, 15, 31 } );
		memcpy( column, &lo, sizeof( lo ));
		memcpy( column + 2, &hi, sizeof( hi ));
	}
	for( ; count > 0; count--, src++, column++ )
		*column += ( *src & 0xFF ) | (uint64_t)( *src >> 8 & 0xFF ) << 16 | (uint64_t)( *src >> 16 & 0xFF ) << 32;
}

static qboolean R_SmallPicture( image_t *pic, int w, int h, int s1, int t1, int s2, int t2 )
{
	const int sw = s2 - s1, th = t2 - t1;

	// (up to 16 to one each way, or the sums below don't fit)
	if( sw < w || th < h || sw * th < w * h * 2 || sw > w * 15 || th > h * 15 )
		return false;

	if( pic->small.w != w || pic->small.h != h || pic->small.s1 != s1 || pic->small.t1 != t1 || pic->small.s2 != s2 || pic->small.t2 != t2 )
	{
		R_FreeSmallPicture( pic );
		pic->small.w = w;
		pic->small.h = h;
		pic->small.s1 = s1;
		pic->small.t1 = t1;
		pic->small.s2 = s2;
		pic->small.t2 = t2;
		return false;
	}

	if( pic->small.pixels )
		return true;
	if( r_smalltexels >= SMALL_TEXELS )
		return false;
	r_smalltexels += sw * th;

	pixel_t  *dst = pic->small.pixels = Mem_Malloc( r_temppool, w * h * sizeof( pixel_t ));
	uint64_t *column = Mem_Malloc( r_temppool, ( sw + 3 ) * sizeof( *column )); // a texel's channels, 16 bits each

	for( int y = 0; y < h; y++ )
	{
		const int v0 = t1 + y * th / h, v1 = t1 + ( y + 1 ) * th / h;

		// first down, all columns at once
		memset( column, 0, sw * sizeof( *column ));
		for( int v = v0; v < v1; v++ )
			R_SumRow( column, pic->pixels[0] + v * pic->width + s1, sw );

		for( int x = 0; x < w; x++ ) // then across
		{
			const int  u0 = x * sw / w, u1 = ( x + 1 ) * sw / w;
			const uint n = ( u1 - u0 ) * ( v1 - v0 ), each = (( 1 << 24 ) + n - 1 ) / n; // (exact: n is 225 at most)
			uint64_t   sum = 0x0001000100010001ull * ( n / 2 );

			for( int u = u0; u < u1; u++ )
				sum += column[u];
			*dst++ = PIXEL_RGB( (uint64_t)( sum >> 32 & 0xFFFF ) * each >> 24, (uint64_t)( sum >> 16 & 0xFFFF ) * each >> 24, (uint64_t)( sum & 0xFFFF ) * each >> 24 );
		}
	}
	Mem_Free( column );
	return true;
}

/*
=============
R_FillRow

R_DrawRow with one colour: what doesn't change along the row is worked out before it. On
Xen the whole screen is tinted, every frame
=============
*/
static inline __attribute__(( always_inline )) uint4 R_FillPixels4( uint4 dst, const row_style_t style, uint4 color, const color8_t c, ushort8 left )
{
	if( style == ROW_COPY )
		return color;
	if( style == ROW_MODULATE )
		return R_Color4( dst, c );
	if( style == ROW_ADD )
		return R_Add4( color, dst );
	return PIXEL_OPAQUE | R_Pixels( R_RedBlue( dst ) * left + c.rb, R_AlphaGreen( dst ) * left + c.ag );
}

static inline __attribute__(( always_inline )) void R_FillRow( pixel_t *dest, int count, pixel_t color, uint alpha, const row_style_t style )
{
	const uint4   color4 = (uint4){ 0 } + color;
	const uint    a = alpha + ( alpha >> 7 ); // as BLEND_ALPHA
	const ushort8 left = (ushort8){ 0 } + (uint16_t)( 256 - a );
	color8_t      c = R_SetColor8( color );
	uint4         d = { 0 };

	if( style == ROW_BLEND )
	{
		c.rb = R_RedBlue( color4 ) * (uint16_t)a + 0x80;
		c.ag = R_AlphaGreen( color4 ) * (uint16_t)a + 0x80;
	}

	for( ; count >= 4; count -= 4, dest += 4 )
	{
		memcpy( &d, dest, sizeof( d ));
		d = R_FillPixels4( d, style, color4, c, left );
		memcpy( dest, &d, sizeof( d ));
	}
	if( count > 0 )
	{
		memcpy( &d, dest, count * sizeof( *dest ));
		d = R_FillPixels4( d, style, color4, c, left );
		memcpy( dest, &d, count * sizeof( *dest ));
	}
}

/*
=============
R_DrawPicture

The lines from top to bottom of one
=============
*/
static void R_DrawPicture( const picture_t *pic, int top, int bottom )
{
	top = Q_max( top, pic->y );
	bottom = Q_min( bottom, pic->y + pic->h );

	for( int y = top; y < bottom; y++ )
	{
		pixel_t *dest = vid.buffer + y * vid.rowbytes + pic->x;

		if( pic->kind == PIC_KEEP )
			memcpy( dest, pic->last + y * vid.rowbytes, pic->w * sizeof( *dest ));
		else if( pic->kind == PIC_PICTURE )
			R_DrawRow( dest, pic->texels + ( pic->skip + y - pic->y ) * pic->th / pic->ph * pic->pitch, pic );
		else if( pic->rendermode == kRenderScreenFadeModulate )
			R_FillRow( dest, pic->w, pic->color, 255, ROW_MODULATE );
		else if( pic->rendermode == kRenderTransAdd ) // (alpha is in the colour already: see _TriColor4f)
			R_FillRow( dest, pic->w, pic->color, 255, ROW_ADD );
		else if( pic->alpha < 255 )
			R_FillRow( dest, pic->w, pic->color, pic->alpha, ROW_BLEND );
		else R_FillRow( dest, pic->w, pic->color, 255, ROW_COPY );
	}
}

// the menu's background comes in tiles, from the left: do the pictures from first on cover
// these lines, before any is seen through?
static qboolean R_StripCovered( int first, int top, int bottom )
{
	int covered = 0;

	for( int i = first; i < numpictures; i++ )
	{
		const picture_t *pic = &pictures[i];

		if( pic->y >= bottom || pic->y + pic->h <= top )
			continue;
		if( pic->y > top || pic->y + pic->h < bottom || pic->x > covered || pic->transparent || pic->alpha < 255
			|| pic->rendermode == kRenderTransAdd || pic->rendermode == kRenderScreenFadeModulate )
			return false;
		covered = Q_max( covered, pic->x + pic->w );
		if( covered >= vid.width )
			return true;
	}

	return false;
}

static void R_DrawPictureStrips( void *arg )
{
	int strip;

	while(( strip = atomic_fetch_add( &nextstrip, 1 )) * PIC_STRIP < vid.height )
	{
		const int top = strip * PIC_STRIP, bottom = Q_min( top + PIC_STRIP, vid.height );
		int       i = 0;

		if( pictures[0].kind == PIC_KEEP && R_StripCovered( 1, top, bottom ))
			i = 1;
		for( ; i < numpictures; i++ )
			R_DrawPicture( &pictures[i], top, bottom );
	}
}

/*
=============
R_FinishPictures

Draw what is queued
=============
*/
void R_FinishPictures( void )
{
	int pixels = 0;

	if( !numpictures )
		return;

	for( int i = 0; i < numpictures; i++ )
		pixels += pictures[i].w * pictures[i].h;

	if( pixels > 20000 ) // (a HUD alone isn't worth waking the others)
	{
		atomic_store( &nextstrip, 0 );
		R_RunJob( R_DrawPictureStrips, NULL );
	}
	else
	{
		for( int i = 0; i < numpictures; i++ )
			R_DrawPicture( &pictures[i], 0, vid.height );
	}
	numpictures = 0;
}

static picture_t *R_QueuePicture( pickind_t kind, int x, int y, int w, int h )
{
	if( numpictures == MAX_PICTURES )
		R_FinishPictures();

	if( vid.stale && kind != PIC_KEEP ) // first the last frame's
	{
		vid.stale = false;
		R_QueuePicture( PIC_KEEP, 0, 0, vid.width, vid.height )->last = vid.last;
	}

	picture_t *pic = &pictures[numpictures++];

	memset( pic, 0, sizeof( *pic ));
	pic->kind = kind;
	pic->x = x;
	pic->y = y;
	pic->w = w;
	pic->h = h;
	pic->rendermode = vid.rendermode;
	pic->color = vid.color;
	pic->alpha = vid.alpha;
	return pic;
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

	if( w <= 0 || (int)height <= 0 )
		return;

	const qboolean small = !transparent && skip == 0 && R_SmallPicture( pic, w, h, s1, t1, s2, t2 );
	picture_t      *p = R_QueuePicture( PIC_PICTURE, x, y, w, height );

	if( small )
	{
		p->texels = pic->small.pixels;
		p->pitch = w;
		p->fstep = 0x10000;
		p->th = p->ph = 1;
	}
	else
	{
		p->texels = buffer + t1 * pic->width + s1;
		p->pitch = pic->width;
		p->fstep = (( s2 - s1 ) << 16 ) / w;
		p->skip = skip;
		p->th = t2 - t1;
		p->ph = h;
	}
	p->transparent = transparent;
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

	if( w <= 0 || h <= 0 || ( vid.alpha == 0 && vid.rendermode != kRenderScreenFadeModulate ))
		return;

	R_QueuePicture( PIC_FILL, x, y, w, h )->color = PIXEL_RGB( vid.rgba[0], vid.rgba[1], vid.rgba[2] );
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
