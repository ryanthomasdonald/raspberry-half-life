/*
r_scan.c - Raspberry Half-Life: which surface is in front, on every core

The method is Quake II's r_edge.c, Copyright (C) 1997-2001 Id Software, Inc.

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
Quake's edge list (r_rast.c fills it): for each line of the screen, the edges that
cross it, from left to right. Walking along them, surfaces begin and end, and the one
in front at each point (by its place in the world's BSP tree, or between brush models
by its depth) gets a span of pixels. Each pixel of the world is drawn exactly once.

Quake went down the screen once, carrying the edges from line to line. But a line
depends on nothing but the edges that cross it, and where an edge crosses a line can
be told without having been on the one before. So the screen is cut into bands, and
the threads take one after another. Each band has its own small copies of what
changes along the way. The spans come out in the order they are drawn in, one array
for each band, and are drawn from there (R_StartWorld).

A translucent brush model is one band, the lines it is on, done by the main thread.
*/

#include <stdatomic.h>
#include <stdlib.h>
#include "r_local.h"

typedef struct activesurf_s
{
	struct activesurf_s *next, *prev; // the ones we are in, nearest first
	int   key, last_u;                // it is in front since last_u
	short spanstate;                  // 1: we are in it. -1: its end came before its start
	short insubmodel;
	float ziorigin, zistepu, zistepv;
} activesurf_t;

typedef struct activeedge_s
{
	int   u, u_step;
	struct activeedge_s *prev, *next;
	unsigned short surfs[2];
	short last;                       // line
} activeedge_t;

typedef struct
{
	int          first, last;         // lines (last not included)
	activesurf_t *surfs;
	int          maxsurfs;
	activeedge_t *edges;
	int          maxedges;
	byte         *seen;               // surfaces that got a span
	scanspans_t  out;
} scanband_t;

#define MAX_BANDS 12

static scanband_t bands[MAX_BANDS + 1]; // the last one: brush models
static int        numbands;
static atomic_int nextband;

static qboolean R_GrowBand( scanband_t *b, int numsurfs, int numedges )
{
	if( b->maxsurfs < numsurfs )
	{
		free( b->surfs );
		free( b->seen );
		b->maxsurfs = numsurfs + 256;
		b->surfs = malloc( b->maxsurfs * sizeof( *b->surfs ));
		b->seen = malloc( b->maxsurfs );
	}
	if( b->maxedges < numedges )
	{
		free( b->edges );
		b->maxedges = numedges + 512;
		b->edges = malloc( b->maxedges * sizeof( *b->edges ));
	}
	if( b->surfs && b->seen && b->edges )
		return true;
	b->maxsurfs = b->maxedges = 0;
	return false;
}

static inline void R_EmitSpan( scanband_t *b, activesurf_t *surf, int u, int v )
{
	if( u <= surf->last_u )
		return;

	const int n = surf - b->surfs;

	b->out.items[b->out.numitems++] = (spanitem_t){ .cmd = n, .u = surf->last_u, .v = v, .count = u - surf->last_u, .strip = v >> STRIP_SHIFT };
	b->seen[n] = 1;
}

static inline float R_SurfDepth( const activesurf_t *surf, float u, float v )
{
	return surf->ziorigin + v * surf->zistepv + u * surf->zistepu;
}

// of two brush models in the same leaf of the world: is the first in front?
static inline qboolean R_ModelInFront( const activesurf_t *surf, const activesurf_t *other, int edgeu, int v )
{
	const float u = (float)( edgeu - 0xFFFFF ) * ( 1.0f / 0x100000 );
	const float zi = R_SurfDepth( surf, u, v ), otherzi = R_SurfDepth( other, u, v );

	return zi * 0.99f >= otherzi || ( zi * 1.01f >= otherzi && surf->zistepu >= other->zistepu );
}

static inline void R_SurfaceStarts( scanband_t *b, activesurf_t *background, activesurf_t *surf, int edgeu, int v )
{
	// not if its end was before its start
	if( ++surf->spanstate != 1 )
		return;

	// find its place, from the nearest
	activesurf_t *behind = background->next;

	while( surf->key >= behind->key )
	{
		// on the same plane, the one that is there already is in front, but for models
		if( surf->key == behind->key && surf->insubmodel && R_ModelInFront( surf, behind, edgeu, v ))
			break;
		behind = behind->next;
	}

	if( behind == background->next )
	{
		// it hides what was in front until now
		const int u = edgeu >> 20;

		R_EmitSpan( b, behind, u, v );
		surf->last_u = u;
	}

	surf->next = behind;
	surf->prev = behind->prev;
	behind->prev->next = surf;
	behind->prev = surf;
}

