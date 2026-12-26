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
// d_polyset.c: routines for drawing sets of polygons sharing the same
// texture (used for Alias models)

#include "r_local.h"

// TODO: put in span spilling to shrink list size
// !!! if this is changed, it must be changed in d_polysa.s too !!!
#define DPS_MAXSPANS MAXHEIGHT + 1
// 1 extra for spanpackage that marks end

typedef struct
{
	int isflattop;
	int numleftedges;
	int *pleftedgevert0;
	int *pleftedgevert1;
	int *pleftedgevert2;
	int numrightedges;
	int *prightedgevert0;
	int *prightedgevert1;
	int *prightedgevert2;
} edgetable;

aliastriangleparms_t aliastriangleparms;

static int r_p0[6], r_p1[6], r_p2[6];
static int d_xdenom;
static edgetable *pedgetable;
static edgetable edgetables[12] = {
	{0, 1, r_p0, r_p2, NULL, 2, r_p0, r_p1, r_p2 },
	{0, 2, r_p1, r_p0, r_p2, 1, r_p1, r_p2, NULL},
	{1, 1, r_p0, r_p2, NULL, 1, r_p1, r_p2, NULL},
	{0, 1, r_p1, r_p0, NULL, 2, r_p1, r_p2, r_p0 },
	{0, 2, r_p0, r_p2, r_p1, 1, r_p0, r_p1, NULL},
	{0, 1, r_p2, r_p1, NULL, 1, r_p2, r_p0, NULL},
	{0, 1, r_p2, r_p1, NULL, 2, r_p2, r_p0, r_p1 },
	{0, 2, r_p2, r_p1, r_p0, 1, r_p2, r_p0, NULL},
	{0, 1, r_p1, r_p0, NULL, 1, r_p1, r_p2, NULL},
	{1, 1, r_p2, r_p1, NULL, 1, r_p0, r_p1, NULL},
	{1, 1, r_p1, r_p0, NULL, 1, r_p2, r_p0, NULL},
	{0, 1, r_p0, r_p2, NULL, 1, r_p0, r_p1, NULL},
};

static int a_sstepxfrac, a_tstepxfrac, r_lstepx, a_ststepxwhole;
static int r_sstepx, r_tstepx, r_lstepy, r_sstepy, r_tstepy;
static int r_zistepx, r_zistepy;
static int d_aspancount, d_countextrastep;

static spanpackage_t *a_spans;
static spanpackage_t *d_pedgespanpackage;
static int ystart;
static pixel_t *d_pdest, *d_ptex;
static short *d_pz;
static int d_sfrac, d_tfrac, d_light, d_zi;
static int d_ptexextrastep, d_sfracextrastep;
static int d_tfracextrastep, d_lightextrastep, d_pdestextrastep;
static int d_lightbasestep, d_pdestbasestep, d_ptexbasestep;
static int d_sfracbasestep, d_tfracbasestep;
static int d_ziextrastep, d_zibasestep;
static int d_pzextrastep, d_pzbasestep;

static int    ubasestep, errorterm, erroradjustup, erroradjustdown;

typedef struct
{
	int quotient;
	int remainder;
} adivtab_t;

static const adivtab_t adivtab[32 * 32] = {
#include "adivtab.h"
};

static pixel_t *skinend;

void (*d_pdrawspans)( spanpackage_t *pspanpackage );

static void R_PolysetStub( spanpackage_t *pspanpackage )
{

}

/*
================
R_PolysetSetEdgeTable
================
*/
static void R_PolysetSetEdgeTable( void )
{
	int edgetableindex = 0; // assume the vertices are already in
	//  top to bottom order

//
// determine which edges are right & left, and the order in which
// to rasterize them
//
	if( r_p0[1] >= r_p1[1] )
	{
		if( r_p0[1] == r_p1[1] )
		{
			if( r_p0[1] < r_p2[1] )
				pedgetable = &edgetables[2];
			else
				pedgetable = &edgetables[5];

			return;
		}
		else
		{
			edgetableindex = 1;
		}
	}

	if( r_p0[1] == r_p2[1] )
	{
		if( edgetableindex )
			pedgetable = &edgetables[8];
		else
			pedgetable = &edgetables[9];

		return;
	}
	else if( r_p1[1] == r_p2[1] )
	{
		if( edgetableindex )
			pedgetable = &edgetables[10];
		else
			pedgetable = &edgetables[11];

		return;
	}

	if( r_p0[1] > r_p2[1] )
		edgetableindex += 2;

	if( r_p1[1] > r_p2[1] )
		edgetableindex += 4;

	pedgetable = &edgetables[edgetableindex];
}

