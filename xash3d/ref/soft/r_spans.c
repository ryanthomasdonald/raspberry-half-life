/*
r_spans.c - Raspberry Half-Life: drawing the 3D view, on every core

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
Filling pixels is nine tenths of the work. So the main thread only works out what is
to be drawn, and queues it: surfaces whose texture has to be lit (R_QueueSurface),
the spans of the world and of brush models (R_QueueSpans), and the triangles of
everything else: models, sprites, beams, particles (R_QueueTriangle).

Once the world is queued, the helpers start on it (R_KickSpans), while the main
thread goes on with the rest, in a second queue. At the end of the view it lends a
hand with what is left of the first, and then all do the second (R_FlushSpans).

A queue's textures are lit first, one after another by whoever is free. Then the
screen is cut into horizontal strips, and the threads take one after another. Within
a strip everything is drawn in the order it was queued, and no strip touches
another's pixels: the picture is the same whatever the number of threads.

The textures must stay as they are until they are drawn from: whoever is about to
reuse one waits first (R_FinishSpans; GL_DeleteTexture and others flush it all). In
2D (the HUD, the menu) triangles are drawn at once, among the pictures.
*/

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <unistd.h>
#include "r_local.h"

#define MAX_THREADS  4
#define MAX_WORLD    16 // bands

CVAR_DEFINE_AUTO( sw_threads, "0", FCVAR_GLCONFIG, "how many threads draw the world (0: one per core, up to 4)" );

typedef struct
{
	const pixel_t *texture;
	int   width, height;
	float sdivzstepu, tdivzstepu, zistepu;
	float sdivzstepv, tdivzstepv, zistepv;
	float sdivzorigin, tdivzorigin, ziorigin;
	int   sadjust, tadjust, smax, tmax;
	const int *turb;  // liquids: where in the wave
	span_style_t style;
	byte  alpha;
	pixel_t color;
} spancmd_t;

typedef struct
{
	const pixel_t *skin;
	int  width, height;
	int  u[3], v[3];                  // corners, from the top
	int  s, t, light, zi;             // at u0, v0
	int  u0, v0;
	int  sstepx, tstepx, lstepx, zstepx;
	int  sstepy, tstepy, lstepy, zstepy;
	uint tint[3];
	byte alpha;
	triangle_style_t style;
} tricmd_t;

typedef struct
{
	surfjob_t  *jobs;
	int        numjobs, maxjobs;
	spancmd_t  *cmds;
	int        numcmds, maxcmds;
	tricmd_t   *tris;
	int        numtris, maxtris;
	spanitem_t *queue, *sorted;
	int        numqueued, maxqueued;

	// the world's spans, drawn first, are where r_scan.c left them
	const scanspans_t *world[MAX_WORLD];
	int        numworld, worldstrips; // bands, and the strips in each
	int        *worldcmds;            // surface -> cmd, or -1
	int        maxworldcmds;

	// each strip's part of the sorted ones
	int        first[MAX_STRIPS + 1];
	int        count[MAX_STRIPS];

	// the sky, set up by the flush
	const image_t *sky[SKYBOX_MAX_SIDES];

	atomic_int nextjob, jobsdone; // surface to light
	atomic_int next;              // strip to draw
	unsigned int batch;
} spanqueue_t;

static spanqueue_t queues[2];
static spanqueue_t *sq = &queues[0]; // being filled
static spanqueue_t *running;         // the other one, if the helpers are at it

// the world that is being queued (R_StartWorld)
static struct
{
	const scanspans_t *bands[MAX_WORLD];
	int      numbands, stripseach, numsurfs;
	qboolean open;
} world;

static void R_AttachWorld( spanqueue_t *q );

static struct
{
	pthread_mutex_t lock;
	pthread_cond_t  go, done;
	pthread_t       threads[MAX_THREADS - 1];
	int             helpers;  // running
	int             wanted;   // of them, for this job
	unsigned int    job;
	void            (*work)( void *arg );
	void            *arg;
	int             pending;
	qboolean        quit;
} pool = { .lock = PTHREAD_MUTEX_INITIALIZER, .go = PTHREAD_COND_INITIALIZER, .done = PTHREAD_COND_INITIALIZER };

/*
==============
R_SpanStyle

One line of one surface: its texture, and its depth. The perspective is right every
8 pixels, and straight between them
==============
*/
static inline __attribute__(( always_inline )) void R_SpanPixel( pixel_t *pdest, short *pz, int izi, pixel_t texel, const span_style_t style, uint alpha )
{
	const short z = izi >> 16;

	if( style == SPAN_SOLID || style == SPAN_FILTERED || style == SPAN_TURB ) // in front of everything: r_scan.c saw to it
		*pdest = texel;
	else if( *pz <= z && texel != TRANSPARENT_COLOR )
	{
		if( style == SPAN_ALPHA )
		{
			*pdest = texel;
			*pz = z;
		}
		else if( style == SPAN_ADD )
			*pdest = BLEND_ADD( texel, *pdest );
		else *pdest = BLEND_ALPHA( alpha, texel, *pdest );
	}
}

static const int filter[2][2][2] = { { { 16384, 0 }, { 49152, 32768 } }, { { 32768, 49152 }, { 0, 16384 } } };

