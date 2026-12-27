/*
Copyright (C) 1997-2001 Id Software, Inc.

This program is free software; you can redistribute it and/or
modify it under the terms of the GNU General Public License
as published by the Free Software Foundation; either version 2
of the License, or (at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.

See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; if not, write to the Free Software
Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.

*/
// d_scan.c
//
// Portable C scan-level rasterization code, all pixel depths.

#include "r_local.h"

static const int kernel[2][2][2] =
{
	{
		{16384, 0},
		{49152, 32768}
	}
	,
	{
		{32768, 49152},
		{0, 16384}
	}
};
#ifndef DISABLE_TEXFILTER
#define SW_TEXFILT ( sw_texfilt.value == 1.0f )
#else
#define SW_TEXFILT 0
#endif

/*
=============
D_DrawSpans16

  FIXME: actually make this subdivide by 16 instead of 8!!!
=============
*/
void D_DrawSpans16( espan_t *pspan )
{
	int       count, spancount;
	pixel_t   *pbase, *pdest;
	fixed16_t s, t, snext, tnext, sstep, tstep;
	float     sdivz, tdivz, zi, z, du, dv, spancountminus1;
	float     sdivz8stepu, tdivz8stepu, zi8stepu;

	sstep = 0; // keep compiler happy
	tstep = 0; // ditto

	pbase = cacheblock;

	sdivz8stepu = d_sdivzstepu * 8;
	tdivz8stepu = d_tdivzstepu * 8;
	zi8stepu = d_zistepu * 8;

	do
	{
		pdest = ( d_viewbuffer
			  + ( r_screenwidth * pspan->v ) + pspan->u );

		count = pspan->count;

		// calculate the initial s/z, t/z, 1/z, s, and t and clamp
		du = (float)pspan->u;
		dv = (float)pspan->v;

		sdivz = d_sdivzorigin + dv * d_sdivzstepv + du * d_sdivzstepu;
		tdivz = d_tdivzorigin + dv * d_tdivzstepv + du * d_tdivzstepu;
		zi = d_ziorigin + dv * d_zistepv + du * d_zistepu;
		z = (float)0x10000 / zi; // prescale to 16.16 fixed-point

		s = (int)( sdivz * z ) + sadjust;
		if( s > bbextents )
			s = bbextents;
		else if( s < 0 )
			s = 0;

		t = (int)( tdivz * z ) + tadjust;
		if( t > bbextentt )
			t = bbextentt;
		else if( t < 0 )
			t = 0;

		do
		{
			// calculate s and t at the far end of the span
			if( count >= 8 )
				spancount = 8;
			else
				spancount = count;

			count -= spancount;

			if( count )
			{
				// calculate s/z, t/z, zi->fixed s and t at far end of span,
				// calculate s and t steps across span by shifting
				sdivz += sdivz8stepu;
				tdivz += tdivz8stepu;
				zi += zi8stepu;
				z = (float)0x10000 / zi; // prescale to 16.16 fixed-point

				snext = (int)( sdivz * z ) + sadjust;
				if( snext > bbextents )
					snext = bbextents;
				else if( snext < 8 )
					snext = 8; // prevent round-off error on <0 steps from
				//  from causing overstepping & running off the
				//  edge of the texture

				tnext = (int)( tdivz * z ) + tadjust;
				if( tnext > bbextentt )
					tnext = bbextentt;
				else if( tnext < 8 )
					tnext = 8; // guard against round-off error on <0 steps

				sstep = ( snext - s ) >> 3;
				tstep = ( tnext - t ) >> 3;
			}
			else
			{
				// calculate s/z, t/z, zi->fixed s and t at last pixel in span (so
				// can't step off polygon), clamp, calculate s and t steps across
				// span by division, biasing steps low so we don't run off the
				// texture
				spancountminus1 = (float)( spancount - 1 );
				sdivz += d_sdivzstepu * spancountminus1;
				tdivz += d_tdivzstepu * spancountminus1;
				zi += d_zistepu * spancountminus1;
				z = (float)0x10000 / zi; // prescale to 16.16 fixed-point
				snext = (int)( sdivz * z ) + sadjust;
				if( snext > bbextents )
					snext = bbextents;
				else if( snext < 8 )
					snext = 8; // prevent round-off error on <0 steps from
				//  from causing overstepping & running off the
				//  edge of the texture

				tnext = (int)( tdivz * z ) + tadjust;
				if( tnext > bbextentt )
					tnext = bbextentt;
				else if( tnext < 8 )
					tnext = 8; // guard against round-off error on <0 steps

				if( spancount > 1 )
				{
					sstep = ( snext - s ) / ( spancount - 1 );
					tstep = ( tnext - t ) / ( spancount - 1 );
				}
			}


			// Drawing phrase
			if( !SW_TEXFILT )
			{
				do
				{
					*pdest++ = *( pbase + ( s >> 16 ) + ( t >> 16 ) * cachewidth );
					s += sstep;
					t += tstep;
				}
				while( --spancount > 0 );
			}
			else
			{
				do
				{
					int idiths = s;
					int iditht = t;

					int X = ( pspan->u + spancount ) & 1;
					int Y = ( pspan->v ) & 1;

					// Using the kernel
					idiths += kernel[X][Y][0];
					iditht += kernel[X][Y][1];

					idiths = idiths >> 16;
					idiths = idiths ? idiths - 1 : idiths;


					iditht = iditht >> 16;
					iditht = iditht ? iditht - 1 : iditht;


					*pdest++ = *( pbase + idiths + iditht * cachewidth );
					s += sstep;
					t += tstep;
				}
				while( --spancount > 0 );
			}


		}
		while( count > 0 );

	}
	while(( pspan = pspan->pnext ) != NULL );
}


/*
=============
D_DrawZSpans
=============
*/
void D_DrawZSpans( espan_t *pspan )
{
// FIXME: check for clamping/range problems
// we count on FP exceptions being turned off to avoid range problems
	int izistep = (int)( d_zistepu * 0x8000 * 0x10000 );

	do
	{
		short *pdest = d_pzbuffer + ( d_zwidth * pspan->v ) + pspan->u;

		int count = pspan->count;

		// calculate the initial 1/z
		float du = (float)pspan->u;
		float dv = (float)pspan->v;

		float zi = d_ziorigin + dv * d_zistepv + du * d_zistepu;
		// we count on FP exceptions being turned off to avoid range problems
		int   izi = (int)( zi * 0x8000 * 0x10000 );

		if((uintptr_t)pdest & 0x02 )
		{
			*pdest++ = (short)( izi >> 16 );
			izi += izistep;
			count--;
		}

		int doublecount;
		if(( doublecount = count >> 1 ) > 0 )
		{
			do
			{
				unsigned ltemp = izi >> 16;
				izi += izistep;
				ltemp |= izi & 0xFFFF0000;
				izi += izistep;
				*(int *)pdest = ltemp;
				pdest += 2;
			}
			while( --doublecount > 0 );
		}

		if( count & 1 )
			*pdest = (short)( izi >> 16 );

	}
	while(( pspan = pspan->pnext ) != NULL );
}