static inline void R_SurfaceEnds( scanband_t *b, activesurf_t *background, activesurf_t *surf, int edgeu, int v )
{
	if( --surf->spanstate != 0 )
		return;

	if( surf == background->next )
	{
		const int u = edgeu >> 20;

		R_EmitSpan( b, surf, u, v );
		surf->next->last_u = u; // what it hid is in front now
	}

	surf->prev->next = surf->next;
	surf->next->prev = surf->prev;
}

static void R_ScanBand( scanband_t *b )
{
	const int numsurfs = surface_p - surfaces, numedges = edge_p - r_edges;
	const int right = ( RI.vrectright << 20 ) + 0xFFFFF;

	b->out.numitems = 0;
	b->out.first = b->first;
	if( !R_GrowBand( b, numsurfs, numedges ))
	{
		for( int i = 0; i < MAX_STRIPS + 1; i++ )
			b->out.strips[i] = 0;
		return;
	}

	for( int i = 1; i < numsurfs; i++ ) // (there is no 0)
	{
		const surf_t *from = &surfaces[i];
		activesurf_t *to = &b->surfs[i];

		to->key = from->key;
		to->spanstate = 0;
		to->insubmodel = from->insubmodel != 0;
		to->ziorigin = from->d_ziorigin;
		to->zistepu = from->d_zistepu;
		to->zistepv = from->d_zistepv;
	}
	memset( b->seen, 0, numsurfs );

	activesurf_t *background = &b->surfs[1];
	activeedge_t head = { .u = INT_MIN }, tail = { .u = INT_MAX }, *newest = b->edges;
	int active = 0;

	head.next = &tail;
	tail.prev = &head;

#define ADD( e, before, at ) \
	{ \
		newest->u = at; \
		newest->u_step = ( e )->u_step; \
		newest->surfs[0] = ( e )->surfs[0]; \
		newest->surfs[1] = ( e )->surfs[1]; \
		newest->last = ( e )->last; \
		newest->next = before; \
		newest->prev = ( before )->prev; \
		( before )->prev->next = newest; \
		( before )->prev = newest; \
		newest++; \
		active++; \
	}

	// the edges that come from the band above
	if( b->first > RI.vrect.y )
	{
		for( const edge_t *e = r_edges; e < edge_p; e++ )
		{
			if( e->first < 0 || e->first >= b->first || e->last < b->first )
				continue;

			const int u = e->u + (uint)e->u_step * (uint)( b->first - e->first );
			activeedge_t *before = &tail;

			while( before->prev->u > u )
				before = before->prev;
			ADD( e, before, u );
		}
	}

	int strip = b->first >> STRIP_SHIFT;

	b->out.strips[strip] = 0;

	for( int v = b->first; v < b->last; v++ )
	{
		if( v >> STRIP_SHIFT != strip )
			b->out.strips[++strip] = b->out.numitems;

		// those that start on this line, sorted as well
		activeedge_t *before = head.next;

		for( const edge_t *e = newedges[v]; e; e = e->next )
		{
			while( before->u < e->u )
				before = before->next;
			ADD( e, before, e->u );
		}

		// an edge makes two spans at most
		if( b->out.numitems + active * 2 + 2 > b->out.maxitems )
		{
			const int max = b->out.maxitems * 2 + active * 2 + 4096;
			spanitem_t *p = realloc( b->out.items, max * sizeof( *p ));

			if( !p )
				break; // (what there is will do)
			b->out.items = p;
			b->out.maxitems = max;
		}

		// along the line
		background->next = background->prev = background;
		background->last_u = RI.vrect.x;

		for( const activeedge_t *e = head.next; e->u <= right && e != &tail; e = e->next )
		{
			if( e->surfs[0] )
				R_SurfaceEnds( b, background, &b->surfs[e->surfs[0]], e->u, v );
			if( e->surfs[1] )
				R_SurfaceStarts( b, background, &b->surfs[e->surfs[1]], e->u, v );
		}

		// the rest of it belongs to what is in front now
		R_EmitSpan( b, background->next, RI.vrectright, v );
		for( activesurf_t *s = background->next; ; s = s->next )
		{
			s->spanstate = 0;
			if( s == background )
				break;
		}

		// on to the next line
		for( activeedge_t *e = head.next, *next; e != &tail; e = next )
		{
			next = e->next;
			if( e->last <= v )
			{
				e->prev->next = next;
				next->prev = e->prev;
				active--;
				continue;
			}

			e->u = e->u + (uint)e->u_step;
			if( e->u < e->prev->u )
			{
				// it crossed others: keep them sorted
				activeedge_t *left = e->prev;

				left->next = next;
				next->prev = left;
				while( left->u > e->u )
					left = left->prev;
				e->prev = left;
				e->next = left->next;
				e->next->prev = e;
				left->next = e;
			}
		}
	}
#undef ADD

	// (and wherever it stopped)
	while( strip < MAX_STRIPS )
		b->out.strips[++strip] = b->out.numitems;
}