static inline __attribute__(( always_inline )) void R_SpanStyle( const spancmd_t *c, const spanitem_t *span, const span_style_t style )
{
	pixel_t       *pdest = d_viewbuffer + r_screenwidth * span->v + span->u;
	short         *pz = d_pzbuffer + d_zwidth * span->v + span->u;
	const pixel_t *texture = c->texture;
	const int     width = c->width;
	const int     sadjust = c->sadjust, tadjust = c->tadjust, smax = c->smax, tmax = c->tmax;
	const float   sdivz8 = c->sdivzstepu * 8, tdivz8 = c->tdivzstepu * 8, zi8 = c->zistepu * 8;
	const float   du = (float)span->u, dv = (float)span->v;
	const uint    alpha = c->alpha;
	const qboolean turb = style == SPAN_TURB || style == SPAN_TURB_BLEND;
	const int     *wave = c->turb;
	const int     smask = width - 1, tmask = c->height - 1;
	int           count = span->count;

	float sdivz = c->sdivzorigin + dv * c->sdivzstepv + du * c->sdivzstepu;
	float tdivz = c->tdivzorigin + dv * c->tdivzstepv + du * c->tdivzstepu;
	float zi = c->ziorigin + dv * c->zistepv + du * c->zistepu;

	// depth: 1/z is linear along the line
	const int izistep = (int)( c->zistepu * 0x8000 * 0x10000 );
	uint      izi = (int)( zi * 0x8000 * 0x10000 );

	if( style == SPAN_SOLID || style == SPAN_FILTERED || style == SPAN_TURB )
	{
		for( int i = 0; i < count; i++ )
			pz[i] = (int)( izi + (uint)i * izistep ) >> 16;
	}

	float z = (float)0x10000 / zi; // prescale to 16.16 fixed-point
	int   s = (int)( sdivz * z ) + sadjust;
	int   t = (int)( tdivz * z ) + tadjust;

	s = bound( 0, s, smax );
	t = bound( 0, t, tmax );

	while( count > 0 )
	{
		const int n = Q_min( count, 8 );
		int       sstep = 0, tstep = 0;

		// (the last ones: up to the last pixel itself, so as not to step off the polygon)
		if( count > 8 )
		{
			sdivz += sdivz8;
			tdivz += tdivz8;
			zi += zi8;
		}
		else
		{
			const float last = (float)( n - 1 );

			sdivz += c->sdivzstepu * last;
			tdivz += c->tdivzstepu * last;
			zi += c->zistepu * last;
		}
		z = (float)0x10000 / zi;

		int snext = (int)( sdivz * z ) + sadjust;
		int tnext = (int)( tdivz * z ) + tadjust;

		// ( the 8: keeps round-off error from stepping off the edge of the texture)
		snext = snext > smax ? smax : snext < 8 ? 8 : snext;
		tnext = tnext > tmax ? tmax : tnext < 8 ? 8 : tnext;

		if( count > 8 )
		{
			sstep = ( snext - s ) >> 3;
			tstep = ( tnext - t ) >> 3;
		}
		else if( n > 1 )
		{
			sstep = ( snext - s ) / ( n - 1 );
			tstep = ( tnext - t ) / ( n - 1 );
		}

		// (sw_texfilt: which of the texels around it, by a pattern on the screen)
#define SPAN_FILTER( x, i, c ) Q_max((( x + filter[( span->u + span->count - count + i ) & 1][span->v & 1][c] ) >> 16 ) - 1, 0 )
#define SPAN_TEXEL( i ) ( style == SPAN_FILTERED ? texture[SPAN_FILTER( s, i, 0 ) + SPAN_FILTER( t, i, 1 ) * width] : turb ? \
	texture[((( s + wave[( t >> 16 ) & ( CYCLE - 1 )] ) >> 16 ) & smask ) + ((( t + wave[( s >> 16 ) & ( CYCLE - 1 )] ) >> 16 ) & tmask ) * width] \
	: texture[( s >> 16 ) + ( t >> 16 ) * width] )
#define SPAN_PIXEL( i ) R_SpanPixel( &pdest[i], &pz[i], izi, SPAN_TEXEL( i ), style, alpha ); s += sstep; t += tstep; izi += izistep

		if( n == 8 && count > 8 )
		{
			SPAN_PIXEL( 0 ); SPAN_PIXEL( 1 ); SPAN_PIXEL( 2 ); SPAN_PIXEL( 3 );
			SPAN_PIXEL( 4 ); SPAN_PIXEL( 5 ); SPAN_PIXEL( 6 ); SPAN_PIXEL( 7 );
		}
		else
		{
			for( int i = 0; i < n; i++ )
			{
				SPAN_PIXEL( i );
			}
		}
#undef SPAN_PIXEL
#undef SPAN_TEXEL
#undef SPAN_FILTER
		if( turb )
		{
			s = snext;
			t = tnext;
		}
		pdest += n;
		pz += n;
		count -= n;
	}
}

static void R_DrawFlatSpan( const spancmd_t *c, const spanitem_t *span )
{
	pixel_t   *pdest = d_viewbuffer + r_screenwidth * span->v + span->u;
	short     *pz = d_pzbuffer + d_zwidth * span->v + span->u;
	const int izistep = (int)( c->zistepu * 0x8000 * 0x10000 );
	uint      izi = (int)(( c->ziorigin + (float)span->v * c->zistepv + (float)span->u * c->zistepu ) * 0x8000 * 0x10000 );

	for( int i = 0; i < span->count; i++, izi += izistep )
	{
		pdest[i] = c->color;
		pz[i] = (int)izi >> 16;
	}
}

