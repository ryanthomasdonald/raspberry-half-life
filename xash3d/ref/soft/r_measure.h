/*
r_measure.h - what does a pixel of wall wait for? (part of r_spans.c)
Copyright (C) 2026 Raspberry Half-Life contributors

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
A PC can't say what is best on a Pi, and ideas about it have been wrong more often than
right. So the Pi is asked all of it at once: the command r_measure draws the walls of the
next frame again and again, in many ways, on all cores, and counts what the processor
does meanwhile. Some ways are meant to be faster, and have to give the same picture. The
others leave something out, to show what that takes. The engine runs it by a script on the
card, and puts the table in slow-frames.txt (RPi_Measure*, vid_rpi.c)
*/
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif
#ifdef __linux__
#include <linux/perf_event.h>
#include <sys/syscall.h>
#endif

enum
{
	WAY_NOTEXTURE = 1,  // only the first row of each: from the cache
	WAY_NOPICTURE = 2,  // into one line, over and over: to the cache
	WAY_NODEPTH   = 4,
	WAY_ORDINARY  = 8,  // the picture in ordinary memory, not the display's
	WAY_L2        = 16, // what is asked for early: only to the second cache
};

typedef struct
{
	const char *name;
	int        cores;
	uint       flags;
	int        lines, along; // the texels this many lines further down and pixels further along are asked for early
} way_t;

static const way_t ways[] =
{
	{ "as it is", 4 },
	{ "on 3 cores", 3 },
	{ "on 2 cores", 2 },
	{ "on 1 core", 1 },
	{ "without texture", 4, WAY_NOTEXTURE },
	{ "without picture", 4, WAY_NOPICTURE },
	{ "without depth", 4, WAY_NODEPTH },
	{ "without all three", 4, WAY_NOTEXTURE|WAY_NOPICTURE|WAY_NODEPTH },
	{ "ordinary memory", 4, WAY_ORDINARY },
	{ "1 line early", 4, 0, 1 },
	{ "2 lines early", 4, 0, 2 },
	{ "4 lines early", 4, 0, 4 },
	{ "1 line early, L2", 4, WAY_L2, 1 },
	{ "32 pixels early", 4, 0, 0, 32 },
	{ "64 pixels early", 4, 0, 0, 64 },
	{ "1 line, 32 pixels", 4, 0, 1, 32 },
};

enum { COUNT_CYCLES, COUNT_INSTRUCTIONS, COUNT_L1, COUNT_L2, COUNT_OUT, COUNT_TLB, COUNT_BUS, NUM_COUNTS };

#define MEASURE_ROUNDS 8
#define MEMORY_BYTES   ( 4 << 20 ) // for each core: more than the cache

static struct
{
	int      wanted;           // this frame
	int      places;
	uint64_t pixels, solid;    // of the places, of one drawing each
	double   ms[ARRAYSIZE( ways )], best[ARRAYSIZE( ways )]; // sums of the places' averages, and of their fastest
	double   counts[ARRAYSIZE( ways )][NUM_COUNTS];
	double   busy[ARRAYSIZE( ways )]; // the cores' time together, ns
	int      wrong;            // other pictures than they should be

	// the job
	const spanqueue_t *q;
	const way_t       *way;
	pixel_t           *picture;
	uint64_t          *memory;
	int               job;
	_Atomic int       next, joined;
	_Atomic uint64_t  spent, count[NUM_COUNTS];
} ms;

EXPORT char r_measured[8192]; // the table, for the engine