static void R_ScanBands( void *arg )
{
	int i;

	while(( i = atomic_fetch_add( &nextband, 1 )) < numbands )
		R_ScanBand( &bands[i] );
}

/*
==============
R_ScanWorld

The whole screen. What is seen of each surface is queued, by D_DrawSurface
==============
*/
void R_ScanWorld( void )
{
	const int top = RI.vrect.y, bottom = RI.vrectbottom;
	const int strips = (( bottom + ( 1 << STRIP_SHIFT ) - 1 ) >> STRIP_SHIFT ) - ( top >> STRIP_SHIFT );
	const int each = Q_max(( strips + MAX_BANDS - 1 ) / MAX_BANDS, 1 );

	// whole strips, so that each strip's spans are in one piece
	numbands = 0;
	for( int strip = top >> STRIP_SHIFT; strip << STRIP_SHIFT < bottom; strip += each )
	{
		scanband_t *b = &bands[numbands++];

		b->first = Q_max( strip << STRIP_SHIFT, top );
		b->last = Q_min(( strip + each ) << STRIP_SHIFT, bottom );
	}

	atomic_store( &nextband, 0 );
	R_RunJob( R_ScanBands, NULL );

	const int numsurfs = surface_p - surfaces;
	scanspans_t *out[MAX_BANDS];

	for( int i = 0; i < numbands; i++ )
		out[i] = &bands[i].out;

	R_StartWorld( out, numbands, each, numsurfs );
	D_StartSurfaces();
	for( int i = 1; i < numsurfs; i++ )
	{
		qboolean seen = false;

		for( int n = 0; n < numbands && !seen; n++ )
			seen = bands[n].maxsurfs && bands[n].seen[i];
		if( !seen )
			continue;
		surfaces[i].cmd = -1;
		D_DrawSurface( &surfaces[i] );
		if( surfaces[i].cmd >= 0 )
			R_SetWorldSurface( i, surfaces[i].cmd );
	}
	D_EndSurfaces();
	R_EndWorld();
}

/*
==============
R_ScanModel

A brush model of its own: the lines it is on
==============
*/
void R_ScanModel( void )
{
	const int numsurfs = surface_p - surfaces;
	scanband_t *b = &bands[MAX_BANDS];
	int first = INT_MAX, last = -1;

	for( const edge_t *e = r_edges; e < edge_p; e++ )
	{
		if( e->first < 0 )
			continue;
		first = Q_min( first, e->first );
		last = Q_max( last, e->last );
	}
	if( last < first )
		return;

	b->first = Q_max( first, RI.vrect.y );
	b->last = Q_min( last + 1, RI.vrectbottom );
	R_ScanBand( b );
	if( !b->maxsurfs )
		return;

	// each surface's spans right after it: the next one may need the queue drawn first
	static int *next, maxnext;

	if( maxnext < b->out.numitems )
	{
		free( next );
		maxnext = b->out.numitems + 1024;
		next = malloc( maxnext * sizeof( *next ));
		if( !next )
		{
			maxnext = 0;
			return;
		}
	}

	for( int i = 1; i < numsurfs; i++ )
		surfaces[i].cmd = -1; // no span yet
	for( int i = b->out.numitems - 1; i >= 0; i-- )
	{
		surf_t *s = &surfaces[b->out.items[i].cmd];

		next[i] = s->cmd;
		s->cmd = i;
	}

	D_StartSurfaces();
	for( int i = 2; i < numsurfs; i++ )
	{
		int n = surfaces[i].cmd;

		if( n < 0 )
			continue;
		surfaces[i].cmd = -1;
		D_DrawSurface( &surfaces[i] );
		if( surfaces[i].cmd < 0 )
			continue;
		for( ; n >= 0; n = next[n] )
		{
			const spanitem_t *s = &b->out.items[n];

			R_QueueItem( surfaces[i].cmd, s->u, s->v, s->count, s->strip );
		}
	}
	D_EndSurfaces();
}

void R_ShutdownScan( void )
{
	for( int i = 0; i <= MAX_BANDS; i++ )
	{
		free( bands[i].surfs );
		free( bands[i].seen );
		free( bands[i].edges );
		free( bands[i].out.items );
	}
	memset( bands, 0, sizeof( bands ));
}
