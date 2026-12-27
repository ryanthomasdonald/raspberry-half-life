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
Filling pixels is nine tenths of the frame. So the main thread only works out what
is to be drawn, and queues it: the spans of the world's surfaces and of brush models
(R_QueueSpans, R_QueueSky), and the triangles of everything else: models, sprites,
beams, particles (R_QueueTriangle). R_FlushSpans, at the end of the view, cuts the
screen into horizontal strips, and the main thread and its helpers take one after
another until none are left.

Within a strip everything is drawn in the order it was queued, and no strip touches
another's pixels: the picture is the same whatever the number of threads.

The textures must stay as they are until the flush: whoever is about to reuse or free
one calls R_FlushSpans first (D_CacheSurface, GL_DeleteTexture). In 2D (the HUD, the
menu) triangles are drawn at once, among the pictures.
*/

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <unistd.h>
#include "r_local.h"

#define MAX_THREADS  4
#define STRIP_SHIFT  4 // 16 lines
#define MAX_STRIPS   (( MAXHEIGHT >> STRIP_SHIFT ) + 1 )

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

// one thing in one strip: a span of a surface, or (count -1) a triangle's share
typedef struct
{
	int   cmd;
	short u, v, count, strip;
} spanitem_t;

static struct
{
	spancmd_t  *cmds;
	int        numcmds, maxcmds;
	tricmd_t   *tris;
	int        numtris, maxtris;
	spanitem_t *queue, *sorted;
	int        numqueued, maxqueued;

	// each strip's part of the sorted ones
	int        first[MAX_STRIPS + 1];
	int        count[MAX_STRIPS];

	// the sky, set up by the flush
	const image_t *sky[SKYBOX_MAX_SIDES];

	atomic_int next; // strip to draw
} sp;

static struct
{
	pthread_mutex_t lock;
	pthread_cond_t  go, done;
	pthread_t       threads[MAX_THREADS - 1];
	int             helpers;  // running
	int             wanted;   // of them, for this job
	unsigned int    job;
	int             pending;
	qboolean        quit;
} pool = { .lock = PTHREAD_MUTEX_INITIALIZER, .go = PTHREAD_COND_INITIALIZER, .done = PTHREAD_COND_INITIALIZER };

/*
==============
R_DrawTexturedSpan

One line of one surface: its texture, and its depth. The perspective is right every
8 pixels, and straight between them
==============
*/
static inline __attribute__(( always_inline )) void R_SpanPixel( pixel_t *pdest, short *pz, int izi, pixel_t texel, const span_style_t style, uint alpha )
{
	const short z = izi >> 16;

	if( style == SPAN_SOLID || style == SPAN_TURB ) // in front of everything: the edge list saw to it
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

	if( style == SPAN_SOLID || style == SPAN_TURB )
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

#define SPAN_TEXEL() ( turb ? \
	texture[((( s + wave[( t >> 16 ) & ( CYCLE - 1 )] ) >> 16 ) & smask ) + ((( t + wave[( s >> 16 ) & ( CYCLE - 1 )] ) >> 16 ) & tmask ) * width] \
	: texture[( s >> 16 ) + ( t >> 16 ) * width] )
#define SPAN_PIXEL( i ) R_SpanPixel( &pdest[i], &pz[i], izi, SPAN_TEXEL(), style, alpha ); s += sstep; t += tstep; izi += izistep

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

static void R_DrawTexturedSpan( const spancmd_t *c, const spanitem_t *span )
{
	switch( c->style )
	{
	case SPAN_SOLID: R_SpanStyle( c, span, SPAN_SOLID ); break;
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
R_DrawTriangleLines

A triangle's lines from first to last (not included)
==============
*/
static inline __attribute__(( always_inline )) void R_TriangleStyle( const tricmd_t *c, int first, int last, const triangle_style_t style )
{
	const uint tintr = c->tint[0], tintg = c->tint[1], tintb = c->tint[2];
	const uint coloralpha = c->alpha;
	const int  smax = c->width << 16, tmax = c->height << 16;
	const int  width = c->width;

	first = Q_max( first, c->v[0] );
	last = Q_min( last, c->v[2] );

	for( int v = first; v < last; v++ )
	{
		// one side goes all the way down, the other has a corner. A pixel belongs to
		// the triangle whose sides are at or left of it, and right of it: triangles
		// that share a side share no pixel, and leave no gap
#define SIDE( a, b ) ( c->u[a] + R_CeilDiv(( v - c->v[a] ) * ( c->u[b] - c->u[a] ), c->v[b] - c->v[a] ))
		int left = SIDE( 0, 2 );
		int right = v < c->v[1] ? SIDE( 0, 1 ) : SIDE( 1, 2 );
#undef SIDE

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

		for( int i = 0; i < count; i++, s += c->sstepx, t += c->tstepx, light += c->lstepx, zi += c->zstepx )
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

static void R_DrawSkySpan( const spanitem_t *span )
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
		const image_t *tex = sp.sky[axis];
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

				tex = sp.sky[side];
				pdest[i] = R_SkyPoint( ray, side, tex, &s, &t ) ? tex->pixels[0][( s >> 16 ) + ( t >> 16 ) * tex->width] : 0;
				VectorAdd( ray, step, ray );
			}
		}

		VectorCopy( end, dir );
		pdest += n;
		count -= n;
	}
}

