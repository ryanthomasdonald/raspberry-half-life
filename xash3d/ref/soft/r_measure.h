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
	WAY_NOPICTURE = 1,  // into one line, over and over: to the cache
	WAY_NODEPTH   = 2,
	WAY_BYLINE    = 4,  // into that line, and then all of it to the picture
	WAY_DEPTHLINE = 8,  // the same for the depth
	WAY_PASSING   = 16, // stnp: "don't keep it in the cache"
	WAY_CLAIM     = 32, // dc zva: "don't fetch it, I write all of it"
	WAY_DEPTHLAST = 64, // of a strip, after its picture
};

typedef struct
{
	const char *name;
	int        cores;
	uint       flags;
} way_t;

static const way_t ways[] =
{
	{ "as it is", 4 },
	{ "on 3 cores", 3 },
	{ "without depth", 4, WAY_NODEPTH },
	{ "no depth or picture", 4, WAY_NODEPTH|WAY_NOPICTURE },
	{ "depth last", 4, WAY_DEPTHLAST },
	{ "passing", 4, WAY_PASSING },
	{ "claimed", 4, WAY_CLAIM },
	{ "line", 4, WAY_BYLINE },
	{ "line, passing", 4, WAY_BYLINE|WAY_PASSING },
	{ "line, claimed", 4, WAY_BYLINE|WAY_CLAIM },
	{ "both lines", 4, WAY_BYLINE|WAY_DEPTHLINE },
	{ "both, passing", 4, WAY_BYLINE|WAY_DEPTHLINE|WAY_PASSING },
	{ "both, claimed", 4, WAY_BYLINE|WAY_DEPTHLINE|WAY_CLAIM },
	{ "no depth, passing", 4, WAY_NODEPTH|WAY_PASSING },
	{ "no depth, claimed", 4, WAY_NODEPTH|WAY_CLAIM },
	{ "no depth, line", 4, WAY_NODEPTH|WAY_BYLINE },
	{ "no depth, line, pass", 4, WAY_NODEPTH|WAY_BYLINE|WAY_PASSING },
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
static qboolean R_CanClaim( void )
{
	static int size;

	if( !size )
	{
		uint64_t id;

		__asm__( "mrs %0, dczid_el0" : "=r"( id ));
		size = ( id & 0x1F ) == 4 ? 64 : -1;
	}
	return size == 64;
}

static inline __attribute__(( always_inline )) void R_Pass32( void *to, uint8x16_t a, uint8x16_t b )
{
	__asm__ volatile( "stnp %q1, %q2, [%0]" : : "r"( to ), "w"( a ), "w"( b ) : "memory" );
}

// R_SolidSpan, that writes otherwise
static inline __attribute__(( always_inline )) void R_WayLoop( const spancmd_t *c, const spanitem_t *span, pixel_t *pdest, const qboolean passing, const qboolean claim )
{
	static const int32x4_t iota = { 0, 1, 2, 3 };
	const pixel_t     *texture = c->texture, *end = pdest + span->count;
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
		if( claim )
		{
			const uintptr_t line = ((uintptr_t)pdest + 63 ) & ~(uintptr_t)63;

			if( line < (uintptr_t)( pdest + 8 ) && line + 64 <= (uintptr_t)end )
				__asm__ volatile( "dc zva, %0" : : "r"( line ) : "memory" );
		}

		stdivz = vadd_f32( stdivz, step8 );
		zi += zi8;

		int32x2_t next = vadd_s32( vcvt_s32_f32( vmul_n_f32( stdivz, (float)0x10000 / zi )), adjust );
		next = vmax_s32( vmin_s32( next, most ), least );

		const int32x2_t ststep = vshr_n_s32( vsub_s32( next, st ), 3 );
		SPAN_PLACES( ststep );
		st = vadd_s32( st, vshl_n_s32( ststep, 3 ));

		const uint64_t x0 = vgetq_lane_u64( lo, 0 ), x1 = vgetq_lane_u64( lo, 1 );
		const uint64_t x2 = vgetq_lane_u64( hi, 0 ), x3 = vgetq_lane_u64( hi, 1 );

		if( passing )
		{
			uint32x4_t a = vdupq_n_u32( texture[(uint32_t)x0] ), b = vdupq_n_u32( texture[(uint32_t)x2] );

			a = vld1q_lane_u32( &texture[x0 >> 32], a, 1 );
			b = vld1q_lane_u32( &texture[x2 >> 32], b, 1 );
			a = vld1q_lane_u32( &texture[(uint32_t)x1], a, 2 );
			b = vld1q_lane_u32( &texture[(uint32_t)x3], b, 2 );
			a = vld1q_lane_u32( &texture[x1 >> 32], a, 3 );
			b = vld1q_lane_u32( &texture[x3 >> 32], b, 3 );
			R_Pass32( pdest, vreinterpretq_u8_u32( a ), vreinterpretq_u8_u32( b ));
			continue;
		}

		const pixel_t p0 = texture[(uint32_t)x0], p1 = texture[x0 >> 32], p2 = texture[(uint32_t)x1], p3 = texture[x1 >> 32];
		const pixel_t p4 = texture[(uint32_t)x2], p5 = texture[x2 >> 32], p6 = texture[(uint32_t)x3], p7 = texture[x3 >> 32];
		pdest[0] = p0; pdest[1] = p1; pdest[2] = p2; pdest[3] = p3;
		pdest[4] = p4; pdest[5] = p5; pdest[6] = p6; pdest[7] = p7;
	}
	R_SolidEnd( c, pdest, count, st, stdivz, zi );
}