static void R_DrawSurfaceSpan( const spancmd_t *c, const spanitem_t *span )
{
	switch( c->style )
	{
	case SPAN_SOLID: R_SpanStyle( c, span, SPAN_SOLID ); break;
	case SPAN_FILTERED: R_SpanStyle( c, span, SPAN_FILTERED ); break;
	case SPAN_FLAT: R_DrawFlatSpan( c, span ); break;
	case SPAN_ALPHA: R_SpanStyle( c, span, SPAN_ALPHA ); break;
	case SPAN_BLEND: R_SpanStyle( c, span, SPAN_BLEND ); break;
	case SPAN_ADD: R_SpanStyle( c, span, SPAN_ADD ); break;
	case SPAN_TURB: R_SpanStyle( c, span, SPAN_TURB ); break;
	case SPAN_TURB_BLEND: R_SpanStyle( c, span, SPAN_TURB_BLEND ); break;
	case SPAN_SKY: break;
	}
}

static inline int R_CeilDiv( int a, int b ) // (b > 0)
{
	return a > 0 ? ( a - 1 ) / b + 1 : a / b;
}

/*
==============
R_TrianglePixels4

Four pixels of a triangle at once, for the processor's vector unit (NEON on the Pi,
SSE on a PC). To the bit what R_TriangleStyle does one by one. Lightning in your face
is a million of them a frame
==============
*/
typedef uint32_t uint4 __attribute__(( vector_size( 16 )));
typedef int32_t  int4 __attribute__(( vector_size( 16 )));
typedef uint8_t  byte16 __attribute__(( vector_size( 16 )));
typedef int16_t  short8 __attribute__(( vector_size( 16 )));
typedef uint64_t long2 __attribute__(( vector_size( 16 )));

static inline __attribute__(( always_inline )) uint4 R_Lit4( uint4 p, uint4 r, uint4 g, uint4 b )
{
	return ( p & PIXEL_OPAQUE )
		| ((( p >> 16 & 0xFF ) * r + 0x8000 ) & 0xFF0000 )
		| ((( p >> 8 & 0xFF ) * g + 0x8000 ) >> 8 & 0xFF00 )
		| ((( p & 0xFF ) * b + 0x8000 ) >> 16 );
}

static inline __attribute__(( always_inline )) uint4 R_Blend4( uint4 alpha, uint4 src, uint4 dst )
{
	const uint4 a = alpha + ( alpha >> 7 ), b = 256 - a;
	const uint4 rb = (( src & 0xFF00FF ) * a + ( dst & 0xFF00FF ) * b + 0x800080 ) >> 8;
	const uint4 g = (( src >> 8 & 0xFF ) * a + ( dst >> 8 & 0xFF ) * b + 0x80 ) & 0xFF00;

	return PIXEL_OPAQUE | ( rb & 0xFF00FF ) | g;
}

static inline __attribute__(( always_inline )) void R_TrianglePixels4( pixel_t *pdest, short *pz, uint4 texel, const uint4 light[3], uint4 zi, const tricmd_t *c, const triangle_style_t style )
{
	const short8 zero = { 0 };
	short8   depth = { 0 };
	uint64_t four; // depths
	uint4  was, now;
	int4   draw = ( texel >> 24 ) != 0;

	memcpy( &was, pdest, sizeof( was ));
	if( style != TRI_GLOW )
	{
		// each to the upper half of 32 bits, as zi has it
		// (as one number: put into a vector by way of memory, they stall a Pi 4)
		memcpy( &four, pz, sizeof( four ));
		depth = (short8)(long2){ four, 0 };
		draw &= (int4)( zi & 0xFFFF0000 ) >= (int4)__builtin_shuffle( zero, depth, (short8){ 0, 8, 1, 9, 2, 10, 3, 11 } );
	}

	if( style == TRI_ADDITIVE || style == TRI_GLOW || style == TRI_TEXTURE_ADDITIVE )
	{
		byte16 lit;

		if( style == TRI_TEXTURE_ADDITIVE )
		{
			const uint4 l = light[0] * (( texel >> 24 ) + 1 ) >> 8; // (of no colour yet)

			lit = (byte16)R_Lit4( texel, l * c->tint[0] >> 8, l * c->tint[1] >> 8, l * c->tint[2] >> 8 );
		}
		else lit = (byte16)R_Lit4( texel, light[0] >> 8, light[1] >> 8, light[2] >> 8 );

		// a channel that would overflow is full
		const byte16 sum = lit + (byte16)was;

		now = (uint4)( sum | (byte16)( sum < lit )) | PIXEL_OPAQUE;
	}
	else
	{
		now = style == TRI_ENTITY_BLENDED ? texel : R_Lit4( texel, light[0] >> 8, light[1] >> 8, light[2] >> 8 );

		if( style != TRI_FILL )
		{
			uint4 alpha = { c->alpha, c->alpha, c->alpha, c->alpha };

			if( style == TRI_TEXTURE_BLENDED ) // ( x / 255, right up to 65535)
				alpha = c->alpha == 255 ? texel >> 24 : (( alpha * ( texel >> 24 ) + 127 ) * 0x8081u ) >> 23;
			now = R_Blend4( alpha, now, was );
		}
	}

	now = ( now & (uint4)draw ) | ( was & ~(uint4)draw );
	memcpy( pdest, &now, sizeof( now ));

	if( style == TRI_FILL )
	{
		const short8 upper = { 1, 3, 5, 7, 1, 3, 5, 7 };
		const short8 z = __builtin_shuffle( (short8)zi, upper ), drawn = __builtin_shuffle( (short8)draw, upper );

		depth = ( z & drawn ) | ( depth & ~drawn );
		four = ((long2)depth )[0];
		memcpy( pz, &four, sizeof( four ));
	}
}