// strips until there are no more
static void R_DrawStrips( void )
{
	const int numstrips = ( vid.height + ( 1 << STRIP_SHIFT ) - 1 ) >> STRIP_SHIFT;
	int strip;

	while(( strip = atomic_fetch_add( &sp.next, 1 )) < numstrips )
	{
		const spanitem_t *end = &sp.sorted[sp.first[strip + 1]];

		for( const spanitem_t *r = &sp.sorted[sp.first[strip]]; r < end; r++ )
		{
			if( r->count < 0 )
				R_DrawTriangleLines( &sp.tris[r->cmd], strip << STRIP_SHIFT, ( strip + 1 ) << STRIP_SHIFT );
			else if( sp.cmds[r->cmd].style == SPAN_SKY )
				R_DrawSkySpan( r );
			else R_DrawTexturedSpan( &sp.cmds[r->cmd], r );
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
		pthread_mutex_unlock( &pool.lock );

		R_DrawStrips();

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
	free( sp.cmds );
	free( sp.tris );
	free( sp.sorted );
	free( sp.queue );
	memset( &sp, 0, sizeof( sp ));
}

/*
==============
R_FlushSpans

Draw everything queued
==============
*/
unsigned int r_spanbatch = 1; // counts the flushes (see D_CacheSurface)

void R_FlushSpans( void )
{
	if( !sp.numqueued )
	{
		R_DiscardSpans();
		return;
	}

	// sort by strip, each strip's in the order they came
	int at[MAX_STRIPS], total = 0;

	for( int i = 0; i < MAX_STRIPS; i++ )
	{
		at[i] = sp.first[i] = total;
		total += sp.count[i];
	}
	sp.first[MAX_STRIPS] = total;

	for( int i = 0; i < sp.numqueued; i++ )
		sp.sorted[at[sp.queue[i].strip]++] = sp.queue[i];

	for( int i = 0; i < SKYBOX_MAX_SIDES; i++ )
		sp.sky[i] = tr.skyboxTextures[r_skyTexOrder[i]] ? R_GetTexture( tr.skyboxTextures[r_skyTexOrder[i]] ) : NULL;

	atomic_store( &sp.next, 0 );

	const int helpers = R_SpanHelpers();

	pthread_mutex_lock( &pool.lock );
	while( pool.helpers < helpers )
	{
		if( pthread_create( &pool.threads[pool.helpers], NULL, R_SpanThread, (void *)(intptr_t)pool.helpers ))
			break;
		pool.helpers++;
	}
	pool.wanted = pool.pending = Q_min( helpers, pool.helpers );
	pool.job++;
	if( pool.wanted )
		pthread_cond_broadcast( &pool.go );
	pthread_mutex_unlock( &pool.lock );

	R_DrawStrips();

	pthread_mutex_lock( &pool.lock );
	while( pool.pending > 0 )
		pthread_cond_wait( &pool.done, &pool.lock );
	pthread_mutex_unlock( &pool.lock );

	R_DiscardSpans();
	r_spanbatch++;
}

// forget what is queued (at the end; or an error got in the way of drawing it)
void R_DiscardSpans( void )
{
	sp.numqueued = sp.numcmds = sp.numtris = 0;
	memset( sp.count, 0, sizeof( sp.count ));
}

static void *R_Grow( void *p, int *max, int least, size_t size )
{
	const int n = *max ? *max * 2 : least;

	if( !( p = realloc( p, n * size )))
		gEngfuncs.Host_Error( "%s: out of memory\n", __func__ );
	*max = n;
	return p;
}

static inline void R_QueueItem( int cmd, int u, int v, int count, int strip )
{
	if( sp.numqueued == sp.maxqueued )
	{
		int max = sp.maxqueued;

		sp.sorted = R_Grow( sp.sorted, &max, 32768, sizeof( *sp.sorted ));
		sp.queue = R_Grow( sp.queue, &sp.maxqueued, 32768, sizeof( *sp.queue ));
	}

	sp.queue[sp.numqueued++] = (spanitem_t){ .cmd = cmd, .u = u, .v = v, .count = count, .strip = strip };
	sp.count[strip]++;
}

// a surface, with the texture (cacheblock) and the gradients now set up
void R_QueueSpans( const espan_t *spans, span_style_t style, int alpha, int height )
{
	if( sp.numcmds == sp.maxcmds )
		sp.cmds = R_Grow( sp.cmds, &sp.maxcmds, 2048, sizeof( *sp.cmds ));

	const int n = sp.numcmds++;
	spancmd_t *c = &sp.cmds[n];

	c->style = style;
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

	for( const espan_t *span = spans; span; span = span->pnext )
	{
		if( span->count > 0 )
			R_QueueItem( n, span->u, span->v, span->count, span->v >> STRIP_SHIFT );
	}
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
		if( sp.numtris == sp.maxtris )
			sp.tris = R_Grow( sp.tris, &sp.maxtris, 4096, sizeof( *sp.tris ));
		t = &sp.tris[sp.numtris];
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
		R_QueueItem( sp.numtris, 0, 0, -1, strip );
	sp.numtris++;
}