/*
===================
R_PolysetScanLeftEdge_C
====================
*/
static qboolean R_PolysetScanLeftEdge_C( int height )
{
	do
	{
		d_pedgespanpackage->pdest = d_pdest;
		d_pedgespanpackage->pz = d_pz;
		d_pedgespanpackage->count = d_aspancount;
		d_pedgespanpackage->ptex = d_ptex;

		d_pedgespanpackage->sfrac = d_sfrac;
		d_pedgespanpackage->tfrac = d_tfrac;

		// FIXME: need to clamp l, s, t, at both ends?
		d_pedgespanpackage->light = d_light;
		d_pedgespanpackage->zi = d_zi;

		d_pedgespanpackage++;

		errorterm += erroradjustup;
		if( errorterm >= 0 )
		{
			d_pdest += d_pdestextrastep;
			d_pz += d_pzextrastep;
			d_aspancount += d_countextrastep;
			d_ptex += d_ptexextrastep;
			d_sfrac += d_sfracextrastep;
			d_ptex += d_sfrac >> 16;


			d_sfrac &= 0xFFFF;
			d_tfrac += d_tfracextrastep;
			if( d_tfrac & 0x10000 )
			{
				d_ptex += r_affinetridesc.skinwidth;
				d_tfrac &= 0xFFFF;
			}
			d_light += d_lightextrastep;
			d_zi += d_ziextrastep;
			errorterm -= erroradjustdown;
		}
		else
		{
			d_pdest += d_pdestbasestep;
			d_pz += d_pzbasestep;
			d_aspancount += ubasestep;
			d_ptex += d_ptexbasestep;
			d_sfrac += d_sfracbasestep;
			d_ptex += d_sfrac >> 16;
			d_sfrac &= 0xFFFF;
			d_tfrac += d_tfracbasestep;
			if( d_tfrac & 0x10000 )
			{
				d_ptex += r_affinetridesc.skinwidth;
				d_tfrac &= 0xFFFF;
			}
			d_light += d_lightbasestep;
			d_zi += d_zibasestep;
		}
	}
	while( --height );
	return true;
}

/*
===================
FloorDivMod

Returns mathematically correct (floor-based) quotient and remainder for
numer and denom, both of which should contain no fractional part. The
quotient must fit in 32 bits.
FIXME: GET RID OF THIS! (FloorDivMod)
====================
*/
static void FloorDivMod( float numer, float denom, int *quotient, int *rem )
{
	int   q, r;
	float x;

	if( numer >= 0.0f )
	{
		x = floor( numer / denom );
		q = (int)x;
		r = (int)floor( numer - ( x * denom ));
	}
	else
	{
		//
		// perform operations with positive values, and fix mod to make floor-based
		//
		x = floor( -numer / denom );
		q = -(int)x;
		r = (int)floor( -numer - ( x * denom ));
		if( r != 0 )
		{
			q--;
			r = (int)denom - r;
		}
	}

	if( q > INT_MAX / 2 || q < INT_MIN / 2 )
	{
		d_pdrawspans = R_PolysetStub;
		gEngfuncs.Con_Printf( S_ERROR "%s: q overflow!\n", __func__ );
		q = 1;
	}

	if( r > INT_MAX / 2 || r < INT_MIN / 2 )
	{
		d_pdrawspans = R_PolysetStub;
		gEngfuncs.Con_Printf( S_ERROR "%s: r overflow!\n", __func__ );
		r = 1;
	}

	*quotient = q;
	*rem = r;
}

