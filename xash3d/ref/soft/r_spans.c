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
#if defined( __linux__ ) && defined( __aarch64__ )
#include <linux/perf_event.h>
#include <sys/syscall.h>
#endif
#include <unistd.h>
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif
#include "r_local.h"
#include "r_vector.h"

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
	spancmd_t  sky[SKYBOX_MAX_SIDES];
	vec3_t     skyorigin, skystepu, skystepv; // the view ray of the pixel 0, 0, and to the next ones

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

	// for R_WorldDepth
	qboolean lean;
	struct { float ziorigin, zistepu, zistepv; enum { DEPTH_NONE, DEPTH_PLANE, DEPTH_SKY } kind; } *depths; // of the surfaces
	int      maxdepths;
	struct { short from, to; } known[MAX_STRIPS]; // in each strip, the columns whose depth is there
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

One line of one surface: its texture, and for the see-through ones its depth (the
others': R_SpanDepth). The perspective is right every 8 pixels, and straight between
them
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

// skip: the first pixels, which don't need it
static void R_PlaneDepth( float ziorigin, float zistepu, float zistepv, const spanitem_t *span, int skip, int count )
{
	short       *pz = d_pzbuffer + d_zwidth * span->v + span->u + skip;
	const float zi = ziorigin + (float)span->v * zistepv + (float)span->u * zistepu;
	const int   izistep = (int)( zistepu * 0x8000 * 0x10000 );
	const uint  izi = (int)( zi * 0x8000 * 0x10000 ) + (uint)skip * izistep;
	int         i = 0;

	// eight at a time: the upper half of each
	if( count >= 8 )
	{
		const uint4 step4 = (uint4){ 0 } + (uint)izistep * 4, step8 = step4 + step4;
		uint4       lo = { izi, izi + (uint)izistep, izi + 2 * (uint)izistep, izi + 3 * (uint)izistep }, hi = lo + step4;

		for( ; i <= count - 8; i += 8, lo += step8, hi += step8 )
		{
			const short8 depth = __builtin_shuffle((short8)lo, (short8)hi, (short8){ 1, 3, 5, 7, 9, 11, 13, 15 } );

			memcpy( &pz[i], &depth, sizeof( depth ));
		}
	}
	for( ; i < count; i++ )
		pz[i] = (int)( izi + (uint)i * izistep ) >> 16;
}

static void R_SpanDepth( const spancmd_t *c, const spanitem_t *span )
{
	R_PlaneDepth( c->ziorigin, c->zistepu, c->zistepv, span, 0, span->count );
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
	int           count = span->count;

	float sdivz = c->sdivzorigin + dv * c->sdivzstepv + du * c->sdivzstepu;
	float tdivz = c->tdivzorigin + dv * c->tdivzstepv + du * c->tdivzstepu;
	float zi = c->ziorigin + dv * c->zistepv + du * c->zistepu;

	// depth: 1/z is linear along the line
	const int izistep = (int)( c->zistepu * 0x8000 * 0x10000 );
	uint      izi = (int)( zi * 0x8000 * 0x10000 );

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
#define SPAN_TEXEL( i ) ( style == SPAN_FILTERED ? texture[SPAN_FILTER( s, i, 0 ) + SPAN_FILTER( t, i, 1 ) * width] \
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
		pdest += n;
		pz += n;
		count -= n;
	}
}

#ifdef __ARM_NEON
// the texels' places, in pairs: x0 has those of the first two pixels
#define SPAN_PLACES( ststep ) \
	const int32x4_t s0 = vmlaq_lane_s32( vdupq_lane_s32( st, 0 ), iota, ststep, 0 ); \
	const int32x4_t t0 = vmlaq_lane_s32( vdupq_lane_s32( st, 1 ), iota, ststep, 1 ); \
	const int32x2_t ststep4 = vshl_n_s32( ststep, 2 ); \
	const int32x4_t s1 = vaddq_s32( s0, vdupq_lane_s32( ststep4, 0 )); \
	const int32x4_t t1 = vaddq_s32( t0, vdupq_lane_s32( ststep4, 1 )); \
	const uint16x8_t si = vuzp2q_u16( vreinterpretq_u16_s32( s0 ), vreinterpretq_u16_s32( s1 )); \
	const uint16x8_t ti = vuzp2q_u16( vreinterpretq_u16_s32( t0 ), vreinterpretq_u16_s32( t1 )); \
	const uint64x2_t lo = vreinterpretq_u64_u32( vmlal_u16( vmovl_u16( vget_low_u16( si )), vget_low_u16( ti ), width )); \
	const uint64x2_t hi = vreinterpretq_u64_u32( vmlal_u16( vmovl_u16( vget_high_u16( si )), vget_high_u16( ti ), width ))
#define SPAN_PAIR( i, x ) pdest[i] = texture[(uint32_t)( x )]; pdest[i + 1] = texture[( x ) >> 32]

// the last pixels, 8 at most
static inline __attribute__(( always_inline )) void R_SolidEnd( const spancmd_t *c, pixel_t *pdest, int count, int32x2_t st, float32x2_t stdivz, float zi )
{
	// a / d as C does it: a * inverse[d][0] >> inverse[d][1], and one more if a < 0
	static const int inverse[8][2] = { { 0, 0 }, { 1, 0 }, { 1, -1 }, { 1431655766, -32 }, { 1, -2 },
		{ 1717986919, -33 }, { 1431655766, -33 }, { 1227133514, -33 } };
	static const int32x4_t iota = { 0, 1, 2, 3 };
	const pixel_t     *texture = c->texture;
	const uint16x4_t  width = vdup_n_u16( c->width );
	const int32x2_t   adjust = { c->sadjust, c->tadjust }, most = { c->smax, c->tmax }, least = vdup_n_s32( 8 );
	const float32x2_t step = { c->sdivzstepu, c->tdivzstepu };

	// the last ones: up to the last pixel itself, so as not to step off the polygon
	const float last = (float)( count - 1 );
	stdivz = vadd_f32( stdivz, vmul_n_f32( step, last ));
	zi += c->zistepu * last;

	int32x2_t next = vadd_s32( vcvt_s32_f32( vmul_n_f32( stdivz, (float)0x10000 / zi )), adjust );
	next = vmax_s32( vmin_s32( next, most ), least );

	const int32x2_t way = vsub_s32( next, st );
	const int32x2_t ststep = vsub_s32( vmovn_s64( vshlq_s64( vmull_n_s32( way, inverse[count - 1][0] ),
		vdupq_n_s64( inverse[count - 1][1] ))), vshr_n_s32( way, 31 ));
	SPAN_PLACES( ststep );

	uint64_t x = vgetq_lane_u64( lo, 0 );
	if( count >= 4 )
	{
		SPAN_PAIR( 0, x );
		x = vgetq_lane_u64( lo, 1 );
		SPAN_PAIR( 2, x );
		x = vgetq_lane_u64( hi, 0 );
		pdest += 4;
		count -= 4;
		if( count >= 2 )
		{
			SPAN_PAIR( 0, x );
			x = vgetq_lane_u64( hi, 1 );
			pdest += 2;
			count -= 2;
		}
	}
	else if( count >= 2 )
	{
		SPAN_PAIR( 0, x );
		x = vgetq_lane_u64( lo, 1 );
		pdest += 2;
		count -= 2;
	}
	if( count == 2 )
	{
		SPAN_PAIR( 0, x );
	}
	else if( count == 1 )
		pdest[0] = texture[(uint32_t)x];
}