/*
==============
R_DrawTriangleLines

A triangle's lines from first to last (not included)
==============
*/
// where a triangle's side crosses each line, without dividing again: what is left over
// is carried from line to line
typedef struct
{
	int u, ustep;
	int rest, reststep, height; // -height < rest <= 0
} triside_t;

static inline void R_StartSide( triside_t *side, const tricmd_t *c, int a, int b, int v )
{
	const int height = c->v[b] - c->v[a], width = c->u[b] - c->u[a];

	side->height = Q_max( height, 1 );
	side->u = c->u[a] + R_CeilDiv(( v - c->v[a] ) * width, side->height );
	side->rest = ( v - c->v[a] ) * width - ( side->u - c->u[a] ) * side->height;
	side->ustep = R_CeilDiv( width, side->height );
	side->reststep = width - side->ustep * side->height;
}

static inline void R_NextLine( triside_t *side )
{
	side->u += side->ustep;
	side->rest += side->reststep;
	if( side->rest <= -side->height )
	{
		side->rest += side->height;
		side->u--;
	}
}

static inline __attribute__(( always_inline )) void R_TriangleStyle( const tricmd_t *c, int first, int last, const triangle_style_t style )
{
	const uint tintr = c->tint[0], tintg = c->tint[1], tintb = c->tint[2];
	const uint coloralpha = c->alpha;
	const int  smax = c->width << 16, tmax = c->height << 16;
	const int  width = c->width;

	first = Q_max( first, c->v[0] );
	last = Q_min( last, c->v[2] );
	if( first >= last )
		return;

	triside_t whole, half;

	R_StartSide( &whole, c, 0, 2, first );
	if( first < c->v[1] )
		R_StartSide( &half, c, 0, 1, first );
	else R_StartSide( &half, c, 1, 2, first );

	for( int v = first; v < last; v++, R_NextLine( &whole ), R_NextLine( &half ))
	{
		if( v == c->v[1] && v != first )
			R_StartSide( &half, c, 1, 2, v );

		// one side goes all the way down, the other has a corner. A pixel belongs to
		// the triangle whose sides are at or left of it, and right of it: triangles
		// that share a side share no pixel, and leave no gap
		int left = whole.u;
		int right = half.u;

		if( left > right )
		{
			const int swap = left;

			left = right;
			right = swap;
		}

		const int count = right - left;

		if( count <= 0 )
			continue;

		// (unsigned: far from the triangle these wrap around, in it they are right)
		const uint du = left - c->u0, dv = v - c->v0;
		int s = c->s + du * c->sstepx + dv * c->sstepy;
		int t = c->t + du * c->tstepx + dv * c->tstepy;
		int light = c->light + du * c->lstepx + dv * c->lstepy;
		uint zi = c->zi + du * c->zstepx + dv * c->zstepy;
		const int s2 = s + ( count - 1 ) * (uint)c->sstepx, t2 = t + ( count - 1 ) * (uint)c->tstepx;
		const int light2 = light + ( count - 1 ) * (uint)c->lstepx;

		// it is straight between them: only look at the ends
		const qboolean inside = (uint)s < (uint)smax && (uint)s2 < (uint)smax && (uint)t < (uint)tmax && (uint)t2 < (uint)tmax
			&& (uint)light <= LIGHT_FULL && (uint)light2 <= LIGHT_FULL;

		pixel_t *pdest = d_viewbuffer + v * r_screenwidth + left;
		short   *pz = d_pzbuffer + v * d_zwidth + left;

		int i = 0;

		// (up to three past its end are read, and written as they were. Not over the end of
		// the line: the next may be another thread's)
		if( inside && count >= 2 && left + (( count + 3 ) & ~3 ) <= r_screenwidth )
		{
			const uint sstep = c->sstepx, tstep = c->tstepx, lstep = c->lstepx, zstep = c->zstepx;
			const pixel_t *skin = c->skin;
			const uint4 along = { 0, 1, 2, 3 };
			uint4 zi4 = zi + zstep * along, light4[3], lightstep[3];

			for( int j = 0; j < 3; j++ )
			{
				const uint tint = style == TRI_TEXTURE_ADDITIVE ? 1 : c->tint[j];

				light4[j] = light * tint + lstep * tint * along;
				lightstep[j] = lstep * tint * 4 + (uint4){ 0 };
			}

			for( ; i + 2 <= count; i += 4, light4[0] += lightstep[0], light4[1] += lightstep[1], light4[2] += lightstep[2], zi4 += zstep * 4 )
			{
				uint4 texel = { 0 }; // (nothing there: not drawn)

				if( likely( i + 4 <= count ))
				{
					for( int j = 0; j < 4; j++, s += sstep, t += tstep )
						texel[j] = skin[( s >> 16 ) + ( t >> 16 ) * width];
				}
				else
				{
					for( int j = 0; j < count - i; j++, s += sstep, t += tstep )
						texel[j] = skin[( s >> 16 ) + ( t >> 16 ) * width];
				}
				R_TrianglePixels4( &pdest[i], &pz[i], texel, light4, zi4, c, style );
			}
			light += i * lstep;
			zi += i * zstep;
		}

		for( ; i < count; i++, s += c->sstepx, t += c->tstepx, light += c->lstepx, zi += c->zstepx )
		{
			const short z = (int)zi >> 16;

			if( style != TRI_GLOW && z < pz[i] )
				continue;

			int ss = s, tt = t;
			uint l = light;

			if( unlikely( !inside ))
			{
				ss = bound( 0, s, smax - 1 );
				tt = bound( 0, t, tmax - 1 );
				l = bound( 0, light, LIGHT_FULL );
			}

			const pixel_t texel = c->skin[( ss >> 16 ) + ( tt >> 16 ) * width];

			if( !PIXEL_A( texel ))
				continue;

			if( style == TRI_FILL )
			{
				pdest[i] = PIXEL_LIT( texel, l * tintr >> 8, l * tintg >> 8, l * tintb >> 8 );
				pz[i] = z;
			}
			else if( style == TRI_ADDITIVE || style == TRI_GLOW || style == TRI_TEXTURE_ADDITIVE )
			{
				if( !( texel & 0xFFFFFF )) // black adds nothing
					continue;

				const uint a = style == TRI_TEXTURE_ADDITIVE ? l * ( PIXEL_A( texel ) + 1 ) >> 8 : l;

				pdest[i] = BLEND_ADD( PIXEL_LIT( texel, a * tintr >> 8, a * tintg >> 8, a * tintb >> 8 ), pdest[i] );
			}
			else
			{
				const pixel_t src = style == TRI_ENTITY_BLENDED ? texel : PIXEL_LIT( texel, l * tintr >> 8, l * tintg >> 8, l * tintb >> 8 );
				uint alpha = coloralpha;

				if( style == TRI_TEXTURE_BLENDED )
					alpha = alpha == 255 ? PIXEL_A( texel ) : ( alpha * PIXEL_A( texel ) + 127 ) / 255;
				pdest[i] = BLEND_ALPHA( alpha, src, pdest[i] );
			}
		}
	}
}