static void R_WaySpan( uint flags, const spancmd_t *c, const spanitem_t *span, pixel_t *pdest )
{
	if( flags & WAY_BYLINE )
		R_WayLoop( c, span, pdest, false, false );
	else if( flags & WAY_PASSING )
		R_WayLoop( c, span, pdest, true, false );
	else if( flags & WAY_CLAIM && R_CanClaim( ))
		R_WayLoop( c, span, pdest, false, true );
	else R_WayLoop( c, span, pdest, false, false );
}

// from the cache to where it belongs, 64 bytes at a time
static void R_WayCopy( uint flags, void *to, const void *from, int bytes )
{
	byte *d = to;
	const byte *s = from;
	const int first = Q_min( bytes, (int)( -(uintptr_t)d & 63 ));

	memcpy( d, s, first );
	d += first; s += first; bytes -= first;
	for( ; bytes >= 64; bytes -= 64, d += 64, s += 64 )
	{
		const uint8x16_t a = vld1q_u8( s ), b = vld1q_u8( s + 16 ), e = vld1q_u8( s + 32 ), f = vld1q_u8( s + 48 );

		if( flags & WAY_PASSING )
		{
			R_Pass32( d, a, b );
			R_Pass32( d + 32, e, f );
			continue;
		}
		if( flags & WAY_CLAIM && R_CanClaim( ))
			__asm__ volatile( "dc zva, %0" : : "r"( d ) : "memory" );
		__asm__ volatile( "stp %q1, %q2, [%0]\n\tstp %q3, %q4, [%0, #32]" : : "r"( d ), "w"( a ), "w"( b ), "w"( e ), "w"( f ) : "memory" );
	}
	memcpy( d, s, bytes );
}
#else
static void R_WaySpan( uint flags, const spancmd_t *c, const spanitem_t *span, pixel_t *pdest )
{
	const spanitem_t *s = span;
	pixel_t *const was = d_viewbuffer;

	R_SolidSpan( c, s ); // (a PC: only to try the rest of this)
	if( pdest != was + r_screenwidth * s->v + s->u )
		memcpy( pdest, was + r_screenwidth * s->v + s->u, s->count * sizeof( pixel_t ));
}

static void R_WayCopy( uint flags, void *to, const void *from, int bytes )
{
	memcpy( to, from, bytes );
}
#endif

// spans of a line that touch each other: r up to end
static void R_WayRun( const spanqueue_t *q, uint flags, const spanitem_t *r, const spanitem_t *end )
{
	static __thread pixel_t line[2048] __attribute__(( aligned( 64 )));
	static __thread short   depths[2048] __attribute__(( aligned( 64 )));
	const int u = r->u, v = r->v, count = end[-1].u + end[-1].count - u;
	pixel_t   *pdest = d_viewbuffer + r_screenwidth * v;
	short     *pz = d_pzbuffer + d_zwidth * v;

	for( const spanitem_t *s = r; s < end; s++ )
	{
		const spancmd_t *c = &q->cmds[q->worldcmds[s->cmd]];

		if( flags & WAY_DEPTHLINE )
		{
			const float zi = c->ziorigin + (float)v * c->zistepv + (float)s->u * c->zistepu;

			R_DepthRow( depths + s->u, zi, c->zistepu, 0, s->count );
		}
		else if( !( flags & ( WAY_NODEPTH|WAY_DEPTHLAST )))
			R_SpanDepth( c, s );
		R_WaySpan( flags, c, s, ( flags & ( WAY_BYLINE|WAY_NOPICTURE ) ? line : pdest ) + s->u );
	}
	if( flags & WAY_BYLINE )
		R_WayCopy( flags, pdest + u, line + u, count * sizeof( pixel_t ));
	if( flags & WAY_DEPTHLINE )
		R_WayCopy( flags, pz + u, depths + u, count * sizeof( short ));
}