/*
===================
R_PolysetSetUpForLineScan
====================
*/
static void R_PolysetSetUpForLineScan( fixed8_t startvertu, fixed8_t startvertv, fixed8_t endvertu, fixed8_t endvertv )
{
	float     dm, dn;
	int       tm, tn;
	;

// TODO: implement x86 version

	errorterm = -1;

	tm = endvertu - startvertu;
	tn = endvertv - startvertv;

	if((( tm <= 16 ) && ( tm >= -15 ))
	   && (( tn <= 16 ) && ( tn >= -15 )))
	{
		const adivtab_t *ptemp = &adivtab[(( tm + 15 ) << 5 ) + ( tn + 15 )];
		ubasestep = ptemp->quotient;
		erroradjustup = ptemp->remainder;
		erroradjustdown = tn;
	}
	else
	{
		dm = tm;
		dn = tn;

		FloorDivMod( dm, dn, &ubasestep, &erroradjustup );

		erroradjustdown = dn;
	}
}

/*
================
R_PolysetCalcGradients
================
*/
static qboolean R_PolysetCalcGradients( int skinwidth )
{
	float xstepdenominv, ystepdenominv, t0, t1;
	float p01_minus_p21, p11_minus_p21, p00_minus_p20, p10_minus_p20;

	p00_minus_p20 = r_p0[0] - r_p2[0];
	p01_minus_p21 = r_p0[1] - r_p2[1];
	p10_minus_p20 = r_p1[0] - r_p2[0];
	p11_minus_p21 = r_p1[1] - r_p2[1];

	/*printf("gradients for triangle\n");
	printf("%d %d %d %d %d %d\n" ,  r_p0[0], r_p0[1], r_p0[2] >> 16, r_p0[3] >> 16, r_p0[4], r_p0[5]);
	printf("%d %d %d %d %d %d\n" ,  r_p1[0], r_p1[1], r_p1[2] >> 16, r_p1[3] >> 16, r_p1[4], r_p1[5]);
	printf("%d %d %d %d %d %d\n\n", r_p2[0], r_p2[1], r_p2[2] >> 16, r_p2[3] >> 16, r_p2[4], r_p2[5]);
	*/
	xstepdenominv = 1.0f / (float)d_xdenom;

	ystepdenominv = -xstepdenominv;

// ceil () for light so positive steps are exaggerated, negative steps
// diminished,  pushing us away from underflow toward overflow. Underflow is
// very visible, overflow is very unlikely, because of ambient lighting
	t0 = r_p0[4] - r_p2[4];
	t1 = r_p1[4] - r_p2[4];
	r_lstepx = (int)
		   ceil(( t1 * p01_minus_p21 - t0 * p11_minus_p21 ) * xstepdenominv );
	r_lstepy = (int)
		   ceil(( t1 * p00_minus_p20 - t0 * p10_minus_p20 ) * ystepdenominv );

	t0 = r_p0[2] - r_p2[2];
	t1 = r_p1[2] - r_p2[2];
	r_sstepx = (int)(( t1 * p01_minus_p21 - t0 * p11_minus_p21 )
			 * xstepdenominv );
	r_sstepy = (int)(( t1 * p00_minus_p20 - t0 * p10_minus_p20 )
			 * ystepdenominv );

	t0 = r_p0[3] - r_p2[3];
	t1 = r_p1[3] - r_p2[3];
	r_tstepx = (int)(( t1 * p01_minus_p21 - t0 * p11_minus_p21 )
			 * xstepdenominv );
	r_tstepy = (int)(( t1 * p00_minus_p20 - t0 * p10_minus_p20 )
			 * ystepdenominv );

	t0 = r_p0[5] - r_p2[5];
	t1 = r_p1[5] - r_p2[5];
	r_zistepx = (int)(( t1 * p01_minus_p21 - t0 * p11_minus_p21 )
			  * xstepdenominv );
	r_zistepy = (int)(( t1 * p00_minus_p20 - t0 * p10_minus_p20 )
			  * ystepdenominv );

	{
		a_sstepxfrac = r_sstepx & 0xFFFF;
		a_tstepxfrac = r_tstepx & 0xFFFF;
	}

	a_ststepxwhole = skinwidth * ( r_tstepx >> 16 ) + ( r_sstepx >> 16 );

	skinend = (pixel_t *)r_affinetridesc.pskin + r_affinetridesc.skinwidth * r_affinetridesc.skinheight;
	return true;
}