static void R_ReadCounts( uint64_t counts[NUM_COUNTS] )
{
	memset( counts, 0, sizeof( uint64_t[NUM_COUNTS] ));
#if defined( __linux__ ) && defined( __aarch64__ )
	static __thread int leader, order[NUM_COUNTS], num; // -1: there are none

	if( !leader )
	{
		// (by ARM's numbers: L1 and L2 refills, L2 write-backs, TLB refills, bus accesses)
		static const struct { uint type; uint64_t config; } events[NUM_COUNTS] = {
			{ PERF_TYPE_HARDWARE, PERF_COUNT_HW_CPU_CYCLES }, { PERF_TYPE_HARDWARE, PERF_COUNT_HW_INSTRUCTIONS },
			{ PERF_TYPE_RAW, 0x03 }, { PERF_TYPE_RAW, 0x17 }, { PERF_TYPE_RAW, 0x18 }, { PERF_TYPE_RAW, 0x05 }, { PERF_TYPE_RAW, 0x19 } };

		leader = -1;
		for( int i = 0; i < NUM_COUNTS; i++ )
		{
			struct perf_event_attr attr = { .size = sizeof( attr ), .type = events[i].type, .config = events[i].config,
				.read_format = PERF_FORMAT_GROUP, .exclude_kernel = 1, .exclude_hv = 1 };
			const int fd = syscall( SYS_perf_event_open, &attr, 0, -1, leader, PERF_FLAG_FD_CLOEXEC );

			if( fd < 0 )
			{
				if( i == 0 )
					break;
				continue;
			}
			if( i == 0 )
				leader = fd;
			order[num++] = i;
		}
	}
	if( leader > 0 )
	{
		uint64_t got[1 + NUM_COUNTS] = { 0 };

		if( read( leader, got, sizeof( got )) > 0 )
		{
			for( int i = 0; i < num && i < (int)got[0]; i++ )
				counts[order[i]] = got[1 + i];
		}
	}
#endif
}

#ifdef __ARM_NEON
static inline __attribute__(( always_inline )) void R_AskFor( const pixel_t *p, const qboolean l2 )
{
#ifdef __aarch64__
	if( l2 )
		__asm__ volatile( "prfm pldl2keep, %a0" : : "p"( p ));
	else __asm__ volatile( "prfm pldl1keep, %a0" : : "p"( p ));
#endif
}

// R_SolidSpan's loop, that asks for texels near1 and near2 away from each. across: the eight are in several rows
static inline __attribute__(( always_inline )) void R_WayLoop( const spancmd_t *c, int count, pixel_t *pdest, const uint16x4_t width,
	int32x2_t st, float32x2_t stdivz, float zi, const pixel_t *near1, const pixel_t *near2, const int nears, const qboolean across, const qboolean l2 )
{
	static const int32x4_t iota = { 0, 1, 2, 3 };
	const pixel_t     *texture = c->texture;
	const int32x2_t   adjust = { c->sadjust, c->tadjust }, most = { c->smax, c->tmax }, least = vdup_n_s32( 8 );
	const float32x2_t step = { c->sdivzstepu, c->tdivzstepu }, step8 = vmul_n_f32( step, 8 );
	const float       zi8 = c->zistepu * 8;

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

#define ASK( near ) \
		R_AskFor( near + (uint32_t)x0, l2 ); \
		if( across ) \
		{ \
			R_AskFor( near + ( x0 >> 32 ), l2 ); \
			R_AskFor( near + (uint32_t)x1, l2 ); \
			R_AskFor( near + ( x1 >> 32 ), l2 ); \
			R_AskFor( near + (uint32_t)x2, l2 ); \
			R_AskFor( near + ( x2 >> 32 ), l2 ); \
			R_AskFor( near + (uint32_t)x3, l2 ); \
			R_AskFor( near + ( x3 >> 32 ), l2 ); \
		}
		if( nears >= 1 ) { ASK( near1 ) }
		if( nears >= 2 ) { ASK( near2 ) }
#undef ASK

		const pixel_t p0 = texture[(uint32_t)x0], p1 = texture[x0 >> 32], p2 = texture[(uint32_t)x1], p3 = texture[x1 >> 32];
		const pixel_t p4 = texture[(uint32_t)x2], p5 = texture[x2 >> 32], p6 = texture[(uint32_t)x3], p7 = texture[x3 >> 32];
		pdest[0] = p0; pdest[1] = p1; pdest[2] = p2; pdest[3] = p3;
		pdest[4] = p4; pdest[5] = p5; pdest[6] = p6; pdest[7] = p7;
	}
	R_SolidEnd( c, pdest, count, st, stdivz, zi );
}