static void R_DrawTriangleLines( const tricmd_t *c, int first, int last )
{
	switch( c->style )
	{
	case TRI_FILL: R_TriangleStyle( c, first, last, TRI_FILL ); break;
	case TRI_BLENDED: R_TriangleStyle( c, first, last, TRI_BLENDED ); break;
	case TRI_TEXTURE_BLENDED: R_TriangleStyle( c, first, last, TRI_TEXTURE_BLENDED ); break;
	case TRI_ADDITIVE: R_TriangleStyle( c, first, last, TRI_ADDITIVE ); break;
	case TRI_TEXTURE_ADDITIVE: R_TriangleStyle( c, first, last, TRI_TEXTURE_ADDITIVE ); break;
	case TRI_GLOW: R_TriangleStyle( c, first, last, TRI_GLOW ); break;
	case TRI_ENTITY_BLENDED: R_TriangleStyle( c, first, last, TRI_ENTITY_BLENDED ); break;
	}
}

/*
==============
R_DrawSkySpan

One line of sky: each pixel shows the point of the sky box its view ray hits. The
rays along a line are evenly spaced, so as long as they hit the same side of the box,
what they hit can be worked out every 16 pixels, and is straight between them
==============
*/
static inline qboolean R_SkyPoint( const vec3_t dir, int axis, const image_t *tex, int *s, int *t )
{
	float fs, ft;

	if( !R_SkyboxProject( dir, axis, &fs, &ft ))
		return false;

	fs = ( fs + 1.0f ) * 0.5f * tex->width;
	ft = ( 1.0f - ( ft + 1.0f ) * 0.5f ) * tex->height; // the rows are top-down
	*s = bound( 0.0f, fs, tex->width - 0.01f ) * 65536.0f;
	*t = bound( 0.0f, ft, tex->height - 0.01f ) * 65536.0f;
	return true;
}

static void R_DrawSkySpan( const spanqueue_t *q, const spanitem_t *span )
{
	pixel_t *pdest = d_viewbuffer + r_screenwidth * span->v + span->u;
	short   *pz = d_pzbuffer + d_zwidth * span->v + span->u;
	int     count = span->count;
	vec3_t  dir, step, end;

	// sample at pixel centers, not corners
	const float dy = ( ycenter - ( span->v + 0.5f )) * yscaleinv;
	const float dx = (( span->u + 0.5f ) - xcenter ) * xscaleinv;

	VectorCopy( RI.base_vpn, dir );
	VectorMA( dir, dx, RI.base_vright, dir );
	VectorMA( dir, dy, RI.base_vup, dir );
	VectorScale( RI.base_vright, xscaleinv, step );

	// farther than everything (as D_BackgroundSurf: -0.9)
	const short far = (int)( -0.9f * 0x8000 * 0x10000 ) >> 16;

	for( int i = 0; i < count; i++ )
		pz[i] = far;

	while( count > 0 )
	{
		const int n = Q_min( count, 16 );
		const int axis = R_SkyboxAxisFromDir( dir );
		const image_t *tex = q->sky[axis];
		int s, t, s2, t2;

		VectorMA( dir, (float)n, step, end );

		if( R_SkyboxAxisFromDir( end ) == axis && R_SkyPoint( dir, axis, tex, &s, &t ) && R_SkyPoint( end, axis, tex, &s2, &t2 ))
		{
			const int sstep = ( s2 - s ) / n, tstep = ( t2 - t ) / n;
			const pixel_t *texels = tex->pixels[0];
			const int width = tex->width;

			for( int i = 0; i < n; i++, s += sstep, t += tstep )
				pdest[i] = texels[( s >> 16 ) + ( t >> 16 ) * width];
		}
		else // across an edge of the box
		{
			vec3_t ray;

			VectorCopy( dir, ray );
			for( int i = 0; i < n; i++ )
			{
				const int side = R_SkyboxAxisFromDir( ray );

				tex = q->sky[side];
				pdest[i] = R_SkyPoint( ray, side, tex, &s, &t ) ? tex->pixels[0][( s >> 16 ) + ( t >> 16 ) * tex->width] : 0;
				VectorAdd( ray, step, ray );
			}
		}

		VectorCopy( end, dir );
		pdest += n;
		count -= n;
	}
}