/*
==============
R_SolidSpan

R_SpanStyle( SPAN_SOLID ) for the Pi, the same to the bit: it works out where the
texels are for eight pixels at once. Most of the drawing is this: walls and sky
==============
*/
static void R_SolidSpan( const spancmd_t *c, const spanitem_t *span )
{
	static const int32x4_t iota = { 0, 1, 2, 3 };
	pixel_t           *pdest = d_viewbuffer + r_screenwidth * span->v + span->u;
	const pixel_t     *texture = c->texture;
	const uint16x4_t  width = vdup_n_u16( c->width );
	const int32x2_t   adjust = { c->sadjust, c->tadjust }, most = { c->smax, c->tmax }, least = vdup_n_s32( 8 );
	const float32x2_t step = { c->sdivzstepu, c->tdivzstepu }, step8 = vmul_n_f32( step, 8 );
	const float       zi8 = c->zistepu * 8, du = (float)span->u, dv = (float)span->v;
	int               count = span->count;

	float32x2_t stdivz = { c->sdivzorigin + dv * c->sdivzstepv + du * c->sdivzstepu,
		c->tdivzorigin + dv * c->tdivzstepv + du * c->tdivzstepu };
	float       zi = c->ziorigin + dv * c->zistepv + du * c->zistepu;

	int32x2_t st = vadd_s32( vcvt_s32_f32( vmul_n_f32( stdivz, (float)0x10000 / zi )), adjust );
	st = vmax_s32( vmin_s32( st, most ), vdup_n_s32( 0 ));

	for( ; count > 8; count -= 8, pdest += 8 )
	{
		stdivz = vadd_f32( stdivz, step8 );
		zi += zi8;

		int32x2_t next = vadd_s32( vcvt_s32_f32( vmul_n_f32( stdivz, (float)0x10000 / zi )), adjust );
		next = vmax_s32( vmin_s32( next, most ), least );

		const int32x2_t ststep = vshr_n_s32( vsub_s32( next, st ), 3 );
		SPAN_PLACES( ststep );
		st = vadd_s32( st, vshl_n_s32( ststep, 3 ));

		const uint64_t x0 = vgetq_lane_u64( lo, 0 ), x1 = vgetq_lane_u64( lo, 1 );
		const uint64_t x2 = vgetq_lane_u64( hi, 0 ), x3 = vgetq_lane_u64( hi, 1 );

		// (all are read first: the compiler can write them in pairs, then)
		const pixel_t p0 = texture[(uint32_t)x0], p1 = texture[x0 >> 32], p2 = texture[(uint32_t)x1], p3 = texture[x1 >> 32];
		const pixel_t p4 = texture[(uint32_t)x2], p5 = texture[x2 >> 32], p6 = texture[(uint32_t)x3], p7 = texture[x3 >> 32];
		pdest[0] = p0; pdest[1] = p1; pdest[2] = p2; pdest[3] = p3;
		pdest[4] = p4; pdest[5] = p5; pdest[6] = p6; pdest[7] = p7;
	}

	R_SolidEnd( c, pdest, count, st, stdivz, zi );
}

#undef SPAN_PAIR
#undef SPAN_PLACES
#else
static void R_SolidSpan( const spancmd_t *c, const spanitem_t *span )
{
	R_SpanStyle( c, span, SPAN_SOLID );
}
#endif

/*
==============
R_Texels8

Eight pixels of a texture, evenly spaced. The masks: for one that repeats (or -1)
==============
*/
static inline __attribute__(( always_inline )) void R_Texels8( uint4 texel[2], const pixel_t *skin, int width, uint s, uint t, uint sstep, uint tstep, int smask, int tmask )
{
#ifdef __ARM_NEON
	static const uint32x4_t along = { 0, 1, 2, 3 };
	const uint32x4_t s0 = vmlaq_n_u32( vdupq_n_u32( s ), along, sstep ), s1 = vaddq_u32( s0, vdupq_n_u32( sstep * 4 ));
	const uint32x4_t t0 = vmlaq_n_u32( vdupq_n_u32( t ), along, tstep ), t1 = vaddq_u32( t0, vdupq_n_u32( tstep * 4 ));
	uint16x8_t si = vuzp2q_u16( vreinterpretq_u16_u32( s0 ), vreinterpretq_u16_u32( s1 ));
	uint16x8_t ti = vuzp2q_u16( vreinterpretq_u16_u32( t0 ), vreinterpretq_u16_u32( t1 ));

	if( smask != -1 )
	{
		si = vandq_u16( si, vdupq_n_u16( smask ));
		ti = vandq_u16( ti, vdupq_n_u16( tmask ));
	}
	const uint16x4_t w = vdup_n_u16( width );
	const uint64x2_t lo = vreinterpretq_u64_u32( vmlal_u16( vmovl_u16( vget_low_u16( si )), vget_low_u16( ti ), w ));
	const uint64x2_t hi = vreinterpretq_u64_u32( vmlal_u16( vmovl_u16( vget_high_u16( si )), vget_high_u16( ti ), w ));
	const uint64_t x[4] = { vgetq_lane_u64( lo, 0 ), vgetq_lane_u64( lo, 1 ), vgetq_lane_u64( hi, 0 ), vgetq_lane_u64( hi, 1 ) };

#define TEXELS2( i ) ( skin[(uint32_t)x[i]] | (uint64_t)skin[x[i] >> 32] << 32 )
	texel[0] = (uint4)(long2){ TEXELS2( 0 ), TEXELS2( 1 ) };
	texel[1] = (uint4)(long2){ TEXELS2( 2 ), TEXELS2( 3 ) };
#undef TEXELS2
#else
	for( int j = 0; j < 8; j++, s += sstep, t += tstep )
		texel[j >> 2][j & 3] = skin[( s >> 16 & smask ) + ( t >> 16 & tmask ) * width];
#endif
}