static inline int32x2_t R_PlaceAt( const spancmd_t *c, float u, float v )
{
	const float zi = c->ziorigin + v * c->zistepv + u * c->zistepu;
	const float32x2_t stdivz = { c->sdivzorigin + v * c->sdivzstepv + u * c->sdivzstepu, c->tdivzorigin + v * c->tdivzstepv + u * c->tdivzstepu };
	const int32x2_t adjust = { c->sadjust, c->tadjust }, most = { c->smax, c->tmax };

	return vmax_s32( vmin_s32( vadd_s32( vcvt_s32_f32( vmul_n_f32( stdivz, (float)0x10000 / zi )), adjust ), most ), vdup_n_s32( 0 ));
}

// from one place in the texture to another, whole texels, rather too far than not far enough
static inline intptr_t R_TexelsAway( const spancmd_t *c, int32x2_t from, int32x2_t to )
{
	const int s = vget_lane_s32( to, 0 ) - vget_lane_s32( from, 0 ), t = vget_lane_s32( to, 1 ) - vget_lane_s32( from, 1 );
	const int rows = t >= 0 ? ( t + 0xFFFF ) >> 16 : -(( -t + 0xFFFF ) >> 16 ), columns = s >= 0 ? ( s + 0xFFFF ) >> 16 : -(( -s + 0xFFFF ) >> 16 );

	return (intptr_t)rows * c->width + columns;
}

static void R_WaySpan( const way_t *way, const spancmd_t *c, const spanitem_t *span, pixel_t *pdest )
{
	const float du = (float)span->u, dv = (float)span->v;
	const uint16x4_t width = vdup_n_u16( way->flags & WAY_NOTEXTURE ? 0 : c->width );
	const float32x2_t stdivz = { c->sdivzorigin + dv * c->sdivzstepv + du * c->sdivzstepu, c->tdivzorigin + dv * c->tdivzstepv + du * c->tdivzstepu };
	const float zi = c->ziorigin + dv * c->zistepv + du * c->zistepu;
	const int32x2_t st = R_PlaceAt( c, du, dv );
	const pixel_t *near[2] = { c->texture, c->texture };
	int nears = 0;

	if( span->count <= 8 || ( !way->lines && !way->along ))
	{
		R_WayLoop( c, span->count, pdest, width, st, stdivz, zi, NULL, NULL, 0, false, false );
		return;
	}
	if( way->lines )
		near[nears++] = (const pixel_t *)( (uintptr_t)c->texture + R_TexelsAway( c, st, R_PlaceAt( c, du, dv + way->lines )) * (intptr_t)sizeof( pixel_t ));
	if( way->along && span->count > way->along )
		near[nears++] = (const pixel_t *)( (uintptr_t)c->texture + R_TexelsAway( c, st, R_PlaceAt( c, du + way->along, dv )) * (intptr_t)sizeof( pixel_t ));

	const int32x2_t next = R_PlaceAt( c, du + 8, dv );
	const qboolean across = abs( vget_lane_s32( next, 1 ) - vget_lane_s32( st, 1 )) >= 0x10000;

#define LOOP( n, a, l ) R_WayLoop( c, span->count, pdest, width, st, stdivz, zi, near[0], near[1], n, a, l )
	if( nears == 0 )
		LOOP( 0, false, false );
	else if( nears == 2 )
	{
		if( across ) LOOP( 2, true, false );
		else LOOP( 2, false, false );
	}
	else if( way->flags & WAY_L2 )
	{
		if( across ) LOOP( 1, true, true );
		else LOOP( 1, false, true );
	}
	else if( across ) LOOP( 1, true, false );
	else LOOP( 1, false, false );
#undef LOOP
}
#else
static void R_WaySpan( const way_t *way, const spancmd_t *c, const spanitem_t *span, pixel_t *pdest )
{
	R_SolidSpan( c, span ); // (a PC: only to try the rest of this)
}
#endif

