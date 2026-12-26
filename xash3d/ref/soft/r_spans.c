/*
r_spans.c - Raspberry Half-Life: the world's textured spans, on every core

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
The edge list leaves every pixel of the world to exactly one surface. Filling
them in is nine tenths of the frame, and since no pixel is drawn twice, it can be
done in any order, by anyone.

So the main thread only prepares each surface (its lit texture in the surface
cache, its gradients) and queues it: R_QueueSpans, R_QueueSky. R_FlushSpans then
cuts the screen into horizontal strips, and the main thread and its helpers take
one after another until none are left. The picture is the same whatever the number
of threads.

The spans and the lit textures must stay as they are until the flush: whoever is
about to reuse either calls R_FlushSpans first (D_DrawSurfaces, D_CacheSurface).
*/

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <unistd.h>
#include "r_local.h"

#define MAX_THREADS  4
#define STRIP_SHIFT  4 // 16 lines
#define MAX_STRIPS   (( MAXHEIGHT >> STRIP_SHIFT ) + 1 )
#define MAX_SPANCMDS ( NUMSTACKSURFACES + 16 )

CVAR_DEFINE_AUTO( sw_threads, "0", FCVAR_GLCONFIG, "how many threads draw the world (0: one per core, up to 4)" );

typedef struct
{
	const pixel_t *texture; // NULL: the sky
	int   width;
	float sdivzstepu, tdivzstepu, zistepu;
	float sdivzstepv, tdivzstepv, zistepv;
	float sdivzorigin, tdivzorigin, ziorigin;
	int   sadjust, tadjust, smax, tmax;
} spancmd_t;

typedef struct
{
	const spancmd_t *cmd;
	const espan_t   *span;
} spanref_t;

static struct
{
	spancmd_t cmds[MAX_SPANCMDS];
	int       numcmds;