/*
================
R_RasterizeAliasPolySmooth
================
*/
static void R_RasterizeAliasPolySmooth( void )
{
	int working_lstepx, originalcount;

	int *plefttop = pedgetable->pleftedgevert0;
	int *prighttop = pedgetable->prightedgevert0;

	int *pleftbottom = pedgetable->pleftedgevert1;
	int *prightbottom = pedgetable->prightedgevert1;

	int initialleftheight = pleftbottom[1] - plefttop[1];
	int initialrightheight = prightbottom[1] - prighttop[1];

//
// set the s, t, and light gradients, which are consistent across the triangle
// because being a triangle, things are affine
//
	if( !R_PolysetCalcGradients( r_affinetridesc.skinwidth ))
		return;
//
// rasterize the polygon
//

//
// scan out the top (and possibly only) part of the left edge
//
	d_pedgespanpackage = a_spans;

	ystart = plefttop[1];
	d_aspancount = plefttop[0] - prighttop[0];

	d_ptex = (pixel_t *)r_affinetridesc.pskin + ( plefttop[2] >> 16 )
		 + ( plefttop[3] >> 16 ) * r_affinetridesc.skinwidth;

	{
		d_sfrac = plefttop[2] & 0xFFFF;
		d_tfrac = plefttop[3] & 0xFFFF;
	}
	d_light = plefttop[4];
	d_zi = plefttop[5];

	d_pdest = (pixel_t *)d_viewbuffer
		  + ystart * r_screenwidth + plefttop[0];
	d_pz = d_pzbuffer + ystart * d_zwidth + plefttop[0];

	if( initialleftheight == 1 )
	{

		d_pedgespanpackage->pdest = d_pdest;
		d_pedgespanpackage->pz = d_pz;
		d_pedgespanpackage->count = d_aspancount;
		d_pedgespanpackage->ptex = d_ptex;

		d_pedgespanpackage->sfrac = d_sfrac;
		d_pedgespanpackage->tfrac = d_tfrac;

		// FIXME: need to clamp l, s, t, at both ends?
		d_pedgespanpackage->light = d_light;
		d_pedgespanpackage->zi = d_zi;
		d_pedgespanpackage++;
	}
	else
	{
		R_PolysetSetUpForLineScan( plefttop[0], plefttop[1],
					   pleftbottom[0], pleftbottom[1] );

		{
			d_pzbasestep = d_zwidth + ubasestep;
			d_pzextrastep = d_pzbasestep + 1;
		}

		d_pdestbasestep = r_screenwidth + ubasestep;
		d_pdestextrastep = d_pdestbasestep + 1;

		// TODO: can reuse partial expressions here

		// for negative steps in x along left edge, bias toward overflow rather than
		// underflow (sort of turning the floor () we did in the gradient calcs into
		// ceil (), but plus a little bit)
		if( ubasestep < 0 )
			working_lstepx = r_lstepx - 1;
		else
			working_lstepx = r_lstepx;

		d_countextrastep = ubasestep + 1;
		d_ptexbasestep = (( r_sstepy + r_sstepx * ubasestep ) >> 16 )
				 + (( r_tstepy + r_tstepx * ubasestep ) >> 16 )
				 * r_affinetridesc.skinwidth;
		{
			d_sfracbasestep = ( r_sstepy + r_sstepx * ubasestep ) & 0xFFFF;
			d_tfracbasestep = ( r_tstepy + r_tstepx * ubasestep ) & 0xFFFF;
		}
		d_lightbasestep = r_lstepy + working_lstepx * ubasestep;
		d_zibasestep = r_zistepy + r_zistepx * ubasestep;

		d_ptexextrastep = (( r_sstepy + r_sstepx * d_countextrastep ) >> 16 )
				  + (( r_tstepy + r_tstepx * d_countextrastep ) >> 16 )
				  * r_affinetridesc.skinwidth;
		{
			d_sfracextrastep = ( r_sstepy + r_sstepx * d_countextrastep ) & 0xFFFF;
			d_tfracextrastep = ( r_tstepy + r_tstepx * d_countextrastep ) & 0xFFFF;
		}
		d_lightextrastep = d_lightbasestep + working_lstepx;
		d_ziextrastep = d_zibasestep + r_zistepx;

		{
			if( !R_PolysetScanLeftEdge_C( initialleftheight ))
				return;
		}
	}

//
// scan out the bottom part of the left edge, if it exists
//
	if( pedgetable->numleftedges == 2 )
	{
		int height;

		plefttop = pleftbottom;
		pleftbottom = pedgetable->pleftedgevert2;

		height = pleftbottom[1] - plefttop[1];

// TODO: make this a function; modularize this function in general

		ystart = plefttop[1];
		d_aspancount = plefttop[0] - prighttop[0];
		d_ptex = (pixel_t *)r_affinetridesc.pskin + ( plefttop[2] >> 16 )
			 + ( plefttop[3] >> 16 ) * r_affinetridesc.skinwidth;

		d_sfrac = 0;
		d_tfrac = 0;
		d_light = plefttop[4];
		d_zi = plefttop[5];

		d_pdest = (pixel_t *)d_viewbuffer + ystart * r_screenwidth + plefttop[0];
		d_pz = d_pzbuffer + ystart * d_zwidth + plefttop[0];



		if( height == 1 )
		{
			d_pedgespanpackage->pdest = d_pdest;
			d_pedgespanpackage->pz = d_pz;
			d_pedgespanpackage->count = d_aspancount;
			d_pedgespanpackage->ptex = d_ptex;

			d_pedgespanpackage->sfrac = d_sfrac;
			d_pedgespanpackage->tfrac = d_tfrac;

			// FIXME: need to clamp l, s, t, at both ends?
			d_pedgespanpackage->light = d_light;
			d_pedgespanpackage->zi = d_zi;
			d_pedgespanpackage++;
		}
		else
		{
			R_PolysetSetUpForLineScan( plefttop[0], plefttop[1],
						   pleftbottom[0], pleftbottom[1] );

			d_pdestbasestep = r_screenwidth + ubasestep;
			d_pdestextrastep = d_pdestbasestep + 1;

			{
				d_pzbasestep = d_zwidth + ubasestep;
				d_pzextrastep = d_pzbasestep + 1;
			}

			if( ubasestep < 0 )
				working_lstepx = r_lstepx - 1;
			else
				working_lstepx = r_lstepx;

			d_countextrastep = ubasestep + 1;
			d_ptexbasestep = (( r_sstepy + r_sstepx * ubasestep ) >> 16 )
					 + (( r_tstepy + r_tstepx * ubasestep ) >> 16 )
					 * r_affinetridesc.skinwidth;
			{
				d_sfracbasestep = ( r_sstepy + r_sstepx * ubasestep ) & 0xFFFF;
				d_tfracbasestep = ( r_tstepy + r_tstepx * ubasestep ) & 0xFFFF;
			}
			d_lightbasestep = r_lstepy + working_lstepx * ubasestep;
			d_zibasestep = r_zistepy + r_zistepx * ubasestep;

			d_ptexextrastep = (( r_sstepy + r_sstepx * d_countextrastep ) >> 16 )
					  + (( r_tstepy + r_tstepx * d_countextrastep ) >> 16 )
					  * r_affinetridesc.skinwidth;
			{
				d_sfracextrastep = ( r_sstepy + r_sstepx * d_countextrastep ) & 0xFFFF;
				d_tfracextrastep = ( r_tstepy + r_tstepx * d_countextrastep ) & 0xFFFF;
			}
			d_lightextrastep = d_lightbasestep + working_lstepx;
			d_ziextrastep = d_zibasestep + r_zistepx;

			{
				if( !R_PolysetScanLeftEdge_C( height ))
					return;
			}
		}
	}

// scan out the top (and possibly only) part of the right edge, updating the
// count field
	d_pedgespanpackage = a_spans;

	R_PolysetSetUpForLineScan( prighttop[0], prighttop[1],
				   prightbottom[0], prightbottom[1] );
	d_aspancount = 0;
	d_countextrastep = ubasestep + 1;
	originalcount = a_spans[initialrightheight].count;
	a_spans[initialrightheight].count = -999999; // mark end of the spanpackages

	( *d_pdrawspans )( a_spans );

// scan out the bottom part of the right edge, if it exists
	if( pedgetable->numrightedges == 2 )
	{
		int height;
		spanpackage_t *pstart;

		pstart = a_spans + initialrightheight;
		pstart->count = originalcount;

		d_aspancount = prightbottom[0] - prighttop[0];

		prighttop = prightbottom;
		prightbottom = pedgetable->prightedgevert2;

		height = prightbottom[1] - prighttop[1];

		R_PolysetSetUpForLineScan( prighttop[0], prighttop[1],
					   prightbottom[0], prightbottom[1] );

		d_countextrastep = ubasestep + 1;
		a_spans[initialrightheight + height].count = -999999;
		// mark end of the spanpackages
		( *d_pdrawspans )( pstart );
	}
}