// a queue's work, until there is no more
static void R_DrawStrips( void *arg )
{
	spanqueue_t *q = arg;
	const int numstrips = ( vid.height + ( 1 << STRIP_SHIFT ) - 1 ) >> STRIP_SHIFT;
	int job, strip;

	while(( job = atomic_fetch_add( &q->nextjob, 1 )) < q->numjobs )
	{
		R_BuildSurface( &q->jobs[job] );
		atomic_fetch_add( &q->jobsdone, 1 );
	}
	while( atomic_load( &q->jobsdone ) < q->numjobs ) // (the others' last ones: some microseconds)
		sched_yield();

	while(( strip = atomic_fetch_add( &q->next, 1 )) < numstrips )
	{
		const spanitem_t *end;
		const int n = q->numworld ? ( strip - ( q->world[0]->first >> STRIP_SHIFT )) / q->worldstrips : 0;

		if( n >= 0 && n < q->numworld )
		{
			const scanspans_t *w = q->world[n];

			end = &w->items[w->strips[strip + 1]];
			for( const spanitem_t *r = &w->items[w->strips[strip]]; r < end; r++ )
			{
				const int cmd = q->worldcmds[r->cmd];

				if( cmd < 0 )
					continue;
				if( q->cmds[cmd].style == SPAN_SKY )
					R_DrawSkySpan( q, r );
				else R_DrawSurfaceSpan( &q->cmds[cmd], r );
			}
		}

		end = &q->sorted[q->first[strip + 1]];
		for( const spanitem_t *r = &q->sorted[q->first[strip]]; r < end; r++ )
		{
			if( r->count < 0 )
				R_DrawTriangleLines( &q->tris[r->cmd], strip << STRIP_SHIFT, ( strip + 1 ) << STRIP_SHIFT );
			else if( q->cmds[r->cmd].style == SPAN_SKY )
				R_DrawSkySpan( q, r );
			else R_DrawSurfaceSpan( &q->cmds[r->cmd], r );
		}
	}
}

static void *R_SpanThread( void *arg )
{
	const int me = (int)(intptr_t)arg;
	unsigned int seen = 0;

	pthread_mutex_lock( &pool.lock );
	while( 1 )
	{
		while( !pool.quit && ( pool.job == seen || me >= pool.wanted ))
		{
			seen = pool.job;
			pthread_cond_wait( &pool.go, &pool.lock );
		}
		if( pool.quit )
			break;
		seen = pool.job;
		void (*work)( void *arg ) = pool.work;
		void *workarg = pool.arg;
		pthread_mutex_unlock( &pool.lock );

		work( workarg );

		pthread_mutex_lock( &pool.lock );
		if( --pool.pending == 0 )
			pthread_cond_signal( &pool.done );
	}
	pthread_mutex_unlock( &pool.lock );
	return NULL;
}

static int R_SpanHelpers( void )
{
	int n = sw_threads.value;

	if( n <= 0 )
	{
		static int cores;

		if( !cores )
			cores = sysconf( _SC_NPROCESSORS_ONLN );
		n = cores;
	}

	return bound( 1, n, MAX_THREADS ) - 1;
}

void R_ShutdownSpans( void )
{
	pthread_mutex_lock( &pool.lock );
	pool.quit = true;
	pthread_cond_broadcast( &pool.go );
	pthread_mutex_unlock( &pool.lock );

	for( int i = 0; i < pool.helpers; i++ )
		pthread_join( pool.threads[i], NULL );

	pool.helpers = 0;
	pool.quit = false;
	for( int i = 0; i < 2; i++ )
	{
		free( queues[i].jobs );
		free( queues[i].cmds );
		free( queues[i].tris );
		free( queues[i].sorted );
		free( queues[i].queue );
		free( queues[i].worldcmds );
	}
	memset( queues, 0, sizeof( queues ));
	running = NULL;
}

unsigned int r_spanbatch = 1; // the number of the queue being filled
EXPORT double r_drawing_seconds; // the main thread's in here, for the engine's account (slow_rpi.c)

static void R_EmptyQueue( spanqueue_t *q )
{
	q->numqueued = q->numcmds = q->numtris = q->numjobs = q->numworld = 0;
	memset( q->count, 0, sizeof( q->count ));
}

// everybody to work (but this thread)
static void R_WakeHelpers( void (*work)( void *arg ), void *arg )
{
	const int helpers = R_SpanHelpers();

	pthread_mutex_lock( &pool.lock );
	while( pool.helpers < helpers )
	{
		if( pthread_create( &pool.threads[pool.helpers], NULL, R_SpanThread, (void *)(intptr_t)pool.helpers ))
			break;
		pool.helpers++;
	}
	pool.wanted = pool.pending = Q_min( helpers, pool.helpers );
	pool.work = work;
	pool.arg = arg;
	pool.job++;
	if( pool.wanted )
		pthread_cond_broadcast( &pool.go );
	pthread_mutex_unlock( &pool.lock );
}