static void R_WayStrips( void *arg )
{
	const spanqueue_t *q = ms.q;
	const way_t *way = ms.way;
	const int numstrips = ( vid.height + ( 1 << STRIP_SHIFT ) - 1 ) >> STRIP_SHIFT;
	uint64_t before[NUM_COUNTS], after[NUM_COUNTS];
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
		const spanitem_t *first = &w->items[w->strips[strip]], *end = &w->items[w->strips[strip + 1]], *next;

		for( const spanitem_t *r = first; r < end; r = next )
		{
			const int cmd = q->worldcmds[r->cmd];

			next = r + 1;
			if( cmd < 0 )
				continue;
			if( q->cmds[cmd].style != SPAN_SOLID )
			{
				if( q->cmds[cmd].style == SPAN_SKY )
				{
					R_SkyDepth( r, 0, r->count );
					R_DrawSkySpan( q, r );
				}
				else R_DrawSurfaceSpan( &q->cmds[cmd], r, true );
				continue;
			}
			while( next < end && next->v == r->v && next->u == next[-1].u + next[-1].count
				&& q->worldcmds[next->cmd] >= 0 && q->cmds[q->worldcmds[next->cmd]].style == SPAN_SOLID )
				next++;
			R_WayRun( q, way->flags, r, next );
		}
		for( const spanitem_t *r = first; r < end && way->flags & WAY_DEPTHLAST; r++ )
		{
			const int cmd = q->worldcmds[r->cmd];

			if( cmd >= 0 && q->cmds[cmd].style == SPAN_SOLID )
				R_SpanDepth( &q->cmds[cmd], r );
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
			sum = ( sum ^ ( d_viewbuffer[v * r_screenwidth + u] & 0xFFFFFF ) ^ (uint64_t)(word)d_pzbuffer[v * d_zwidth + u] << 32 ) * 1099511628211ull;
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
	SAY( "%-20s %6s %6s %6s %6s %6s | of 1000 pixels: %5s %5s %5s %5s %5s\n", "", "ms", "best", "ns", "cycles", "instr", "L1", "L2", "out", "tlb", "bus" );
	for( int i = 0; i < ARRAYSIZE( ways ); i++ )
	{
		const double *n = ms.counts[i], k = 1000.0 / pixels;

		SAY( "%-20s %6.2f %6.2f %6.2f %6.1f %6.1f |                 %5.0f %5.0f %5.0f %5.1f %5.0f\n", ways[i].name, ms.ms[i] / places, ms.best[i] / places,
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
	uint64_t right = 0;

	if( !ms.wanted || !q->numworld )
		return;
	ms.wanted = false;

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
			if( round < 0 ) // (each has to write all of it)
			{
				for( int v = 0; v < vid.height; v++ )
				{
					memset( d_viewbuffer + v * r_screenwidth, 0x55, vid.width * sizeof( pixel_t ));
					memset( d_pzbuffer + v * d_zwidth, 0x55, vid.width * sizeof( short ));
				}
			}
			const double t = R_RunWay( &ways[i] );

			if( round < 0 )
			{
				// the ways meant to be used have to give the same picture
				if( i == 0 )
					right = R_PictureSum();
				else if( !( ways[i].flags & ( WAY_NOPICTURE|WAY_NODEPTH )))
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
	R_MeasuredTable();

	// and the frame as it should be
	memset( world.known, 0, sizeof( world.known ));
	atomic_store( &q->next, 0 );
	R_WakeHelpers( R_DrawStrips, q );
	R_DrawStrips( q );
	R_WaitHelpers();
}

static void R_Measure_f( void )
{
	ms.wanted = true;
}