/*
================
R_DrawTriangle
================
*/
void R_DrawTriangle( void )
{
	spanpackage_t spans[DPS_MAXSPANS];

	/*
	d_xdenom = ( aliastriangleparms.a->v[1] - aliastriangleparms.b->v[1] ) * ( aliastriangleparms.a->v[0] - aliastriangleparms.c->v[0] ) -
			   ( aliastriangleparms.a->v[0] - aliastriangleparms.b->v[0] ) * ( aliastriangleparms.a->v[1] - aliastriangleparms.c->v[1] );
	*/

	int dv0_ab = aliastriangleparms.a->u - aliastriangleparms.b->u;
	int dv1_ab = aliastriangleparms.a->v - aliastriangleparms.b->v;

	if( !( dv0_ab | dv1_ab ))
		return;

	int dv0_ac = aliastriangleparms.a->u - aliastriangleparms.c->u;
	int dv1_ac = aliastriangleparms.a->v - aliastriangleparms.c->v;

	if( !( dv0_ac | dv1_ac ))
		return;

	d_xdenom = ( dv0_ac * dv1_ab ) - ( dv0_ab * dv1_ac );

	if( d_xdenom < 0 )
	{
		a_spans = spans;

		r_p0[0] = aliastriangleparms.a->u;  // u
		r_p0[1] = aliastriangleparms.a->v;  // v
		r_p0[2] = aliastriangleparms.a->s;  // s
		r_p0[3] = aliastriangleparms.a->t;  // t
		r_p0[4] = aliastriangleparms.a->l;  // light
		r_p0[5] = aliastriangleparms.a->zi; // iz

		r_p1[0] = aliastriangleparms.b->u;
		r_p1[1] = aliastriangleparms.b->v;
		r_p1[2] = aliastriangleparms.b->s;
		r_p1[3] = aliastriangleparms.b->t;
		r_p1[4] = aliastriangleparms.b->l;
		r_p1[5] = aliastriangleparms.b->zi;

		r_p2[0] = aliastriangleparms.c->u;
		r_p2[1] = aliastriangleparms.c->v;
		r_p2[2] = aliastriangleparms.c->s;
		r_p2[3] = aliastriangleparms.c->t;
		r_p2[4] = aliastriangleparms.c->l;
		r_p2[5] = aliastriangleparms.c->zi;

		R_PolysetSetEdgeTable();
		R_RasterizeAliasPolySmooth();
	}
}