static void R_WayStrips( void *arg )
{
	const spanqueue_t *q = ms.q;
	const way_t *way = ms.way;
	const int numstrips = ( vid.height + ( 1 << STRIP_SHIFT ) - 1 ) >> STRIP_SHIFT;
	uint64_t before[NUM_COUNTS], after[NUM_COUNTS];
	static __thread pixel_t line[4096] __attribute__(( aligned( 64 )));
	int strip;

	if( atomic_fetch_add( &ms.joined, 1 ) >= way->cores )
		return;
	R_ReadCounts( before );

	const double started = gEngfuncs.pfnTime();

	while(( strip = atomic_fetch_add( &ms.next, 1 )) < numstrips )
	{
		const int n = ( strip - ( q->world[0]->first >> STRIP_SHIFT )) / q->worldstrips;

		if( n < 0 || n >= q->numworld )
			continue;

		const scanspans_t *w = q->world[n];

		for( const spanitem_t *r = &w->items[w->strips[strip]], *end = &w->items[w->strips[strip + 1]]; r < end; r++ )
		{
			const int cmd = q->worldcmds[r->cmd];

			if( cmd < 0 )
				continue;

			const spancmd_t *c = &q->cmds[cmd];

			if( c->style == SPAN_SKY )
				R_DrawSkySpan( q, r );
			else if( c->style != SPAN_SOLID )
				R_DrawSurfaceSpan( c, r );
			else
			{
				if( !( way->flags & WAY_NODEPTH ))
					R_SpanDepth( c, r );
				R_WaySpan( way, c, r, way->flags & WAY_NOPICTURE ? line + r->u : ms.picture + r_screenwidth * r->v + r->u );
			}
		}
	}

	const double spent = gEngfuncs.pfnTime() - started;

	R_ReadCounts( after );
	atomic_fetch_add( &ms.spent, (uint64_t)( spent * 1e9 ));
	for( int i = 0; i < NUM_COUNTS; i++ )
		atomic_fetch_add( &ms.count[i], after[i] - before[i] );
}

static uint64_t R_PictureSum( void )
{
	uint64_t sum = 1469598103934665603ull;

	for( int v = 0; v < vid.height; v++ )
	{
		for( int u = 0; u < vid.width; u++ )
			sum = ( sum ^ ( d_viewbuffer[v * r_screenwidth + u] & 0xFFFFFF )) * 1099511628211ull;
	}
	return sum;
}

static double R_RunWay( const way_t *way )
{
	ms.way = way;
	atomic_store( &ms.next, 0 );
	atomic_store( &ms.joined, 0 );

	const double started = gEngfuncs.pfnTime();

	R_WakeHelpers( R_WayStrips, NULL );
	R_WayStrips( NULL );
	R_WaitHelpers();
	return gEngfuncs.pfnTime() - started;
}