	// the spans of each strip
	spanref_t *refs;
	int       maxrefs, numrefs;
	int       first[MAX_STRIPS + 1];
	struct { const spancmd_t *cmd; const espan_t *span; int strip; } *queue;
	int       numqueued, maxqueued;
	int       count[MAX_STRIPS];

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
static void R_DrawTexturedSpan( const spancmd_t *c, const espan_t *span )
{
	pixel_t       *pdest = d_viewbuffer + r_screenwidth * span->v + span->u;
	short         *pz = d_pzbuffer + d_zwidth * span->v + span->u;
	const pixel_t *texture = c->texture;
	const int     width = c->width;
	const int     sadjust = c->sadjust, tadjust = c->tadjust, smax = c->smax, tmax = c->tmax;
	const float   sdivz8 = c->sdivzstepu * 8, tdivz8 = c->tdivzstepu * 8, zi8 = c->zistepu * 8;
	const float   du = (float)span->u, dv = (float)span->v;
	int           count = span->count;

	float sdivz = c->sdivzorigin + dv * c->sdivzstepv + du * c->sdivzstepu;
	float tdivz = c->tdivzorigin + dv * c->tdivzstepv + du * c->tdivzstepu;
	float zi = c->ziorigin + dv * c->zistepv + du * c->zistepu;

	// depth: 1/z is linear along the line
	{
		const int step = (int)( c->zistepu * 0x8000 * 0x10000 );
		uint      izi = (int)( zi * 0x8000 * 0x10000 );

		for( int i = 0; i < count; i++, izi += step )
			pz[i] = (int)izi >> 16;
	}

	float z = (float)0x10000 / zi; // prescale to 16.16 fixed-point
	int   s = (int)( sdivz * z ) + sadjust;
	int   t = (int)( tdivz * z ) + tadjust;

	s = bound( 0, s, smax );
	t = bound( 0, t, tmax );

	// ( the 8 below: keeps round-off error from stepping off the edge of the texture)
	while( count > 8 )
	{
		sdivz += sdivz8;
		tdivz += tdivz8;
		zi += zi8;
		z = (float)0x10000 / zi;

		int snext = (int)( sdivz * z ) + sadjust;
		int tnext = (int)( tdivz * z ) + tadjust;

		snext = snext > smax ? smax : snext < 8 ? 8 : snext;
		tnext = tnext > tmax ? tmax : tnext < 8 ? 8 : tnext;

		const int sstep = ( snext - s ) >> 3;
		const int tstep = ( tnext - t ) >> 3;

#define TEXEL( i ) pdest[i] = texture[( s >> 16 ) + ( t >> 16 ) * width]; s += sstep; t += tstep
		TEXEL( 0 ); TEXEL( 1 ); TEXEL( 2 ); TEXEL( 3 );
		TEXEL( 4 ); TEXEL( 5 ); TEXEL( 6 ); TEXEL( 7 );
#undef TEXEL
		pdest += 8;
		count -= 8;
	}

	// the last 1 to 8: up to the last pixel itself, so as not to step off the polygon
	{
		const float last = (float)( count - 1 );
		int sstep = 0, tstep = 0;

		sdivz += c->sdivzstepu * last;
		tdivz += c->tdivzstepu * last;
		zi += c->zistepu * last;
		z = (float)0x10000 / zi;

		int snext = (int)( sdivz * z ) + sadjust;
		int tnext = (int)( tdivz * z ) + tadjust;

		snext = snext > smax ? smax : snext < 8 ? 8 : snext;
		tnext = tnext > tmax ? tmax : tnext < 8 ? 8 : tnext;

		if( count > 1 )
		{
			sstep = ( snext - s ) / ( count - 1 );
			tstep = ( tnext - t ) / ( count - 1 );
		}

		for( int i = 0; i < count; i++ )
		{
			pdest[i] = texture[( s >> 16 ) + ( t >> 16 ) * width];
			s += sstep;
			t += tstep;
		}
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

static void R_DrawSkySpan( const espan_t *span )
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
		const spanref_t *end = &sp.refs[sp.first[strip + 1]];

		for( const spanref_t *r = &sp.refs[sp.first[strip]]; r < end; r++ )
		{
			if( r->cmd->texture )
				R_DrawTexturedSpan( r->cmd, r->span );
			else R_DrawSkySpan( r->span );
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
	free( sp.refs );
	free( sp.queue );
	sp.refs = NULL;
	sp.queue = NULL;
	sp.maxrefs = sp.maxqueued = sp.numqueued = sp.numcmds = 0;
	memset( sp.count, 0, sizeof( sp.count ));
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
		sp.numcmds = 0;
		return;
	}

	// sort the spans by strip, each strip's in the order they came
	if( sp.maxrefs < sp.numqueued )
	{
		spanref_t *p = realloc( sp.refs, sp.maxqueued * sizeof( *p ));

		if( !p )
			gEngfuncs.Host_Error( "%s: out of memory\n", __func__ );
		sp.refs = p;
		sp.maxrefs = sp.maxqueued;
	}

	int at[MAX_STRIPS], total = 0;

	for( int i = 0; i < MAX_STRIPS; i++ )
	{
		at[i] = sp.first[i] = total;
		total += sp.count[i];
	}
	sp.first[MAX_STRIPS] = total;

	for( int i = 0; i < sp.numqueued; i++ )
	{
		spanref_t *r = &sp.refs[at[sp.queue[i].strip]++];

		r->cmd = sp.queue[i].cmd;
		r->span = sp.queue[i].span;
	}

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

	sp.numqueued = sp.numcmds = 0;
	memset( sp.count, 0, sizeof( sp.count ));
	r_spanbatch++;
}

// forget what is queued (an error got in the way of drawing it)
void R_DiscardSpans( void )
{
	sp.numqueued = sp.numcmds = 0;
	memset( sp.count, 0, sizeof( sp.count ));
}

static void R_QueueSpanList( const spancmd_t *cmd, const espan_t *span )
{
	for( ; span; span = span->pnext )
	{
		if( span->count <= 0 )
			continue;

		if( sp.numqueued == sp.maxqueued )
		{
			const int n = sp.maxqueued ? sp.maxqueued * 2 : 16384;
			void *p = realloc( sp.queue, n * sizeof( *sp.queue ));

			if( !p )
				gEngfuncs.Host_Error( "%s: out of memory\n", __func__ );
			sp.queue = p;
			sp.maxqueued = n;
		}

		const int strip = span->v >> STRIP_SHIFT;

		sp.queue[sp.numqueued].cmd = cmd;
		sp.queue[sp.numqueued].span = span;
		sp.queue[sp.numqueued].strip = strip;
		sp.numqueued++;
		sp.count[strip]++;
	}
}

// a surface, with the texture (cacheblock) and the gradients now set up
void R_QueueSpans( const espan_t *spans )
{
	if( sp.numcmds == MAX_SPANCMDS )
		R_FlushSpans();

	spancmd_t *c = &sp.cmds[sp.numcmds++];

	c->texture = cacheblock;
	c->width = cachewidth;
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

	R_QueueSpanList( c, spans );
}

void R_QueueSky( const espan_t *spans )
{
	if( sp.numcmds == MAX_SPANCMDS )
		R_FlushSpans();

	spancmd_t *c = &sp.cmds[sp.numcmds++];

	c->texture = NULL;
	R_QueueSpanList( c, spans );
}