static inline qboolean R_PolysetCheckBounds( const pixel_t *lptex, int lsfrac, int ltfrac, int lcount )
{
	const pixel_t *start = r_affinetridesc.pskin;
	const pixel_t *end = skinend;

	// span is linear, so only need to check first and last
	if( lptex - start < 0 || lptex - end >= 0 )
		return false;

	if( !( --lcount ))
		return true;

	lptex = lptex + a_ststepxwhole * lcount + (( lsfrac + ( a_sstepxfrac * lcount )) >> 16 ) + (( ltfrac + ( a_tstepxfrac * lcount )) >> 16 ) * r_affinetridesc.skinwidth;

	return lptex - start >= 0 && lptex - end < 0;
}

/*
================
R_PolysetSpans

A triangle's lines, in one of the ways below (each its own function, so that the
choice isn't made at every pixel)
================
*/
typedef enum
{
	PS_FILL,             // opaque, and into the depth buffer
	PS_BLENDED,          // the colour's alpha
	PS_TEXTURE_BLENDED,  // the texture's alpha (in 2D the colour's too)
	PS_ADDITIVE,
	PS_TEXTURE_ADDITIVE, // by the texture's alpha
	PS_GLOW,             // additive, in front of everything
	PS_ENTITY_BLENDED,   // the entity's alpha, no light
} polyset_style_t;