// what the memory itself can do: every core its own part
static void R_MemoryJob( void *arg )
{
	const int me = atomic_fetch_add( &ms.joined, 1 );
	typedef uint64_t four __attribute__(( vector_size( 16 )));
	const int num = MEMORY_BYTES / sizeof( four );
	four *own = (four *)( (byte *)ms.memory + me * (size_t)MEMORY_BYTES );
	four sum = { 0 };

	if( me >= ms.way->cores )
		return;
	if( ms.job == 0 ) // read
	{
		for( int i = 0; i < num; i += 4 )
			sum += own[i] + own[i + 1] + own[i + 2] + own[i + 3];
		atomic_fetch_add( &ms.spent, sum[0] & 1 );
	}
	else if( ms.job == 1 ) // write
	{
		for( int i = 0; i < num; i += 4 )
		{
			own[i] = own[i + 1] = own[i + 2] = own[i + 3] = sum;
			__asm__ volatile( "" : : : "memory" );
		}
	}
	else if( ms.job == 2 ) // copy the first half to the second
	{
		for( int i = 0; i < num / 2; i++ )
		{
			own[num / 2 + i] = own[i];
			__asm__ volatile( "" : : : "memory" );
		}
	}
	else // go from one 64 bytes to another, all over: each has where the next is
	{
		uint64_t at = 0;
		const uint64_t *p = (const uint64_t *)own;

		for( int i = 0; i < MEMORY_BYTES / 64; i++ )
			at = p[at];
		atomic_fetch_add( &ms.spent, at & 1 );
	}
}

static double R_RunMemory( int job, int cores )
{
	const way_t way = { "", cores };
	double best = 1e9;

	for( int round = 0; round < 5; round++ )
	{
		if( job == 3 && round == 0 )
		{
			for( int core = 0; core < 4; core++ )
			{
				uint64_t *p = ms.memory + core * (size_t)( MEMORY_BYTES / 8 );
				const uint lines = MEMORY_BYTES / 64;

				for( uint i = 0; i < lines; i++ ) // (a step that comes by all of them, far apart)
					p[(uint64_t)i * 8] = ((uint64_t)i * 1 * 1664525 + 1013904223 ) % lines * 8;
			}
		}
		ms.job = job;
		ms.way = &way;
		atomic_store( &ms.joined, 0 );

		const double started = gEngfuncs.pfnTime();

		R_WakeHelpers( R_MemoryJob, NULL );
		R_MemoryJob( NULL );
		R_WaitHelpers();
		best = Q_min( best, gEngfuncs.pfnTime() - started );
	}
	return best;
}

static void R_MeasuredTable( void )
{
	char *out = r_measured;
	size_t left = sizeof( r_measured );
	const double pixels = Q_max( ms.pixels, 1 ), places = ms.places;

#define SAY( ... ) \
	{ \
		const int said = Q_snprintf( out, left, __VA_ARGS__ ); \
		if( said > 0 ) { out += said; left -= said; } \
	}
	SAY( "Measured: the walls of %d views, %dx%d, %.2f million pixels each (%.0f%% plain)\n", ms.places, vid.width, vid.height,
		pixels / places / 1e6, 100.0 * ms.solid / pixels );
	if( ms.wrong )
		SAY( "%d WRONG PICTURES\n", ms.wrong );
	SAY( "%-19s %6s %6s %6s %6s %6s | of 1000 pixels: %5s %5s %5s %5s %5s\n", "", "ms", "best", "ns", "cycles", "instr", "L1", "L2", "out", "tlb", "bus" );
	for( int i = 0; i < ARRAYSIZE( ways ); i++ )
	{
		const double *n = ms.counts[i], k = 1000.0 / pixels;

		SAY( "%-19s %6.2f %6.2f %6.2f %6.1f %6.1f |                 %5.0f %5.0f %5.0f %5.1f %5.0f\n", ways[i].name, ms.ms[i] / places, ms.best[i] / places,
			ms.busy[i] / pixels, n[COUNT_CYCLES] / pixels, n[COUNT_INSTRUCTIONS] / pixels, n[COUNT_L1] * k, n[COUNT_L2] * k, n[COUNT_OUT] * k, n[COUNT_TLB] * k, n[COUNT_BUS] * k );
	}

	static char memory[256]; // (once is enough)

	if( memory[0] )
	{
		SAY( "%s", memory );
		return;
	}
	out = memory;
	left = sizeof( memory );

	void *block = Mem_Malloc( r_temppool, 4 * (size_t)MEMORY_BYTES + 64 );

	ms.memory = (uint64_t *)( ((uintptr_t)block + 63 ) & ~(uintptr_t)63 );
	memset( ms.memory, 1, 4 * (size_t)MEMORY_BYTES );
	SAY( "Memory:" );
	for( int job = 0; job < 4; job++ )
	{
		static const char *const jobs[4] = { "read", "write", "copy", "one after the other" };
		const double one = R_RunMemory( job, 1 ), four = R_RunMemory( job, 4 );

		if( job < 3 )
			SAY( " %s %.2f GB/s, 4 cores %.2f;", jobs[job], MEMORY_BYTES * ( job == 2 ? 0.5 : 1.0 ) / one / 1e9, 4.0 * MEMORY_BYTES * ( job == 2 ? 0.5 : 1.0 ) / four / 1e9 )
		else SAY( " %s %.0f ns, 4 cores %.0f\n", jobs[job], one / ( MEMORY_BYTES / 64 ) * 1e9, four / ( MEMORY_BYTES / 64 ) * 1e9 );
	}
	Mem_Free( block );
	ms.memory = NULL;
	Q_strncat( r_measured, memory, sizeof( r_measured ));
#undef SAY
}