/*
==============
R_WaterStyle

R_SpanStyle for liquids. Each pixel looks into the texture where the waves have moved it:
that is worked out every 8 pixels too, and is straight between them. The waves are long:
only in the distance, where 8 pixels are a good part of one, it is every pixel's own
==============
*/
#define WAVE_FAR ( 16 << 16 ) // texels in 8 pixels: an eighth of a wave

static inline __attribute__(( always_inline )) void R_WaterStyle( const spancmd_t *c, const spanitem_t *span, const qboolean blend )
{
	pixel_t       *pdest = d_viewbuffer + r_screenwidth * span->v + span->u;
	const short   *pz = d_pzbuffer + d_zwidth * span->v + span->u;
	const pixel_t *texture = c->texture;
	const int     width = c->width, smask = width - 1, tmask = c->height - 1;
	const int     *wave = c->turb;
	const float   du = (float)span->u, dv = (float)span->v;
	const uint    izistep = (int)( c->zistepu * 0x8000 * 0x10000 );
	int           count = span->count;

	float sdivz = c->sdivzorigin + dv * c->sdivzstepv + du * c->sdivzstepu;
	float tdivz = c->tdivzorigin + dv * c->tdivzstepv + du * c->tdivzstepu;
	float zi = c->ziorigin + dv * c->zistepv + du * c->zistepu;
	uint  izi = (int)( zi * 0x8000 * 0x10000 );
	float z = (float)0x10000 / zi;
	int   s = (int)( sdivz * z ) + c->sadjust, t = (int)( tdivz * z ) + c->tadjust;

	s = bound( 0, s, c->smax );
	t = bound( 0, t, c->tmax );

#define WAVE_S( s, t ) (( s ) + wave[( t ) >> 16 & ( CYCLE - 1 )] )
#define WAVE_T( s, t ) (( t ) + wave[( s ) >> 16 & ( CYCLE - 1 )] )
	int ws = WAVE_S( s, t ), wt = WAVE_T( s, t );

	for( ; count > 0; count -= 8, pdest += 8, pz += 8, izi += izistep * 8 )
	{
		const int   n = Q_min( count, 8 );
		const float ahead = count > 8 ? 8.0f : (float)( n - 1 ); // (the last ones: to the last itself)

		sdivz += c->sdivzstepu * ahead;
		tdivz += c->tdivzstepu * ahead;
		zi += c->zistepu * ahead;
		z = (float)0x10000 / zi;

		int snext = (int)( sdivz * z ) + c->sadjust, tnext = (int)( tdivz * z ) + c->tadjust;

		snext = snext > c->smax ? c->smax : snext < 8 ? 8 : snext;
		tnext = tnext > c->tmax ? c->tmax : tnext < 8 ? 8 : tnext;

		const int      ws2 = WAVE_S( snext, tnext ), wt2 = WAVE_T( snext, tnext );
		const qboolean far = abs( snext - s ) > WAVE_FAR || abs( tnext - t ) > WAVE_FAR;
		uint4          texel[2] = { 0 };

		if( count > 8 && !far )
			R_Texels8( texel, texture, width, ws, wt, ( ws2 - ws ) >> 3, ( wt2 - wt ) >> 3, smask, tmask );
		else
		{
			const int parts = count > 8 ? 8 : Q_max( n - 1, 1 );
			const int sstep = far ? ( snext - s ) / parts : ( ws2 - ws ) / parts, tstep = far ? ( tnext - t ) / parts : ( wt2 - wt ) / parts;
			pixel_t   some[8] = { 0 };

			for( int i = 0; i < n; i++ )
			{
				const int si = far ? WAVE_S( s + i * sstep, t + i * tstep ) : ws + i * sstep;
				const int ti = far ? WAVE_T( s + i * sstep, t + i * tstep ) : wt + i * tstep;

				some[i] = texture[( si >> 16 & smask ) + ( ti >> 16 & tmask ) * width];
			}
			memcpy( texel, some, sizeof( some ));
		}
		s = snext;
		t = tnext;
		ws = ws2;
		wt = wt2;

		if( n < 8 )
		{
			for( int i = 0; i < n; i++ )
				R_SpanPixel( &pdest[i], (short *)&pz[i], izi + i * izistep, texel[i >> 2][i & 3], blend ? SPAN_TURB_BLEND : SPAN_TURB, c->alpha );
			return;
		}

		if( blend )
		{
			const uint4  z0 = { izi, izi + izistep, izi + 2 * izistep, izi + 3 * izistep }, z1 = z0 + 4 * izistep;
			const uint4  alpha = (uint4){ 0 } + c->alpha;
			short8       there;
			uint4        was[2];

			memcpy( &there, pz, sizeof( there ));
			memcpy( was, pdest, sizeof( was ));

			const short8 seen = (short8)( __builtin_shuffle((short8)z0, (short8)z1, (short8){ 1, 3, 5, 7, 9, 11, 13, 15 } ) >= there );
			const uint4  seen0 = (uint4)__builtin_shuffle( seen, (short8){ 0, 0, 1, 1, 2, 2, 3, 3 } ) & (uint4)( texel[0] != TRANSPARENT_COLOR );
			const uint4  seen1 = (uint4)__builtin_shuffle( seen, (short8){ 4, 4, 5, 5, 6, 6, 7, 7 } ) & (uint4)( texel[1] != TRANSPARENT_COLOR );

			texel[0] = ( R_Blend4( alpha, texel[0], was[0] ) & seen0 ) | ( was[0] & ~seen0 );
			texel[1] = ( R_Blend4( alpha, texel[1], was[1] ) & seen1 ) | ( was[1] & ~seen1 );
		}
		memcpy( pdest, texel, sizeof( texel ));
	}
#undef WAVE_S
#undef WAVE_T
}

static void R_DrawFlatSpan( const spancmd_t *c, const spanitem_t *span )
{
	pixel_t *pdest = d_viewbuffer + r_screenwidth * span->v + span->u;

	for( int i = 0; i < span->count; i++ )
		pdest[i] = c->color;
}