static void R_WaitHelpers( void )
{
	pthread_mutex_lock( &pool.lock );
	while( pool.pending > 0 )
		pthread_cond_wait( &pool.done, &pool.lock );
	pthread_mutex_unlock( &pool.lock );
}

// the helpers start on the queue being filled, and the other one is filled from now on
static void R_StartSpans( void )
{
	spanqueue_t *q = sq;

	// sort by strip, each strip's in the order they came
	int at[MAX_STRIPS], total = 0;

	for( int i = 0; i < MAX_STRIPS; i++ )
	{
		at[i] = q->first[i] = total;
		total += q->count[i];
	}
	q->first[MAX_STRIPS] = total;

	for( int i = 0; i < q->numqueued; i++ )
		q->sorted[at[q->queue[i].strip]++] = q->queue[i];

	for( int i = 0; i < SKYBOX_MAX_SIDES; i++ )
		q->sky[i] = tr.skyboxTextures[r_skyTexOrder[i]] ? R_GetTexture( tr.skyboxTextures[r_skyTexOrder[i]] ) : NULL;

	atomic_store( &q->next, 0 );
	atomic_store( &q->nextjob, 0 );
	atomic_store( &q->jobsdone, 0 );
	q->batch = r_spanbatch++;

	R_WakeHelpers( R_DrawStrips, q );

	running = q;
	sq = &queues[q == &queues[0]];
	R_EmptyQueue( sq );
	if( world.open )
		R_AttachWorld( sq );
}

// help with it until it is done
static void R_EndSpans( void )
{
	if( !running )
		return;

	R_DrawStrips( running );
	R_WaitHelpers();

	R_EmptyQueue( running );
	running = NULL;
}

// something else, by everybody at once: they share it out among themselves
void R_RunJob( void (*job)( void *arg ), void *arg )
{
	R_EndSpans();
	R_WakeHelpers( job, arg );
	job( arg );
	R_WaitHelpers();
}

/*
==============
R_KickSpans

What is queued so far can be started on, if there is anyone to
==============
*/
void R_KickSpans( void )
{
	if( R_SpanHelpers() == 0 || ( !sq->numqueued && !sq->numjobs && !sq->numworld ))
		return;

	const double started = gEngfuncs.pfnTime();

	R_EndSpans();
	R_StartSpans();
	r_drawing_seconds += gEngfuncs.pfnTime() - started;
}

/*
==============
R_FlushSpans

Draw everything queued
==============
*/
void R_FlushSpans( void )
{
	if( !running && !sq->numqueued && !sq->numjobs && !sq->numworld )
		return;

	const double started = gEngfuncs.pfnTime();

	R_EndSpans();
	if( sq->numqueued || sq->numjobs || sq->numworld )
	{
		R_StartSpans();
		R_EndSpans();
	}
	r_drawing_seconds += gEngfuncs.pfnTime() - started;
}

// wait until nothing of this number is left to draw
void R_FinishSpans( unsigned int batch )
{
	if( batch == r_spanbatch )
		R_FlushSpans();
	else if( running && batch == running->batch )
	{
		const double started = gEngfuncs.pfnTime();

		R_EndSpans();
		r_drawing_seconds += gEngfuncs.pfnTime() - started;
	}
}

// forget what is queued: an error got in the way of drawing it
void R_DiscardSpans( void )
{
	world.open = false;
	R_EndSpans();
	if( sq->numjobs ) // surfaces marked as lit, but they aren't
		D_FlushCaches();
	R_EmptyQueue( sq );
}

static void *R_Grow( void *p, int *max, int least, size_t size )
{
	const int n = *max ? *max * 2 : least;

	if( !( p = realloc( p, n * size )))
		gEngfuncs.Host_Error( "%s: out of memory\n", __func__ );
	*max = n;
	return p;
}

surfjob_t *R_QueueSurface( void )
{
	if( sq->numjobs == sq->maxjobs )
		sq->jobs = R_Grow( sq->jobs, &sq->maxjobs, 512, sizeof( *sq->jobs ));
	return &sq->jobs[sq->numjobs++];
}

void R_QueueItem( int cmd, int u, int v, int count, int strip )
{
	if( sq->numqueued == sq->maxqueued )
	{
		int max = sq->maxqueued;

		sq->sorted = R_Grow( sq->sorted, &max, 32768, sizeof( *sq->sorted ));
		sq->queue = R_Grow( sq->queue, &sq->maxqueued, 32768, sizeof( *sq->queue ));
	}

	sq->queue[sq->numqueued++] = (spanitem_t){ .cmd = cmd, .u = u, .v = v, .count = count, .strip = strip };
	sq->count[strip]++;
}

// what a surface's spans are drawn with: the texture (cacheblock) and the gradients
// now set up. Its number is for R_QueueItem, or for R_QueueWorld's surfaces
int R_QueueSpans( span_style_t style, int alpha, int height, pixel_t color )
{
	if( sq->numcmds == sq->maxcmds )
		sq->cmds = R_Grow( sq->cmds, &sq->maxcmds, 2048, sizeof( *sq->cmds ));

	const int n = sq->numcmds++;
	spancmd_t *c = &sq->cmds[n];

	c->style = style;
	c->color = color;
	if( style != SPAN_SKY )
	{
		c->alpha = alpha;
		c->texture = cacheblock;
		c->width = cachewidth;
		c->height = height;
		c->turb = sintable + ((int)( gp_cl->time * SPEED ) & ( CYCLE - 1 ));
		c->sdivzstepu = d_sdivzstepu;
		c->tdivzstepu = d_tdivzstepu;
		c->zistepu = d_zistepu;
		c->sdivzstepv = d_sdivzstepv;
		c->tdivzstepv = d_tdivzstepv;
		c->zistepv = d_zistepv;
		c->sdivzorigin = d_sdivzorigin;
		c->tdivzorigin = d_tdivzorigin;
		c->ziorigin = d_ziorigin;
		c->sadjust = sadjust;
		c->tadjust = tadjust;
		c->smax = bbextents;
		c->tmax = bbextentt;
	}
	return n;
}

