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
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif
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
	const short   (*trim)[2]; // see R_TrimPicture. NULL: draw all of it
	int           s1, sw;     // the texels of a row, for that
	uint64_t      made;       // from what, if texels is only for this time (R_ScaledOnce)
	uint64_t      key;        // what will be seen of it (R_StripKey)
} picture_t;

#define MAX_PICTURES 2048
#define PIC_STRIP    32 // lines

static picture_t  pictures[MAX_PICTURES];
static int        numpictures;
static atomic_int nextstrip;
static int        numscaled;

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

static void R_DrawRow( pixel_t *dest, const pixel_t *source, const picture_t *pic, uint first, int count )
{
	const uint     fstep = pic->fstep;
	const qboolean transparent = pic->transparent;
	const uint     opaque = transparent ? 0 : PIXEL_OPAQUE;
	const qboolean tinted = pic->color != COLOR_WHITE;
	pixel_t        row[ROW_PIXELS];

	if( fstep != 0x10000 && !tinted && !transparent && pic->alpha == 255 && pic->rendermode != kRenderTransAdd && pic->rendermode != kRenderScreenFadeModulate )
	{
		for( uint u = 0, f = first * fstep; u < count; u++, f += fstep )
			dest[u] = source[f >> 16] | PIXEL_OPAQUE;
		return;
	}

	for( uint f = first * fstep; count > 0; )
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
R_ScaleTexels

A picture at another size: each pixel is the average of just what it covers, parts of
texels included. Smaller, nothing gets lost; larger, texels stay sharp, but none is wider
than the next. With alpha, by it: what can't be seen has no colour
=============
*/
#define MAX_SCALED 2048 // texels in a row

static inline __attribute__(( always_inline )) void R_WeighRow( uint64_t *column, const pixel_t *src, int count, uint weight, const qboolean alpha )
{
	const byte16  zero = { 0 };
	const ushort8 w = (ushort8){ 0 } + (uint16_t)weight;

	for( ; count > 0; count -= 4, src += 4, column += 4 )
	{
		uint4   p = { 0 };
		ushort8 lo, hi;

		if( count >= 4 )
			memcpy( &p, src, sizeof( p ));
		else memcpy( &p, src, count * sizeof( *src ));
		if( alpha )
			p = R_Fade4( p, p >> 24 ) | ( p & PIXEL_OPAQUE );
		memcpy( &lo, column, sizeof( lo ));
		memcpy( &hi, column + 2, sizeof( hi ));
		lo += w * (ushort8)__builtin_shuffle( (byte16)p, zero, (byte16){ 0, 16, 1, 17, 2, 18, 3, 19, 4, 20, 5, 21, 6, 22, 7, 23 } );
		hi += w * (ushort8)__builtin_shuffle( (byte16)p, zero, (byte16){ 8, 24, 9, 25, 10, 26, 11, 27, 12, 28, 13, 29, 14, 30, 15, 31 } );
		memcpy( column, &lo, sizeof( lo ));
		memcpy( column + 2, &hi, sizeof( hi ));
	}
}

// how much of pixel i, of 256, is before the end of texel t: size texels on count pixels
static inline uint R_Covered( int i, int t, int size, int count )
{
	const int part = ( t + 1 ) * count - i * size; // in texels of 1 / count

	return part >= size ? 256 : ( part * 256 + size / 2 ) / size;
}

// c more of the four channels of x, times weight
static inline __attribute__(( always_inline )) uint4 R_Weigh( uint4 sum, uint64_t x, uint weight )
{
#ifdef __ARM_NEON
	return (uint4)vmlal_n_u16( (uint32x4_t)sum, vcreate_u16( x ), weight );
#else
	return sum + (uint4)__builtin_shuffle( (ushort8)(long2){ x, 0 }, (ushort8){ 0 }, (ushort8){ 0, 8, 1, 9, 2, 10, 3, 11 } ) * weight;
#endif
}

static void R_ScaleTexels( pixel_t *dst, int w, int h, const pixel_t *src, int pitch, int sw, int th, const qboolean alpha )
{
	static uint64_t column[MAX_SCALED + 4]; // a texel's channels, 16 bits each

	for( int y = 0; y < h; y++ )
	{
		// first down, all columns at once
		memset( column, 0, sw * sizeof( *column ));
		for( uint v = y * th / h, from = 0; from < 256; v++ )
		{
			const uint to = R_Covered( y, v, th, h );

			if( to > from )
			{
				if( alpha )
					R_WeighRow( column, src + v * pitch, sw, to - from, true );
				else R_WeighRow( column, src + v * pitch, sw, to - from, false );
			}
			from = to;
		}

		// then across. The end of texel u is part / sw into the pixel: see R_Covered
		const uint64_t each = ((uint64_t)256 << 32 ) / sw;
		int part = w; // of texel 0 in pixel 0

		for( int x = 0, u = 0; x < w; x++ )
		{
			uint4 sum = { 0x8000, 0x8000, 0x8000, 0x8000 };
			uint  from = 0;

			for( ; part < sw; u++, part += w )
			{
				const uint to = ( part * each + ( 1u << 31 )) >> 32;

				sum = R_Weigh( sum, column[u], to - from );
				from = to;
			}
			sum = R_Weigh( sum, column[u], 256 - from );
			if( part == sw ) // it ends with the pixel
			{
				u++;
				part += w;
			}
			part -= sw;

			const byte16  bytes = (byte16)sum; // the third of each four is the value
			const pixel_t p = ((uint4)__builtin_shuffle( bytes, (byte16){ 2, 6, 10, 14, 2, 6, 10, 14, 2, 6, 10, 14, 2, 6, 10, 14 } ))[0];

			if( !alpha )
				*dst++ = p | PIXEL_OPAQUE;
			else
			{
				const uint a = PIXEL_A( p );

				if( a == 0 )
					*dst++ = 0;
				else if( a == 255 )
					*dst++ = p;
				else *dst++ = a << 24 | Q_min(( PIXEL_R( p ) * 255 + a / 2 ) / a, 255 ) << 16
					| Q_min(( PIXEL_G( p ) * 255 + a / 2 ) / a, 255 ) << 8 | Q_min(( PIXEL_B( p ) * 255 + a / 2 ) / a, 255 );
			}
		}
	}
}

/*
=============
R_EnlargeTexels

The menu's buttons are 156 pixels wide, and 389 on a screen of 1920x1200. R_ScaleTexels
keeps texels sharp, which looks like steps there. This is for pictures that get larger: a
smooth curve through the four texels around each pixel, both ways (Catmull and Rom's: a
little crisper than the display chip's). Texels beyond the picture's part are those at its
edge: next to it is another button
=============
*/
typedef float float4 __attribute__(( vector_size( 16 )));

// the four weights of a place, 0 to 1 of the way from the second texel to the third
static float4 R_Weights( float f )
{
	const float b = 0.0f, c = 0.5f;
	float4      w;

	for( int i = 0; i < 4; i++ )
	{
		const float x = fabsf( f + 1 - i );

		if( x < 1 )
			w[i] = (( 12 - 9 * b - 6 * c ) * x * x * x + ( -18 + 12 * b + 6 * c ) * x * x + ( 6 - 2 * b )) / 6;
		else if( x < 2 )
			w[i] = (( -b - 6 * c ) * x * x * x + ( 6 * b + 30 * c ) * x * x + ( -12 * b - 48 * c ) * x + ( 8 * b + 24 * c )) / 6;
		else w[i] = 0;
	}
	return w;
}

static inline float4 R_Float4( pixel_t p, qboolean alpha )
{
	const float a = PIXEL_A( p );
	float4      f = { PIXEL_R( p ), PIXEL_G( p ), PIXEL_B( p ), 255.0f };

	return alpha ? f * ( a / 255.0f ) : f; // (what can't be seen has no colour)
}

static void R_EnlargeTexels( pixel_t *dst, int w, int h, const pixel_t *src, int pitch, int sw, int th, const qboolean alpha )
{
	static float4 column[MAX_SCALED], weights[MAX_SCALED];
	static short  from[MAX_SCALED];

	for( int x = 0; x < w; x++ )
	{
		const float u = ( x + 0.5f ) * sw / w - 0.5f, whole = floorf( u );

		from[x] = whole;
		weights[x] = R_Weights( u - whole );
	}

	for( int y = 0; y < h; y++ )
	{
		// first down, all columns at once
		const float  v = ( y + 0.5f ) * th / h - 0.5f, whole = floorf( v );
		const float4 down = R_Weights( v - whole );

		for( int i = 0; i < 4; i++ )
		{
			const pixel_t *row = src + bound( 0, (int)whole - 1 + i, th - 1 ) * pitch;

			for( int x = 0; x < sw; x++ )
				column[x] = ( i ? column[x] : (float4){ 0 } ) + R_Float4( row[x], alpha ) * down[i];
		}

		// then across
		for( int x = 0; x < w; x++ )
		{
			float4 sum = { 0 };

			for( int i = 0; i < 4; i++ )
				sum += column[bound( 0, from[x] - 1 + i, sw - 1 )] * weights[x][i];

			const float a = bound( 0.0f, sum[3], 255.0f );
			uint        rgb[3];

			if( a < 0.5f )
			{
				*dst++ = 0;
				continue;
			}
			for( int i = 0; i < 3; i++ )
				rgb[i] = bound( 0.0f, sum[i] * ( alpha ? 255.0f / a : 1.0f ), 255.0f ) + 0.5f;
			*dst++ = PIXEL_RGB( rgb[0], rgb[1], rgb[2] ) | (uint)( alpha ? a + 0.5f : 255.0f ) << 24;
		}
	}
}

static void R_ResizeTexels( pixel_t *dst, int w, int h, const pixel_t *src, int pitch, int sw, int th, const qboolean alpha )
{
	if( w >= sw && h >= th )
		R_EnlargeTexels( dst, w, h, src, pitch, sw, th, alpha );
	else R_ScaleTexels( dst, w, h, src, pitch, sw, th, alpha );
}

/*
=============
R_SmallPicture

The menu's background is 2560 pixels wide, in 77 pieces. To draw it at 960 all of it
came through the memory, every frame, for one texel in seven. A picture that isn't drawn at
its own size, but the same way twice, is made that size once
=============
*/
#define SMALL_TEXELS ( 1 << 19 ) // a frame: the menu opens over some frames, not after a pause

uint r_smalltexels; // this frame

void R_FreeSmallPicture( image_t *pic )
{
	for( int i = 0; i < SMALL_PICTURES; i++ )
	{
		if( !pic->small[i].pixels )
			continue;
		R_FinishPictures(); // (it may be in the queue)
		Mem_Free( pic->small[i].pixels );
	}
	memset( pic->small, 0, sizeof( pic->small ));
}

static const pixel_t *R_SmallPicture( image_t *pic, int w, int h, int s1, int t1, int s2, int t2 )
{
	static uint  clock;
	const int    sw = s2 - s1, th = t2 - t1;
	const short  how[6] = { w, h, s1, t1, s2, t2 };
	smallpic_t   *s = NULL, *oldest = &pic->small[0];

	if(( sw == w && th == h ) || sw > MAX_SCALED || w > MAX_SCALED )
		return NULL;

	// (more than one: a digit is 26 pixels wide here and 27 there)
	for( int i = 0; i < SMALL_PICTURES && !s; i++ )
	{
		if( !memcmp( pic->small[i].how, how, sizeof( how )))
			s = &pic->small[i];
		if( pic->small[i].used < oldest->used )
			oldest = &pic->small[i];
	}
	clock++;

	if( !s )
	{
		if( oldest->pixels )
		{
			R_FinishPictures();
			Mem_Free( oldest->pixels );
		}
		memcpy( oldest->how, how, sizeof( how ));
		oldest->pixels = NULL;
		oldest->used = clock;
		return NULL;
	}

	s->used = clock;
	if( s->pixels )
		return s->pixels;
	if( r_smalltexels >= SMALL_TEXELS )
		return NULL;
	r_smalltexels += Q_max( sw * th, w * h );

	s->pixels = Mem_Malloc( r_temppool, w * h * sizeof( pixel_t ));
	R_ResizeTexels( s->pixels, w, h, pic->pixels[0] + t1 * pic->width + s1, pic->width, sw, th, false );
	return s->pixels;
}

/*
=============
R_ScaledOnce

The other small ones, and those with alpha (text): made for this one time. (Not the
menu's background, while it waits for its turn above: that is five million texels)
=============
*/
#define SCALED_ONCE   32768 // pixels, at most (a button is 389x64 on 1920x1200)
#define SCALED_PIXELS ( 16 * SCALED_ONCE )

static pixel_t scaled[SCALED_PIXELS];
// numscaled: pixels in use, until R_FinishPictures

static const pixel_t *R_ScaledOnce( int w, int h, const pixel_t *src, int pitch, int sw, int th, qboolean alpha )
{
	if(( sw == w && th == h ) || w * h > SCALED_ONCE || sw * th > SCALED_ONCE || r_smalltexels >= SMALL_TEXELS )
		return NULL;
	r_smalltexels += sw * th;

	if( numscaled + w * h > SCALED_PIXELS )
		R_FinishPictures();

	pixel_t *dst = scaled + numscaled;

	numscaled += w * h;
	R_ResizeTexels( dst, w, h, src, pitch, sw, th, alpha );
	return dst;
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
R_TrimPicture

The menu's glowing letters are half a screen of pixels, nearly all of them transparent.
Where the others begin and end, in each row
=============
*/
static const short ( *R_TrimPicture( image_t *pic ))[2]
{
	if( !pic->trim && pic->alpha_pixels && pic->width < 32768 )
	{
		pic->trim = Mem_Malloc( r_temppool, pic->height * sizeof( *pic->trim ));
		for( int y = 0; y < pic->height; y++ )
		{
			const pixel_t *row = pic->alpha_pixels + y * pic->width;
			int           first = 0, end = pic->width;

			while( end > 0 && PIXEL_A( row[end - 1] ) == 0 )
				end--;
			while( first < end && PIXEL_A( row[first] ) == 0 )
				first++;
			pic->trim[y][0] = first;
			pic->trim[y][1] = end;
		}
	}
	return (const short (*)[2])pic->trim;
}

/*
=============
R_DrawPicture

The lines from top to bottom of one. pixels: where the screen's first line is, or would be
=============
*/
static void R_DrawPicture( const picture_t *pic, int top, int bottom, pixel_t *pixels )
{
	top = Q_max( top, pic->y );
	bottom = Q_min( bottom, pic->y + pic->h );

	for( int y = top; y < bottom; y++ )
	{
		pixel_t *dest = pixels + y * vid.rowbytes + pic->x;

		if( pic->kind == PIC_KEEP )
			memcpy( dest, pic->last + y * vid.rowbytes, pic->w * sizeof( *dest ));
		else if( pic->kind == PIC_PICTURE )
		{
			const int row = ( pic->skip + y - pic->y ) * pic->th / pic->ph;
			int       first = 0, end = pic->w;

			if( pic->trim )
			{
				// pixel u shows texel u * fstep >> 16
				const int a = pic->trim[row][0] - pic->s1, b = pic->trim[row][1] - pic->s1;

				if( a >= pic->sw || b <= 0 )
					continue;
				if( a > 0 )
					first = (((uint64_t)a << 16 ) + pic->fstep - 1 ) / pic->fstep;
				if( b < pic->sw )
					end = Q_min( end, (int)(((( uint64_t )b << 16 ) + pic->fstep - 1 ) / pic->fstep ));
				if( first >= end )
					continue;
			}
			R_DrawRow( dest + first, pic->texels + row * pic->pitch, pic, first, end - first );
		}
		else if( pic->rendermode == kRenderScreenFadeModulate )
			R_FillRow( dest, pic->w, pic->color, 255, ROW_MODULATE );
		else if( pic->rendermode == kRenderTransAdd ) // (alpha is in the colour already: see _TriColor4f)
			R_FillRow( dest, pic->w, pic->color, 255, ROW_ADD );
		else if( pic->alpha < 255 )
			R_FillRow( dest, pic->w, pic->color, pic->alpha, ROW_BLEND );
		else R_FillRow( dest, pic->w, pic->color, 255, ROW_COPY );
	}
}

/*
=============
R_StripKey

A menu hardly changes, and was drawn anew for every frame, all of the screen. But the
display has three buffers, which take turns, and what was drawn in one is still there when
its turn comes again. So each strip has a number for all that is drawn in it, and is left
alone if that is what this buffer has already.

That counts only for strips that the pictures cover without gaps (the menu's background
does): in others something from before can be seen. Whoever else draws calls
R_PictureChanged
=============
*/
#define PIC_STRIPS   ( MAXHEIGHT / PIC_STRIP + 1 )
#define KEPT_BUFFERS 4

uint r_texturechanges; // a texture's texels aren't what they were

static struct
{
	const pixel_t *buffer;
	uint          used;
	uint64_t      strips[PIC_STRIPS]; // 0: don't know
} kept[KEPT_BUFFERS];

static uint64_t *keptstrips; // of the buffer that is drawn in
static int      freshstrip;  // drawn in any case: whatever went wrong is gone two seconds later
static int      solid[MAX_PICTURES], numsolid; // pictures that hide what is behind them

void R_ForgetKept( void )
{
	memset( kept, 0, sizeof( kept ));
}

static uint64_t *R_KeptStrips( void )
{
	static uint clock;
	int         n = 0;

	for( int i = 0; i < KEPT_BUFFERS; i++ )
	{
		if( kept[i].buffer == vid.buffer )
		{
			n = i;
			break;
		}
		if( kept[i].used < kept[n].used )
			n = i;
	}
	if( kept[n].buffer != vid.buffer )
	{
		memset( &kept[n], 0, sizeof( kept[n] ));
		kept[n].buffer = vid.buffer;
	}
	kept[n].used = ++clock;
	return kept[n].strips;
}

void R_PictureChanged( void )
{
	memset( R_KeptStrips(), 0, sizeof( kept[0].strips ));
}

static inline uint64_t R_Mix( uint64_t key, uint64_t value )
{
	key = ( key ^ value ) * 0x9E3779B97F4A7C15ull;
	return key ^ key >> 32;
}

static uint64_t R_PictureKey( const picture_t *pic )
{
	uint64_t key = R_Mix( r_texturechanges, pic->kind | pic->rendermode << 4 | pic->transparent << 12 | (uint64_t)pic->alpha << 16 | (uint64_t)pic->color << 32 );

	key = R_Mix( key, (uint)pic->x | (uint64_t)(uint)pic->y << 32 );
	key = R_Mix( key, (uint)pic->w | (uint64_t)(uint)pic->h << 32 );
	key = R_Mix( key, pic->made ? pic->made : (uintptr_t)pic->texels );
	key = R_Mix( key, (uint)pic->pitch | (uint64_t)pic->fstep << 32 );
	key = R_Mix( key, (uint)pic->skip | (uint64_t)(uint)pic->th << 32 );
	return R_Mix( key, (uint)pic->ph );
}

static uint64_t R_StripKey( int first, int top, int bottom )
{
	uint64_t key = 1;

	for( int i = first; i < numpictures; i++ )
	{
		const picture_t *pic = &pictures[i];

		if( pic->kind != PIC_KEEP && pic->y < bottom && pic->y + pic->h > top )
			key = R_Mix( key, pic->key );
	}
	return key ? key : 1;
}

// do these solid pictures, and those after them, cover these lines? (The background comes
// in tiles)
static qboolean R_StripCovered( int first, int top, int bottom )
{
	while( top < bottom )
	{
		int covered = 0, down = bottom; // lines from top to down

		while( covered < vid.width )
		{
			int next = covered;

			for( int i = first; i < numsolid; i++ )
			{
				const picture_t *pic = &pictures[solid[i]];

				if( pic->y <= top && pic->y + pic->h > top && pic->x <= covered && pic->x + pic->w > next )
				{
					next = pic->x + pic->w;
					down = Q_min( down, pic->y + pic->h );
				}
			}
			if( next == covered )
				return false;
			covered = next;
		}
		top = down;
	}

	return true;
}

// the first picture that can be seen in these lines: those before it are behind others, all
// of them. -1: what was there before the pictures can be seen
static int R_FirstSeen( int top, int bottom )
{
	int covers = 0, not = numsolid;

	if( !R_StripCovered( 0, top, bottom ))
		return -1;

	while( not - covers > 1 )
	{
		const int i = ( covers + not ) / 2;

		if( R_StripCovered( i, top, bottom ))
			covers = i;
		else not = i;
	}
	return solid[covers];
}

static void R_DrawPictureStrips( void *arg )
{
	int strip;

	while(( strip = atomic_fetch_add( &nextstrip, 1 )) * PIC_STRIP < vid.height )
	{
		const int top = strip * PIC_STRIP, bottom = Q_min( top + PIC_STRIP, vid.height );
		const int      first = R_FirstSeen( top, bottom );
		const uint64_t key = first >= 0 ? R_StripKey( first, top, bottom ) : 0;

		if( key && key == keptstrips[strip] && strip != freshstrip )
			continue;
		for( int i = Q_max( first, 0 ); i < numpictures; i++ )
			R_DrawPicture( &pictures[i], top, bottom, vid.buffer );
		keptstrips[strip] = key;
	}
}

/*
=============
R_OverPictures

Where they are over these lines: a bit for so many pixels. And drawing them there: the HUD
is drawn with the view under it (R_DrawView)
=============
*/
uint64_t R_OverPictures( int top, int bottom, int block )
{
	uint64_t over = 0;

	for( int i = 0; i < numpictures; i++ )
	{
		const picture_t *pic = &pictures[i];

		if( pic->y < bottom && pic->y + pic->h > top )
		{
			const int from = pic->x / block, to = Q_min(( pic->x + pic->w - 1 ) / block, 63 );

			if( from <= to )
				over |= ( ~0ull >> ( 63 - to )) & ( ~0ull << from );
		}
	}
	return over;
}

static void R_PicturesOver( int top, int bottom, pixel_t *pixels )
{
	for( int i = 0; i < numpictures; i++ )
		R_DrawPicture( &pictures[i], top, bottom, pixels );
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

	if( R_DrawView( numpictures ? R_PicturesOver : NULL ))
	{
		numpictures = 0;
		numscaled = 0;
		return;
	}
	if( !numpictures )
		return;

	for( int i = 0; i < numpictures; i++ )
		pixels += pictures[i].w * pictures[i].h;

	if( pixels > 20000 ) // (a HUD alone isn't worth waking the others)
	{
		numsolid = 0;
		for( int i = 0; i < numpictures; i++ )
		{
			picture_t *pic = &pictures[i];

			pic->key = R_PictureKey( pic );
			if( pic->kind != PIC_KEEP && !pic->transparent && pic->alpha == 255
				&& pic->rendermode != kRenderTransAdd && pic->rendermode != kRenderScreenFadeModulate )
				solid[numsolid++] = i;
		}
		keptstrips = R_KeptStrips();
		freshstrip = ( freshstrip + 1 ) % PIC_STRIPS;

		atomic_store( &nextstrip, 0 );
		R_RunJob( R_DrawPictureStrips, NULL );
	}
	else
	{
		for( int i = 0; i < numpictures; i++ )
			R_DrawPicture( &pictures[i], 0, vid.height, vid.buffer );
		R_PictureChanged();
	}
	numpictures = 0;
	numscaled = 0;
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

	// Light that is added is as strong as its alpha: said before or after the colour was
	// given (the menu's buttons do it in this order, and faded at once, not slowly)
	const float strength = vid.rendermode == kRenderTransAdd ? bound( 0.0f, vid.given[3], 1.0f ) : 1.0f;
	uint        rgb[3];

	for( int i = 0; i < 3; i++ )
		rgb[i] = bound( 0.0f, vid.given[i] * strength, 1.0f ) * 255.0f + 0.5f;

	memset( pic, 0, sizeof( *pic ));
	pic->kind = kind;
	pic->x = x;
	pic->y = y;
	pic->w = w;
	pic->h = h;
	pic->rendermode = vid.rendermode;
	pic->color = PIXEL_RGB( rgb[0], rgb[1], rgb[2] );
	pic->alpha = bound( 0.0f, vid.given[3], 1.0f ) * 255.0f + 0.5f;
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

	if( numpictures > MAX_PICTURES - 2 ) // (not between R_ScaledOnce and queueing it)
		R_FinishPictures();

	const pixel_t *made = NULL;
	uint64_t      from = 0;

	if( skip == 0 && !transparent )
		made = R_SmallPicture( pic, w, h, s1, t1, s2, t2 );
	if( skip == 0 && !made )
	{
		made = R_ScaledOnce( w, h, buffer + t1 * pic->width + s1, pic->width, s2 - s1, t2 - t1, transparent );
		if( made )
		{
			from = R_Mix((uintptr_t)( buffer + t1 * pic->width + s1 ), pic->width );
			from = R_Mix( from, (uint)( s2 - s1 ) | (uint64_t)(uint)( t2 - t1 ) << 32 ) | 1;
		}
	}

	picture_t *p = R_QueuePicture( PIC_PICTURE, x, y, w, height );

	if( made )
	{
		p->texels = made;
		p->made = from;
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
		if( transparent && p->fstep > 0 && R_TrimPicture( pic ))
		{
			p->trim = (const short (*)[2])pic->trim + t1;
			p->s1 = s1;
			p->sw = s2 - s1;
		}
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

	// (the hundredth: 13.0 / 40 * 40 may be a little less than 13)
	R_DrawStretchPicImplementation( x + vid.offset2d[0], y + vid.offset2d[1], w, h, width * s1 + 0.01f, height * t1 + 0.01f, width * s2 + 0.01f, height * t2 + 0.01f, pic );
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

	R_QueuePicture( PIC_FILL, x, y, w, h );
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
	for( int i = 0; i < 4; i++ )
		vid.given[i] = 1.0f;
	vid.is2d = enable;
	vid.alpha = 255;

	if( enable )
	{
		if( !R_ViewHeld( )) // (then it goes first anyway)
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