static inline __attribute__(( always_inline )) void R_PolysetSpans( spanpackage_t *pspanpackage, const polyset_style_t style )
{
	const uint tintr = vid.tint[0], tintg = vid.tint[1], tintb = vid.tint[2];
	const int  zistep = r_zistepx, lstep = r_lstepx;
	const int  sfracstep = a_sstepxfrac, tfracstep = a_tstepxfrac, texstep = a_ststepxwhole;
	const int  skinwidth = r_affinetridesc.skinwidth;
	const uint coloralpha = style == PS_ENTITY_BLENDED ? (uint)( bound( 0.0f, tr.blend, 1.0f ) * 255.0f )
		: ( style == PS_BLENDED || vid.is2d ) ? vid.alpha : 255;

	do
	{
		int lcount = d_aspancount - pspanpackage->count;

		errorterm += erroradjustup;
		if( errorterm >= 0 )
		{
			d_aspancount += d_countextrastep;
			errorterm -= erroradjustdown;
		}
		else
		{
			d_aspancount += ubasestep;
		}

		const spanpackage_t *p = pspanpackage++;

		if( lcount <= 0 || !R_PolysetCheckBounds( p->ptex, p->sfrac, p->tfrac, lcount ))
			continue;

		pixel_t       *lpdest = p->pdest;
		const pixel_t *lptex = p->ptex;
		short         *lpz = p->pz;
		int           lsfrac = p->sfrac, ltfrac = p->tfrac;
		int           llight = p->light, lzi = p->zi;

		do
		{
			const pixel_t texel = *lptex;

			if( PIXEL_A( texel ) && ( style == PS_GLOW || ( lzi >> 16 ) >= *lpz ))
			{
				const uint l = bound( 0, llight, LIGHT_FULL );

				if( style == PS_FILL )
				{
					*lpdest = PIXEL_LIT( texel, l * tintr >> 8, l * tintg >> 8, l * tintb >> 8 );
					*lpz = lzi >> 16;
				}
				else if( style == PS_ADDITIVE || style == PS_GLOW || style == PS_TEXTURE_ADDITIVE )
				{
					const uint a = style == PS_TEXTURE_ADDITIVE ? l * ( PIXEL_A( texel ) + 1 ) >> 8 : l;

					*lpdest = BLEND_ADD( PIXEL_LIT( texel, a * tintr >> 8, a * tintg >> 8, a * tintb >> 8 ), *lpdest );
				}
				else
				{
					const pixel_t src = style == PS_ENTITY_BLENDED ? texel : PIXEL_LIT( texel, l * tintr >> 8, l * tintg >> 8, l * tintb >> 8 );
					uint alpha = coloralpha;

					if( style == PS_TEXTURE_BLENDED )
						alpha = alpha == 255 ? PIXEL_A( texel ) : ( alpha * PIXEL_A( texel ) + 127 ) / 255;
					*lpdest = BLEND_ALPHA( alpha, src, *lpdest );
				}
			}
			lpdest++;
			lpz++;
			lzi += zistep;
			llight += lstep;
			lptex += texstep;
			lsfrac += sfracstep;
			lptex += lsfrac >> 16;
			lsfrac &= 0xFFFF;
			ltfrac += tfracstep;
			if( ltfrac & 0x10000 )
			{
				lptex += skinwidth;
				ltfrac &= 0xFFFF;
			}
		}
		while( --lcount );
	}
	while( pspanpackage->count != -999999 );
}

void R_PolysetFillSpans8( spanpackage_t *spans )
{
	R_PolysetSpans( spans, PS_FILL );
}

void R_PolysetDrawSpansBlended( spanpackage_t *spans )
{
	R_PolysetSpans( spans, PS_BLENDED );
}

void R_PolysetDrawSpansTextureBlended( spanpackage_t *spans )
{
	R_PolysetSpans( spans, PS_TEXTURE_BLENDED );
}

void R_PolysetDrawSpansAdditive( spanpackage_t *spans )
{
	R_PolysetSpans( spans, PS_ADDITIVE );
}

void R_PolysetDrawSpansTextureAdditive( spanpackage_t *spans )
{
	R_PolysetSpans( spans, PS_TEXTURE_ADDITIVE );
}

void R_PolysetDrawSpansGlow( spanpackage_t *spans )
{
	R_PolysetSpans( spans, PS_GLOW );
}

void R_PolysetDrawSpans8_33( spanpackage_t *spans )
{
	R_PolysetSpans( spans, PS_ENTITY_BLENDED );
}