// depth: for what is drawn over it. Not for the world: see R_WorldDepth
static void R_DrawSurfaceSpan( const spancmd_t *c, const spanitem_t *span, qboolean depth )
{
	if( depth && ( c->style == SPAN_SOLID || c->style == SPAN_FILTERED || c->style == SPAN_TURB || c->style == SPAN_FLAT ))
		R_SpanDepth( c, span );

	switch( c->style )
	{
	case SPAN_SOLID:
		R_SolidSpan( c, span );
		break;
	case SPAN_FILTERED: R_SpanStyle( c, span, SPAN_FILTERED ); break;
	case SPAN_FLAT: R_DrawFlatSpan( c, span ); break;
	case SPAN_ALPHA: R_SpanStyle( c, span, SPAN_ALPHA ); break;
	case SPAN_BLEND: R_SpanStyle( c, span, SPAN_BLEND ); break;
	case SPAN_ADD: R_SpanStyle( c, span, SPAN_ADD ); break;
	case SPAN_TURB: R_WaterStyle( c, span, false ); break;
	case SPAN_TURB_BLEND: R_WaterStyle( c, span, true ); break;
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
R_FetchRow

The texels of a line of pixels, evenly spaced, before anything is done with them. In one
go with the light and the blending, eight pixels are a chain of a hundred instructions
that each wait for the one before, and a Pi 4 looks 128 ahead: it can't begin with the
next eight. Written out, there are none beyond the end: those up to a multiple of 8 are 0
==============
*/
#define FETCH_PIXELS 64 // at a time

static void R_FetchRow( pixel_t *out, const pixel_t *skin, int width, uint s, uint t, uint sstep, uint tstep, int count )
{
#ifdef __ARM_NEON
	static const uint32x4_t along = { 0, 1, 2, 3 };
	const uint32x4_t s4 = vdupq_n_u32( sstep * 4 ), t4 = vdupq_n_u32( tstep * 4 ), s8 = vaddq_u32( s4, s4 ), t8 = vaddq_u32( t4, t4 );
	const uint16x4_t w = vdup_n_u16( width );
	uint32x4_t s0 = vmlaq_n_u32( vdupq_n_u32( s ), along, sstep ), t0 = vmlaq_n_u32( vdupq_n_u32( t ), along, tstep );
	uint32x4_t s1 = vaddq_u32( s0, s4 ), t1 = vaddq_u32( t0, t4 );

	s += sstep * ( count & ~7 );
	t += tstep * ( count & ~7 );
	for( ; count >= 8; count -= 8, out += 8 )
	{
		const uint64x2_t lo = vreinterpretq_u64_u32( vmlal_u16( vshrq_n_u32( s0, 16 ), vshrn_n_u32( t0, 16 ), w ));
		const uint64x2_t hi = vreinterpretq_u64_u32( vmlal_u16( vshrq_n_u32( s1, 16 ), vshrn_n_u32( t1, 16 ), w ));
		const uint64_t x0 = vgetq_lane_u64( lo, 0 ), x1 = vgetq_lane_u64( lo, 1 ), x2 = vgetq_lane_u64( hi, 0 ), x3 = vgetq_lane_u64( hi, 1 );
		const pixel_t p0 = skin[(uint32_t)x0], p1 = skin[x0 >> 32], p2 = skin[(uint32_t)x1], p3 = skin[x1 >> 32];
		const pixel_t p4 = skin[(uint32_t)x2], p5 = skin[x2 >> 32], p6 = skin[(uint32_t)x3], p7 = skin[x3 >> 32];

		out[0] = p0; out[1] = p1; out[2] = p2; out[3] = p3;
		out[4] = p4; out[5] = p5; out[6] = p6; out[7] = p7;
		s0 = vaddq_u32( s0, s8 );
		s1 = vaddq_u32( s1, s8 );
		t0 = vaddq_u32( t0, t8 );
		t1 = vaddq_u32( t1, t8 );
	}
#endif
	if( count <= 0 )
		return;
	for( int i = 0; i < ( ( count + 7 ) & ~7 ); i++, s += sstep, t += tstep )
		out[i] = i < count ? skin[( s >> 16 ) + ( t >> 16 ) * width] : 0;
}

// each byte times light + 1, / 256, rounded. The light twice, for two pixels
static inline __attribute__(( always_inline )) byte16 R_Shine4( uint4 p, uint64_t light )
{
#ifdef __ARM_NEON
	const uint8x16_t b = (uint8x16_t)p;
	const uint8x8_t  l = vcreate_u8( light );
	const uint16x8_t lo = vaddw_u8( vmull_u8( vget_low_u8( b ), l ), vget_low_u8( b ));
	const uint16x8_t hi = vaddw_u8( vmull_u8( vget_high_u8( b ), l ), vget_high_u8( b ));

	return (byte16)vrshrn_high_n_u16( vrshrn_n_u16( lo, 8 ), hi, 8 );
#else
	const byte16  zero = { 0 }, l = (byte16)(long2){ light, light }, low = { 0, 16, 1, 17, 2, 18, 3, 19, 4, 20, 5, 21, 6, 22, 7, 23 };
	const ushort8 l16 = (ushort8)__builtin_shuffle( l, zero, low );
	const ushort8 lo = (ushort8)__builtin_shuffle( (byte16)p, zero, low ), hi = (ushort8)__builtin_shuffle( (byte16)p, zero, low + 8 );

	return __builtin_shuffle( (byte16)( lo * l16 + lo + 0x80 ), (byte16)( hi * l16 + hi + 0x80 ),
		(byte16){ 1, 3, 5, 7, 9, 11, 13, 15, 17, 19, 21, 23, 25, 27, 29, 31 } );
#endif
}

/*
==============
R_ShineRow

R_GlowRow below, to the bit, from texels that are there already
==============
*/
static inline __attribute__(( always_inline )) void R_ShineRow( pixel_t *pdest, const short *pz, const pixel_t *texels, int count, uint zi, uint zstep, pixel_t on, uint64_t lights, const qboolean bright, const qboolean depth )
{
#ifdef __ARM_NEON
	static const uint32x4_t along = { 0, 1, 2, 3 };
	const uint8x16_t some = vreinterpretq_u8_u32( vdupq_n_u32( on ));
	const uint8x8_t  l = vcreate_u8( lights );
	const uint8x16_t l2 = vcombine_u8( l, l );
	const uint32x4_t z8 = vdupq_n_u32( zstep * 8 );
	uint32x4_t z0 = vmlaq_n_u32( vdupq_n_u32( zi ), along, zstep ), z1 = vaddq_u32( z0, vdupq_n_u32( zstep * 4 ));

	for( ; count > 0; count -= 8, pdest += 8, pz += 8, texels += 8 )
	{
		uint8x16_t a = vandq_u8( vld1q_u8( (const uint8_t *)texels ), some ), b = vandq_u8( vld1q_u8( (const uint8_t *)( texels + 4 )), some );

		if( depth )
		{
			const int16x8_t z = vreinterpretq_s16_u16( vshrn_high_n_u32( vshrn_n_u32( z0, 16 ), z1, 16 ));
			const int16x8_t seen = vreinterpretq_s16_u16( vcgeq_s16( z, vld1q_s16( pz )));

			a = vandq_u8( a, vreinterpretq_u8_s32( vmovl_s16( vget_low_s16( seen ))));
			b = vandq_u8( b, vreinterpretq_u8_s32( vmovl_high_s16( seen )));
			z0 = vaddq_u32( z0, z8 );
			z1 = vaddq_u32( z1, z8 );
		}
		if( !bright )
		{
			const uint16x8_t a0 = vaddw_u8( vmull_u8( vget_low_u8( a ), l ), vget_low_u8( a )), a1 = vaddw_high_u8( vmull_high_u8( a, l2 ), a );
			const uint16x8_t b0 = vaddw_u8( vmull_u8( vget_low_u8( b ), l ), vget_low_u8( b )), b1 = vaddw_high_u8( vmull_high_u8( b, l2 ), b );

			a = vrshrn_high_n_u16( vrshrn_n_u16( a0, 8 ), a1, 8 );
			b = vrshrn_high_n_u16( vrshrn_n_u16( b0, 8 ), b1, 8 );
		}
		vst1q_u8( (uint8_t *)pdest, vqaddq_u8( vld1q_u8( (const uint8_t *)pdest ), a ));
		vst1q_u8( (uint8_t *)( pdest + 4 ), vqaddq_u8( vld1q_u8( (const uint8_t *)( pdest + 4 )), b ));
	}
#else
	for( ; count > 0; count -= 4, pdest += 4, pz += 4, texels += 4, zi += zstep * 4 )
	{
		uint4 p, was;

		memcpy( &p, texels, sizeof( p ));
		memcpy( &was, pdest, sizeof( was ));
		p &= on;
		for( int i = 0; i < 4 && depth; i++ )
		{
			if( (int)( zi + i * zstep ) >> 16 < pz[i] )
				p[i] = 0;
		}

		const byte16 add = bright ? (byte16)p : R_Shine4( p, lights ), sum = add + (byte16)was;

		was = (uint4)( sum | (byte16)( sum < add ));
		memcpy( pdest, &was, sizeof( was ));
	}
#endif
}

/*
==============
R_GlowRow

A line of a triangle that adds its light to what is there, as bright at one end as at
the other: lightning, sparks, glows. On arriving on Xen that is three and a half
screens of pixels a frame, so there are eight of them at once. The light has 8 bits
here, not 16

Up to seven pixels past its end are read, and written as they were
==============
*/
static inline __attribute__(( always_inline )) void R_GlowRow( const tricmd_t *c, pixel_t *pdest, const short *pz, int count, uint s, uint t, uint light, uint zi, const qboolean depth, const qboolean apart )
{
	const uint4  along = { 0, 1, 2, 3 };
	const uint   sstep = c->sstepx, tstep = c->tstepx, zstep = c->zstepx;
	uint4        z0 = zi + zstep * along, z1 = z0 + zstep * 4;
	pixel_t      lit = 0, on = 0;

	// a channel times its light, 0 to 256, is that times the light less one, and once more
	for( int j = 0; j < 3; j++ )
	{
		const uint l = (( light * c->tint[j] >> 8 ) + 0x80 ) >> 8;

		if( l )
		{
			lit |= ( l - 1 ) << ( 16 - 8 * j );
			on |= 0xFFu << ( 16 - 8 * j );
		}
	}
	if( !on )
		return;

	const uint64_t lights = (uint64_t)lit << 32 | lit;

	if( apart )
	{
		const qboolean bright = ( lit & on ) == ( on & 0xFFFFFF );
		pixel_t texels[FETCH_PIXELS];

		for( int n; count > 0; count -= n, pdest += n, pz += n, s += sstep * n, t += tstep * n, zi += zstep * n )
		{
			n = Q_min( count, FETCH_PIXELS );
			R_FetchRow( texels, c->skin, c->width, s, t, sstep, tstep, n );
			if( bright )
				R_ShineRow( pdest, pz, texels, n, zi, zstep, on, lights, true, depth );
			else R_ShineRow( pdest, pz, texels, n, zi, zstep, on, lights, false, depth );
		}
		return;
	}

	for( ; count > 0; count -= 8, pdest += 8, pz += 8, s += sstep * 8, t += tstep * 8, z0 += zstep * 8, z1 += zstep * 8 )
	{
		uint4  texel[2];
		short8 seen = { 0 };

		if( count < 8 ) // (the texture ends where the line does)
		{
			pixel_t some[8] = { 0 };
			uint ss = s, tt = t;

			for( int j = 0; j < count; j++, ss += sstep, tt += tstep )
				some[j] = c->skin[( ss >> 16 ) + ( tt >> 16 ) * c->width];
			memcpy( texel, some, sizeof( some ));
		}
		else R_Texels8( texel, c->skin, c->width, s, t, sstep, tstep, -1, -1 );

		if( depth )
		{
			short8 there;

			memcpy( &there, pz, sizeof( there ));
			seen = (short8)( __builtin_shuffle((short8)z0, (short8)z1, (short8){ 1, 3, 5, 7, 9, 11, 13, 15 } ) >= there );
		}

		for( int j = 0; j < 2; j++ )
		{
			uint4 p = texel[j] & (uint4)(( texel[j] >> 24 ) != 0 ) & on, was;

			if( depth )
				p &= (uint4)( j ? __builtin_shuffle( seen, (short8){ 4, 4, 5, 5, 6, 6, 7, 7 } ) : __builtin_shuffle( seen, (short8){ 0, 0, 1, 1, 2, 2, 3, 3 } ));

			const byte16 add = R_Shine4( p, lights );

			memcpy( &was, &pdest[j * 4], sizeof( was ));

			const byte16 sum = add + (byte16)was; // full if it went over

			was = (uint4)( sum | (byte16)( sum < add ));
			memcpy( &pdest[j * 4], &was, sizeof( was ));
		}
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

static inline __attribute__(( always_inline )) void R_TriangleStyle( const tricmd_t *c, int first, int last, qboolean apart, const triangle_style_t style )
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

		if(( style == TRI_ADDITIVE || style == TRI_GLOW ) && inside && !c->lstepx && count >= 4 && left + (( count + 7 ) & ~7 ) <= r_screenwidth )
		{
			R_GlowRow( c, pdest, pz, count, s, t, light, zi, style != TRI_GLOW, apart );
			continue;
		}

		// (up to three past its end are read, and written as they were. Not over the end of
		// the line: the next may be another thread's)
		if( inside && count >= 2 && left + (( count + 3 ) & ~3 ) <= r_screenwidth )
		{
			const uint sstep = c->sstepx, tstep = c->tstepx, lstep = c->lstepx, zstep = c->zstepx;
			const pixel_t *skin = c->skin;
			const uint4 along = { 0, 1, 2, 3 };
			uint4 zi4 = zi + zstep * along, light4[3], lightstep[3];
			pixel_t texels[FETCH_PIXELS];

			for( int j = 0; j < 3; j++ )
			{
				const uint tint = style == TRI_TEXTURE_ADDITIVE ? 1 : c->tint[j];

				light4[j] = light * tint + lstep * tint * along;
				lightstep[j] = lstep * tint * 4 + (uint4){ 0 };
			}

			for( ; i + 2 <= count; i += 4, light4[0] += lightstep[0], light4[1] += lightstep[1], light4[2] += lightstep[2], zi4 += zstep * 4 )
			{
				uint4 texel = { 0 }; // (nothing there: not drawn)

				if( apart )
				{
					if( !( i % FETCH_PIXELS ))
						R_FetchRow( texels, skin, width, s + i * sstep, t + i * tstep, sstep, tstep, Q_min( count - i, FETCH_PIXELS ));
					memcpy( &texel, &texels[i % FETCH_PIXELS], sizeof( texel ));
				}
				else if( likely( i + 4 <= count ))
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
			if( apart )
			{
				s += Q_min( i, count ) * sstep;
				t += Q_min( i, count ) * tstep;
			}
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

static void R_DrawTriangleLines( const tricmd_t *c, int first, int last, qboolean apart )
{
	switch( c->style )
	{
	case TRI_FILL: R_TriangleStyle( c, first, last, apart, TRI_FILL ); break;
	case TRI_BLENDED: R_TriangleStyle( c, first, last, apart, TRI_BLENDED ); break;
	case TRI_TEXTURE_BLENDED: R_TriangleStyle( c, first, last, apart, TRI_TEXTURE_BLENDED ); break;
	case TRI_ADDITIVE: R_TriangleStyle( c, first, last, apart, TRI_ADDITIVE ); break;
	case TRI_TEXTURE_ADDITIVE: R_TriangleStyle( c, first, last, apart, TRI_TEXTURE_ADDITIVE ); break;
	case TRI_GLOW: R_TriangleStyle( c, first, last, apart, TRI_GLOW ); break;
	case TRI_ENTITY_BLENDED: R_TriangleStyle( c, first, last, apart, TRI_ENTITY_BLENDED ); break;
	}
}

/*
==============
R_SetupSky

The sky is a box around the eyes. Seen from inside, each of its sides is a textured
wall like any other, so this works out where on the screen its texture goes
==============
*/
static float R_SkyComponent( const vec3_t v, int j ) // of vec_to_st
{
	return j < 0 ? -v[-j - 1] : v[j - 1];
}

static void R_SetupSky( spanqueue_t *q )
{
	vec3_t origin, stepu, stepv;

	// the view rays: sampled at the pixels' centers, not corners
	VectorScale( RI.base_vright, xscaleinv, stepu );
	VectorScale( RI.base_vup, -yscaleinv, stepv );
	VectorMA( RI.base_vpn, 0.5f - xcenter, stepu, origin );
	VectorMA( origin, 0.5f - ycenter, stepv, origin );
	VectorCopy( origin, q->skyorigin );
	VectorCopy( stepu, q->skystepu );
	VectorCopy( stepv, q->skystepv );

	for( int i = 0; i < SKYBOX_MAX_SIDES; i++ )
	{
		const int tex = tr.skyboxTextures[r_skyTexOrder[i]];
		spancmd_t *c = &q->sky[i];

		memset( c, 0, sizeof( *c ));
		if( !tex )
			continue;

		const image_t *image = R_GetTexture( tex );
		const float w = image->width * 0.5f, h = image->height * 0.5f;
		const int *st = vec_to_st[i];

		c->style = SPAN_SKY;
		c->texture = image->pixels[0];
		c->width = image->width;
		c->height = image->height;
		c->smax = ( c->width << 16 ) - 1;
		c->tmax = ( c->height << 16 ) - 1;

		// how far along the side's own axis: 1/z. The texture is -1 to 1, its rows are top-down
#define SKY_AXIS( to, ray ) \
		c->zi##to = R_SkyComponent( ray, st[2] ); \
		c->sdivz##to = ( c->zi##to + R_SkyComponent( ray, st[0] )) * w; \
		c->tdivz##to = ( c->zi##to - R_SkyComponent( ray, st[1] )) * h
		SKY_AXIS( origin, origin );
		SKY_AXIS( stepu, stepu );
		SKY_AXIS( stepv, stepv );
#undef SKY_AXIS
	}
}

/*
==============
R_DrawSkySpan

One line of sky. It is cut where it goes over an edge of the box: a line enters and
leaves each side once at most, so if both ends are on one side, all of it is
==============
*/
static inline int R_SkySide( const spanqueue_t *q, const vec3_t line, int u )
{
	vec3_t ray;

	VectorMA( line, (float)u, q->skystepu, ray );
	return R_SkyboxAxisFromDir( ray );
}

static void R_SkyDepth( const spanitem_t *span, int skip, int count )
{
	short       *pz = d_pzbuffer + d_zwidth * span->v + span->u + skip;
	const short far = (int)( -0.9f * 0x8000 * 0x10000 ) >> 16; // farther than everything (as D_BackgroundSurf)

	for( int i = 0; i < count; i++ )
		pz[i] = far;
}

static void R_DrawSkySpan( const spanqueue_t *q, const spanitem_t *span )
{
	const int   count = span->count;
	spanitem_t  part = *span;
	vec3_t      line;

	VectorMA( q->skyorigin, (float)span->v, q->skystepv, line );
	for( int left = count; left > 0; left -= part.count, part.u += part.count )
	{
		const int side = R_SkySide( q, line, part.u );

		part.count = left;
		if( R_SkySide( q, line, part.u + left - 1 ) != side )
		{
			int in = 0, out = left - 1;

			while( out - in > 1 )
			{
				const int mid = ( in + out ) >> 1;

				if( R_SkySide( q, line, part.u + mid ) == side )
					in = mid;
				else out = mid;
			}
			part.count = out;
		}
		if( q->sky[side].texture )
			R_SolidSpan( &q->sky[side], &part );
	}
}

/*
==============
What is best on a Pi a PC can't say: it is being measured. Even and odd frames draw in two
ways, and slow-frames.txt has what a pixel took of each: time, and by the processor's own
counters instructions, and the 64 bytes it fetched from memory or wrote back at a time.
Without that log: the new way
==============
*/
enum { TRY_WALLS, TRY_BEAMS, TRY_TRIANGLES, TRY_COUNT };
enum { TRY_NANOSECONDS, TRY_PIXELS, TRY_CYCLES, TRY_INSTRUCTIONS, TRY_FETCHED, TRY_WRITTEN, TRY_VALUES };

EXPORT struct { _Atomic uint64_t sum[TRY_COUNT][2][TRY_VALUES], on; } r_tryout; // (slow_rpi.c)

typedef struct { double time; uint64_t counted[4]; } trystart_t;

static int R_TryoutWay( void )
{
	return r_tryout.on ? tr.realframecount & 1 : 1;
}

// this thread's counters: cycles, instructions, L2 refills, L2 write-backs
static void R_ReadCounters( uint64_t counted[4] )
{
	memset( counted, 0, sizeof( uint64_t[4] ));
#if defined( __linux__ ) && defined( __aarch64__ )
	static __thread int counters; // 0: not opened yet, -1: there are none

	if( !counters )
	{
		static const struct { uint type; uint64_t config; } events[4] = {
			{ PERF_TYPE_HARDWARE, PERF_COUNT_HW_CPU_CYCLES }, { PERF_TYPE_HARDWARE, PERF_COUNT_HW_INSTRUCTIONS },
			{ PERF_TYPE_RAW, 0x17 }, { PERF_TYPE_RAW, 0x18 } };

		counters = -1;
		for( int i = 0; i < 4; i++ )
		{
			struct perf_event_attr attr = { .size = sizeof( attr ), .type = events[i].type, .config = events[i].config,
				.read_format = PERF_FORMAT_GROUP, .exclude_kernel = 1, .exclude_hv = 1 };
			const int fd = syscall( SYS_perf_event_open, &attr, 0, -1, counters, PERF_FLAG_FD_CLOEXEC );

			if( fd < 0 )
			{
				if( i == 0 )
					return;
				break;
			}
			if( i == 0 )
				counters = fd;
		}
	}
	if( counters > 0 )
	{
		uint64_t got[5] = { 0 };

		if( read( counters, got, sizeof( got )) > (ssize_t)sizeof( got[0] ))
			memcpy( counted, &got[1], sizeof( uint64_t[4] ));
	}
#endif
}

static trystart_t R_StartTryout( void )
{
	trystart_t start = { 0 };

	if( r_tryout.on )
	{
		R_ReadCounters( start.counted );
		start.time = gEngfuncs.pfnTime();
	}
	return start;
}

static void R_EndTryout( int what, int way, const trystart_t *start, uint64_t pixels )
{
	uint64_t now[4];

	if( !r_tryout.on )
		return;

	const double time = gEngfuncs.pfnTime();

	R_ReadCounters( now );
	atomic_fetch_add( &r_tryout.sum[what][way][TRY_NANOSECONDS], (uint64_t)(( time - start->time ) * 1e9 ));
	atomic_fetch_add( &r_tryout.sum[what][way][TRY_PIXELS], pixels );
	for( int i = 0; i < 4; i++ )
		atomic_fetch_add( &r_tryout.sum[what][way][TRY_CYCLES + i], now[i] - start->counted[i] );
}

/*
==============
R_ClaimLine

All of this line is about to be drawn. The processor would fetch each 64 bytes of it from
memory first, to put four or eight of them in: this tells it that nothing of what is there
is wanted. (It zeroes them, in the cache.) A quarter of all that a frame of walls moves
==============
*/
static void R_ClaimLine( pixel_t *line, int count )
{
#ifdef __aarch64__
	static int size; // -1: not here

	if( !size )
	{
		uint64_t id;

		__asm__( "mrs %0, dczid_el0" : "=r"( id ));
		size = ( id & 0x1F ) == 4 ? 64 : -1;
	}
	if( size < 0 )
		return;

	const uintptr_t end = (uintptr_t)( line + count ) & ~(uintptr_t)63;

	for( uintptr_t at = ((uintptr_t)line + 63 ) & ~(uintptr_t)63; at < end; at += 64 )
		__asm__ volatile( "dc zva, %0" : : "r"( at ) : "memory" );
#endif
}

/*
==============
R_WorldDepth

How far away the world is, where that is about to be asked: behind models, sprites, glass
and beams. For a whole screen of walls it is two megabytes a frame, that most of the time
nobody looks at
==============
*/
static void R_WorldDepthPart( int strip, int from, int to )
{
	const int band = world.numbands ? ( strip - ( world.bands[0]->first >> STRIP_SHIFT )) / world.stripseach : -1;

	if( from >= to || band < 0 || band >= world.numbands )
		return;

	const scanspans_t *w = world.bands[band];

	for( const spanitem_t *r = &w->items[w->strips[strip]], *end = &w->items[w->strips[strip + 1]]; r < end; r++ )
	{
		const int left = Q_max( from, r->u ), right = Q_min( to, r->u + r->count );

		if( left >= right || r->cmd >= world.numsurfs )
			continue;
		if( world.depths[r->cmd].kind == DEPTH_PLANE )
			R_PlaneDepth( world.depths[r->cmd].ziorigin, world.depths[r->cmd].zistepu, world.depths[r->cmd].zistepv, r, left - r->u, right - left );
		else if( world.depths[r->cmd].kind == DEPTH_SKY )
			R_SkyDepth( r, left - r->u, right - left );
	}
}

static void R_WorldDepth( const spanqueue_t *q, int strip )
{
	int from = vid.width, to = 0;

	for( int i = q->first[strip]; i < q->first[strip + 1]; i++ )
	{
		const spanitem_t *r = &q->sorted[i];

		if( r->count >= 0 )
		{
			from = Q_min( from, r->u );
			to = Q_max( to, r->u + r->count );
			continue;
		}

		const tricmd_t *c = &q->tris[r->cmd];

		if( c->style == TRI_GLOW )
			continue;
		from = Q_min( from, Q_min( c->u[0], Q_min( c->u[1], c->u[2] )));
		to = Q_max( to, Q_max( c->u[0], Q_max( c->u[1], c->u[2] )));
	}

	// (whole cache lines. Up to seven pixels past the end of a line are read)
	from = Q_max( from, 0 ) & ~31;
	to = Q_min(( to + 8 + 31 ) & ~31, vid.width );
	if( from >= to )
		return;

	// what there is already may have models in it
	if( world.known[strip].from >= world.known[strip].to )
	{
		R_WorldDepthPart( strip, from, to );
		world.known[strip].from = from;
		world.known[strip].to = to;
		return;
	}
	R_WorldDepthPart( strip, from, world.known[strip].from );
	R_WorldDepthPart( strip, world.known[strip].to, to );
	world.known[strip].from = Q_min( world.known[strip].from, from );
	world.known[strip].to = Q_max( world.known[strip].to, to );
}

// no world this time: the depth is cleared, all of it (R_SetupFrameQ)
void R_NoWorldDepth( void )
{
	world.numbands = 0;
	world.lean = false;
	for( int i = 0; i < MAX_STRIPS; i++ )
	{
		world.known[i].from = 0;
		world.known[i].to = vid.width;
	}
}

// the triangles from r on, up to something else: returns the last
static const spanitem_t *R_DrawTriangles( const spanqueue_t *q, const spanitem_t *r, const spanitem_t *end, int strip )
{
	const int  first = strip << STRIP_SHIFT, last = first + ( 1 << STRIP_SHIFT );
	const int  way = R_TryoutWay();
	int        what = -1;
	uint64_t   pixels = 0; // about
	trystart_t start;

	for( ; r < end && r->count < 0; r++ )
	{
		const tricmd_t *c = &q->tris[r->cmd];
		const int lines = Q_min( last, c->v[2] ) - Q_max( first, c->v[0] );
		const int width = Q_max( c->u[0], Q_max( c->u[1], c->u[2] )) - Q_min( c->u[0], Q_min( c->u[1], c->u[2] ));
		const int kind = c->style == TRI_ADDITIVE && lines * width > 1000 ? TRY_BEAMS : TRY_TRIANGLES;

		if( kind != what )
		{
			if( what >= 0 )
				R_EndTryout( what, way, &start, pixels );
			start = R_StartTryout();
			what = kind;
			pixels = 0;
		}
		pixels += lines * width / 2;
		R_DrawTriangleLines( c, first, last, way );
	}
	R_EndTryout( what, way, &start, pixels );
	return r - 1;
}

// the world's part of a strip
static void R_DrawWorldStrip( const spanqueue_t *q, const scanspans_t *w, int strip )
{
	const spanitem_t *r = &w->items[w->strips[strip]], *end = &w->items[w->strips[strip + 1]];
	const trystart_t start = R_StartTryout();
	uint64_t pixels = 0;

	while( r < end )
	{
		const spanitem_t *next;
		qboolean all = true;
		int      count = 0;

		for( next = r; next < end && next->v == r->v; next++ )
		{
			all &= q->worldcmds[next->cmd] >= 0;
			count += next->count;
		}
		if( world.lean && all && count == vid.width )
			R_ClaimLine( d_viewbuffer + r_screenwidth * r->v, vid.width );
		pixels += count;

		for( ; r < next; r++ )
		{
			const int cmd = q->worldcmds[r->cmd];

			if( cmd < 0 )
				continue;
			if( q->cmds[cmd].style == SPAN_SKY )
			{
				if( !world.lean )
					R_SkyDepth( r, 0, r->count );
				R_DrawSkySpan( q, r );
			}
			else R_DrawSurfaceSpan( &q->cmds[cmd], r, !world.lean );
		}
	}
	R_EndTryout( TRY_WALLS, world.lean, &start, pixels );
}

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
			R_DrawWorldStrip( q, q->world[n], strip );

		end = &q->sorted[q->first[strip + 1]];
		if( world.lean && q->first[strip] < q->first[strip + 1] )
		{
			const trystart_t start = R_StartTryout();

			R_WorldDepth( q, strip );
			R_EndTryout( TRY_WALLS, 1, &start, 0 ); // (it was saved there)
		}

		for( const spanitem_t *r = &q->sorted[q->first[strip]]; r < end; r++ )
		{
			if( r->count < 0 )
				r = R_DrawTriangles( q, r, end, strip );
			else if( q->cmds[r->cmd].style == SPAN_SKY )
			{
				R_SkyDepth( r, 0, r->count );
				R_DrawSkySpan( q, r );
			}
			else R_DrawSurfaceSpan( &q->cmds[r->cmd], r, true );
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

	R_SetupSky( q );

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
	R_FinishPictures();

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

	world.lean = R_TryoutWay();
	while( world.maxdepths < numsurfs )
		world.depths = R_Grow( world.depths, &world.maxdepths, 2048, sizeof( *world.depths ));
	memset( world.depths, 0, numsurfs * sizeof( *world.depths ));
	memset( world.known, 0, sizeof( world.known ));
	R_AttachWorld( sq );
}

void R_SetWorldSurface( int num, int cmd )
{
	sq->worldcmds[num] = cmd;
	if( cmd < 0 )
		return;

	const spancmd_t *c = &sq->cmds[cmd];

	world.depths[num].kind = c->style == SPAN_SKY ? DEPTH_SKY : DEPTH_PLANE;
	world.depths[num].ziorigin = c->ziorigin;
	world.depths[num].zistepu = c->zistepu;
	world.depths[num].zistepv = c->zistepv;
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
		R_DrawTriangleLines( t, 0, vid.height, true );
		return;
	}

	const int first = Q_max( t->v[0], 0 ), last = Q_min( t->v[2], vid.height ) - 1;

	for( int strip = first >> STRIP_SHIFT; strip <= last >> STRIP_SHIFT && first <= last; strip++ )
		R_QueueItem( sq->numtris, 0, 0, -1, strip );
	sq->numtris++;
}