// a queue has been drawn, and is still there
static void R_Measure( spanqueue_t *q )
{
	double sums[ARRAYSIZE( ways )] = { 0 }, best[ARRAYSIZE( ways )];
	pixel_t *ordinary;
	uint64_t right = 0;

	if( !ms.wanted || !q->numworld )
		return;
	ms.wanted = false;

	ordinary = Mem_Malloc( r_temppool, r_screenwidth * vid.height * sizeof( pixel_t ));
	memset( ordinary, 1, r_screenwidth * vid.height * sizeof( pixel_t ));
	ms.q = q;
	for( int i = 0; i < q->numworld; i++ )
	{
		const scanspans_t *w = q->world[i];

		for( int j = 0; j < w->numitems; j++ )
		{
			const int cmd = q->worldcmds[w->items[j].cmd];

			ms.pixels += cmd < 0 ? 0 : w->items[j].count;
			ms.solid += cmd < 0 || q->cmds[cmd].style != SPAN_SOLID ? 0 : w->items[j].count;
		}
	}
	for( int round = -1; round < MEASURE_ROUNDS; round++ ) // (the first doesn't count)
	{
		for( int i = 0; i < ARRAYSIZE( ways ); i++ )
		{
			atomic_store( &ms.spent, 0 );
			for( int j = 0; j < NUM_COUNTS; j++ )
				atomic_store( &ms.count[j], 0 );
			ms.picture = ways[i].flags & WAY_ORDINARY ? ordinary : d_viewbuffer;

			const double t = R_RunWay( &ways[i] );

			if( round < 0 )
			{
				// the ways meant to be used have to give the same picture
				if( i == 0 )
					right = R_PictureSum();
				else if( !( ways[i].flags & ~WAY_L2 ))
					ms.wrong += R_PictureSum() != right;
				continue;
			}
			sums[i] += t;
			best[i] = round ? Q_min( best[i], t ) : t;
			ms.busy[i] += (double)atomic_load( &ms.spent ) / MEASURE_ROUNDS;
			for( int j = 0; j < NUM_COUNTS; j++ )
				ms.counts[i][j] += (double)atomic_load( &ms.count[j] ) / MEASURE_ROUNDS;
		}
	}
	for( int i = 0; i < ARRAYSIZE( ways ); i++ )
	{
		ms.ms[i] += sums[i] / MEASURE_ROUNDS * 1e3;
		ms.best[i] += best[i] * 1e3;
	}
	ms.places++;
	Mem_Free( ordinary );
	R_MeasuredTable();

	// and the frame as it should be
	atomic_store( &q->next, 0 );
	R_WakeHelpers( R_DrawStrips, q );
	R_DrawStrips( q );
	R_WaitHelpers();
}

static void R_Measure_f( void )
{
	ms.wanted = true;
}