/*
==============
R_StartWorld

The world, scanned: its spans are drawn from where they are, by the number of their
surface. What each surface is drawn with comes after (R_SetWorldSurface), and that may
need the queue drawn first, when it changes something others were queued with (a
conveyor belt, a surface that two entities share). Then those that are known by then
are drawn, and the next queue goes on with the rest
==============
*/
static void R_AttachWorld( spanqueue_t *q )
{
	while( q->maxworldcmds < world.numsurfs )
		q->worldcmds = R_Grow( q->worldcmds, &q->maxworldcmds, 2048, sizeof( *q->worldcmds ));
	for( int i = 0; i < world.numsurfs; i++ )
		q->worldcmds[i] = -1;

	q->numworld = world.numbands;
	q->worldstrips = world.stripseach;
	memcpy( q->world, world.bands, sizeof( q->world ));
}

void R_StartWorld( scanspans_t *const *out, int numbands, int stripseach, int numsurfs )
{
	world.numbands = Q_min( numbands, MAX_WORLD );
	world.stripseach = stripseach;
	world.numsurfs = numsurfs;
	for( int i = 0; i < world.numbands; i++ )
		world.bands[i] = out[i];
	world.open = true;
	R_AttachWorld( sq );
}

void R_SetWorldSurface( int num, int cmd )
{
	sq->worldcmds[num] = cmd;
}

void R_EndWorld( void )
{
	world.open = false;
}


/*
==============
R_QueueTriangle

A triangle on the screen, corners in whole pixels, inside the view. The texture and
the style are GL_Bind's, the tint and the alpha the last _TriColor4f's
==============
*/
triangle_style_t r_tristyle;

void R_QueueTriangle( const finalvert_t *a, const finalvert_t *b, const finalvert_t *c )
{
	const int denom = ( a->u - c->u ) * ( a->v - b->v ) - ( a->u - b->u ) * ( a->v - c->v );

	if( denom >= 0 || !r_affinetridesc.pskin ) // its back, or nothing
		return;

	tricmd_t now, *t = &now;

	if( !vid.is2d )
	{
		if( sq->numtris == sq->maxtris )
			sq->tris = R_Grow( sq->tris, &sq->maxtris, 4096, sizeof( *sq->tris ));
		t = &sq->tris[sq->numtris];
	}

	// from the top
	const finalvert_t *p[3] = { a, b, c };

#define SORT( i, j ) if( p[i]->v > p[j]->v ) { const finalvert_t *swap = p[i]; p[i] = p[j]; p[j] = swap; }
	SORT( 0, 1 );
	SORT( 1, 2 );
	SORT( 0, 1 );
#undef SORT
	for( int i = 0; i < 3; i++ )
	{
		t->u[i] = p[i]->u;
		t->v[i] = p[i]->v;
	}

	// what changes from one pixel to the next, and from one line to the next
	const double inv = 1.0 / denom;
	const double u02 = a->u - c->u, v02 = a->v - c->v, u12 = b->u - c->u, v12 = b->v - c->v;

#define STEPS( field, x, y ) \
	{ \
		const double d0 = (double)a->field - c->field, d1 = (double)b->field - c->field; \
		t->x = (int)(int64_t)(( d1 * v02 - d0 * v12 ) * inv ); \
		t->y = (int)(int64_t)(( d0 * u12 - d1 * u02 ) * inv ); \
	}
	STEPS( s, sstepx, sstepy );
	STEPS( t, tstepx, tstepy );
	STEPS( l, lstepx, lstepy );
	STEPS( zi, zstepx, zstepy );
#undef STEPS
	t->u0 = p[0]->u;
	t->v0 = p[0]->v;
	t->s = p[0]->s;
	t->t = p[0]->t;
	t->light = p[0]->l;
	t->zi = p[0]->zi;

	t->skin = r_affinetridesc.pskin;
	t->width = r_affinetridesc.skinwidth;
	t->height = r_affinetridesc.skinheight;
	t->style = r_tristyle;
	for( int i = 0; i < 3; i++ )
		t->tint[i] = vid.tint[i];
	if( t->style == TRI_ENTITY_BLENDED )
		t->alpha = bound( 0.0f, tr.blend, 1.0f ) * 255.0f;
	else t->alpha = t->style == TRI_BLENDED || vid.is2d ? vid.alpha : 255;

	if( vid.is2d )
	{
		R_DrawTriangleLines( t, 0, vid.height );
		return;
	}

	const int first = Q_max( t->v[0], 0 ), last = Q_min( t->v[2], vid.height ) - 1;

	for( int strip = first >> STRIP_SHIFT; strip <= last >> STRIP_SHIFT && first <= last; strip++ )
		R_QueueItem( sq->numtris, 0, 0, -1, strip );
	sq->numtris++;
}
