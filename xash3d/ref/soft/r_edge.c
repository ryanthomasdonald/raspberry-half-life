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
// r_edge.c

#include "r_local.h"

edge_t *auxedges;
edge_t *r_edges, *edge_p, *edge_max;

surf_t *surfaces, *surface_p, *surf_max;

// surfaces are generated in back to front order by the bsp, so if a surf
// pointer is greater than another one, it should be drawn in front
// surfaces[1] is the background, and is used as the active surface stack

edge_t       *newedges[MAXHEIGHT];

int          r_currentkey;

static int   miplevel;

float        scale_for_mip;

// FIXME: should go away
extern void R_RotateBmodel( void );
extern void R_TransformFrustum( void );

/*
==============
R_BeginEdgeFrame

An empty list of edges and surfaces, to be filled by R_RenderFace and
R_RenderBmodelFace, and then scanned by r_scan.c
==============
*/
void R_BeginEdgeFrame( void )
{
	edge_p = r_edges;
	edge_max = &r_edges[r_numallocatededges];

	surface_p = &surfaces[2]; // background is surface 1,
	//  surface 0 is a dummy
	surfaces[1].flags = 0;    // SURF_DRAWBACKGROUND;
	surfaces[1].msurf = NULL;
	surfaces[1].insubmodel = false;
	surfaces[1].d_ziorigin = surfaces[1].d_zistepu = surfaces[1].d_zistepv = 0.0f;

// put the background behind everything in the world
	surfaces[1].key = 0x7FFfFFFF;
	r_currentkey = 0;

	memset( &newedges[RI.vrect.y], 0, ( RI.vrectbottom - RI.vrect.y ) * sizeof( newedges[0] ));
}

/*
=========================================================================

SURFACE FILLING

=========================================================================
*/

msurface_t  *pface;
surfcache_t *pcurrentcache;
vec3_t      transformed_modelorg;
vec3_t      world_transformed_modelorg;
vec3_t      local_modelorg;

/*
=============
D_MipLevelForScale
=============
*/
static int D_MipLevelForScale( float scale )
{
	int lmiplevel;

	if( scale >= d_scalemip[0] )
		lmiplevel = 0;
	else if( scale >= d_scalemip[1] )
		lmiplevel = 1;
	else if( scale >= d_scalemip[2] )
		lmiplevel = 2;
	else
		lmiplevel = 3;

	if( lmiplevel < d_minmip )
		lmiplevel = d_minmip;

	return lmiplevel;
}


/*
==============
D_MipAdjust

How large a texel is, in world units: 1 for a texture at its own size, 4 for one that
is stretched four times. (Quake kept it in texinfo->mipadjust. Without it a stretched
texture was drawn from a copy four times too small: the round door of the tram ride)
==============
*/
static float D_MipAdjust( const mtexinfo_t *tex )
{
	const float s = DotProduct( tex->vecs[0], tex->vecs[0] );
	const float t = DotProduct( tex->vecs[1], tex->vecs[1] );
	const float texels = Q_min( s, t ); // a unit, squared: of the more stretched direction

	return texels > 0.0f ? 1.0f / sqrtf( texels ) : 1.0f;
}

static inline pixel_t D_ColorFrom565( uint c )
{
	return PIXEL_RGB(( c >> 11 & 31 ) * 255 / 31, ( c >> 5 & 63 ) * 255 / 63, ( c & 31 ) * 255 / 31 );
}

/*
==============
D_CalcGradients
==============
*/
static void D_CalcGradients( msurface_t *pface )
{
	vec3_t p_temp1;
	vec3_t p_saxis, p_taxis;
	float  t;

	float mipscale = 1.0f / (float)( 1 << miplevel );

	if( pface->texinfo->flags & TEX_WORLD_LUXELS )
	{
		TransformVector( pface->texinfo->vecs[0], p_saxis );
		TransformVector( pface->texinfo->vecs[1], p_taxis );
	}
	else
	{
		TransformVector( pface->info->lmvecs[0], p_saxis );
		TransformVector( pface->info->lmvecs[1], p_taxis );
	}

	t = xscaleinv * mipscale;
	d_sdivzstepu = p_saxis[0] * t;
	d_tdivzstepu = p_taxis[0] * t;

	t = yscaleinv * mipscale;
	d_sdivzstepv = -p_saxis[1] * t;
	d_tdivzstepv = -p_taxis[1] * t;

	d_sdivzorigin = p_saxis[2] * mipscale - xcenter * d_sdivzstepu
			- ycenter * d_sdivzstepv;
	d_tdivzorigin = p_taxis[2] * mipscale - xcenter * d_tdivzstepu
			- ycenter * d_tdivzstepv;

	VectorScale( transformed_modelorg, mipscale, p_temp1 );

	t = 0x10000 * mipscale;
	if( pface->texinfo->flags & TEX_WORLD_LUXELS )
	{
		sadjust = ((fixed16_t)( DotProduct( p_temp1, p_saxis ) * 0x10000 + 0.5f ))
			  - (( pface->texturemins[0] << 16 ) >> miplevel )
			  + pface->texinfo->vecs[0][3] * t;
		tadjust = ((fixed16_t)( DotProduct( p_temp1, p_taxis ) * 0x10000 + 0.5f ))
			  - (( pface->texturemins[1] << 16 ) >> miplevel )
			  + pface->texinfo->vecs[1][3] * t;
	}
	else
	{
		sadjust = ((fixed16_t)( DotProduct( p_temp1, p_saxis ) * 0x10000 + 0.5f ))
			  - (( pface->info->lightmapmins[0] << 16 ) >> miplevel )
			  + pface->info->lmvecs[0][3] * t;
		tadjust = ((fixed16_t)( DotProduct( p_temp1, p_taxis ) * 0x10000 + 0.5f ))
			  - (( pface->info->lightmapmins[1] << 16 ) >> miplevel )
			  + pface->info->lmvecs[1][3] * t;
	}
	// PGM - changing flow speed for non-warping textures.
	if( pface->flags & SURF_CONVEYOR )
	{

		if( pface->flags & SURF_DRAWTURB )
			sadjust += 0x10000 * ( -128 * (( gp_cl->time * 0.25f ) - (int)( gp_cl->time * 0.25f )));
		else
			sadjust += 0x10000 * ( -128 * (( gp_cl->time * 0.77f ) - (int)( gp_cl->time * 0.77f )));
		bbextents = (( pface->extents[0] << 16 ) >> miplevel ) - 1;
	}
	else
		bbextents = (( pface->info->lightextents[0] << 16 ) >> miplevel ) - 1;
	bbextentt = (( pface->info->lightextents[1] << 16 ) >> miplevel ) - 1;

	if( pface->texinfo->flags & TEX_WORLD_LUXELS )
	{
		bbextents = (( pface->extents[0] << 16 ) >> miplevel ) - 1;
		bbextentt = (( pface->extents[1] << 16 ) >> miplevel ) - 1;
	}
}


/*
==============
D_BackgroundSurf

The grey background filler seen when there is a hole in the map
==============
*/
static void D_BackgroundSurf( surf_t *s )
{
	qboolean have_skybox = true;

// set up a gradient for the background surface that places it
// effectively at infinity distance from the viewpoint
	d_zistepu = 0;
	d_zistepv = 0;
	d_ziorigin = -0.9;

	for( int i = 0; i < SKYBOX_MAX_SIDES; i++ )
	{
		if( !tr.skyboxTextures[i] )
			have_skybox = false;
	}

	s->cmd = R_QueueSpans( have_skybox ? SPAN_SKY : SPAN_FLAT, 0, 0, D_ColorFrom565((int)sw_clearcolor.value & 0xFFFF ));
}

// a liquid's texture is used as it is; its height
static int D_SetLiquid( const msurface_t *face )
{
	const image_t *tex = R_GetTexture( face->texinfo->texture->gl_texturenum );

	cacheblock = tex->pixels[0];
	cachewidth = tex->width;

	// (it repeats: the drawer relies on powers of two)
	if( !cacheblock || ( tex->width & ( tex->width - 1 )) || ( tex->height & ( tex->height - 1 )))
	{
		tex = R_GetTexture( tr.defaultTexture );
		cacheblock = tex->pixels[0];
		cachewidth = tex->width;
	}
	return tex->height;
}

/*
=================
D_TurbulentSurf
=================
*/
static void D_TurbulentSurf( surf_t *s )
{
	d_zistepu = s->d_zistepu;
	d_zistepv = s->d_zistepv;
	d_ziorigin = s->d_ziorigin;

	pface = s->msurf;
	miplevel = 0;
	const int height = D_SetLiquid( pface );

	if( s->insubmodel )
	{
		// FIXME: we don't want to do all this for every polygon!
		// TODO: store once at start of frame
		RI.currententity = s->entity; // FIXME: make this passed in to
		// R_RotateBmodel ()
		VectorSubtract( RI.rvp.vieworigin, RI.currententity->origin,
				local_modelorg );
		TransformVector( local_modelorg, transformed_modelorg );

		R_RotateBmodel(); // FIXME: don't mess with the frustum,
		// make entity passed in
	}

	D_CalcGradients( pface );

	s->cmd = R_QueueSpans( SPAN_TURB, 255, height, 0 );

	if( s->insubmodel )
	{
		//
		// restore the old drawing state
		// FIXME: we don't want to do this every time!
		// TODO: speed up
		//
		RI.currententity = NULL; // &r_worldentity;
		VectorCopy( world_transformed_modelorg,
			    transformed_modelorg );
		VectorCopy( RI.base_vpn, RI.vforward );
		VectorCopy( RI.base_vup, RI.vup );
		VectorCopy( RI.base_vright, RI.vright );
		R_TransformFrustum();
	}
}

qboolean alphaspans;
/*
==============
D_SolidSurf

Normal surface cached, texture mapped surface
==============
*/
static void D_AlphaSurf( surf_t *s )
{
	d_zistepu = s->d_zistepu;
	d_zistepv = s->d_zistepv;
	d_ziorigin = s->d_ziorigin;
	if( s->flags & SURF_DRAWSKY )
		return;
	if( !s->insubmodel )// wtf? how it is possible?
		return;

// FIXME: we don't want to do all this for every polygon!
// TODO: store once at start of frame
	RI.currententity = s->entity; // FIXME: make this passed in to
	// R_RotateBmodel ()
	VectorSubtract( RI.rvp.vieworigin, RI.currententity->origin, local_modelorg );
	TransformVector( local_modelorg, transformed_modelorg );

	R_RotateBmodel(); // FIXME: don't mess with the frustum,
	// make entity passed in


	pface = s->msurf;


	if( !pface )
		return;

	if( pface->flags & SURF_CONVEYOR )
		miplevel = 1;
	else
		miplevel = 0;

	const int alpha = bound( 0, RI.currententity->curstate.renderamt, 255 );

	if( s->flags & SURF_DRAWTURB )
	{
		const int height = D_SetLiquid( pface );

		D_CalcGradients( pface );
		s->cmd = R_QueueSpans( SPAN_TURB_BLEND, alpha, height, 0 );
	}
	else
	{
		// FIXME: make this passed in to D_CacheSurface
		pcurrentcache = D_CacheSurface( pface, miplevel );

		cacheblock = (pixel_t *)pcurrentcache->data;
		cachewidth = pcurrentcache->width;

		D_CalcGradients( pface );



		const int mode = RI.currententity->curstate.rendermode;

		s->cmd = R_QueueSpans( mode == kRenderTransAlpha ? SPAN_ALPHA : mode == kRenderTransAdd ? SPAN_ADD : SPAN_BLEND, alpha, 0, 0 );
		pcurrentcache->batch = r_spanbatch;
	}

	VectorCopy( world_transformed_modelorg,
		    transformed_modelorg );
	VectorCopy( RI.base_vpn, RI.vforward );
	VectorCopy( RI.base_vup, RI.vup );
	VectorCopy( RI.base_vright, RI.vright );
	R_TransformFrustum();
}


/*
==============
D_SolidSurf

Normal surface cached, texture mapped surface
==============
*/
static void D_SolidSurf( surf_t *s )
{
	d_zistepu = s->d_zistepu;
	d_zistepv = s->d_zistepv;
	d_ziorigin = s->d_ziorigin;
	if( s->flags & SURF_DRAWSKY )
		return;
	if( s->flags & SURF_DRAWTURB )
		return;

	if( s->insubmodel )
	{
		// FIXME: we don't want to do all this for every polygon!
		// TODO: store once at start of frame
		RI.currententity = s->entity; // FIXME: make this passed in to
		// R_RotateBmodel ()
		VectorSubtract( RI.rvp.vieworigin, RI.currententity->origin, local_modelorg );
		TransformVector( local_modelorg, transformed_modelorg );

		R_RotateBmodel(); // FIXME: don't mess with the frustum,
		// make entity passed in
		// setup dlight transform
		if( s->msurf && s->msurf->dlightframe == tr.framecount )
		{
			Matrix4x4_CreateFromEntity( RI.objectMatrix, RI.currententity->angles, RI.currententity->origin, 1 );
			tr.modelviewIdentity = false;
		}
	}
	else
	{
		if( alphaspans )
			return;
		RI.currententity = CL_GetEntityByIndex( 0 ); // r_worldentity;
		tr.modelviewIdentity = true;
	}

	pface = s->msurf;


	if( !pface )
		return;

	if( pface->flags & SURF_CONVEYOR )
		miplevel = 1;
	else
		miplevel = D_MipLevelForScale( s->nearzi * scale_for_mip * D_MipAdjust( pface->texinfo ));
	const int samplesize = gEngfuncs.Mod_SampleSizeForFace( pface );

	while( 1 << miplevel > samplesize )
		miplevel--;

	// another place all of a sudden (a teleport): all of it at once takes too long. What
	// is nearest comes first; the rest is half as sharp until the next frames. (Not what
	// has been drawn before and is in another light now: that would flicker)
	if( r_newtexels > sw_texbudget.value * 1000.0f && sw_texbudget.value > 0.0f && miplevel < MIPLEVELS - 1
		&& 2 << miplevel <= samplesize && !CACHESPOT( pface )[miplevel] && !FBitSet( pface->flags, SURF_CONVEYOR ))
		miplevel++;

	// FIXME: make this passed in to D_CacheSurface
	pcurrentcache = D_CacheSurface( pface, miplevel );

	cacheblock = (pixel_t *)pcurrentcache->data;
	cachewidth = pcurrentcache->width;

	D_CalcGradients( pface );

	s->cmd = R_QueueSpans( sw_texfilt.value == 1.0f ? SPAN_FILTERED : SPAN_SOLID, 255, 0, 0 );
	pcurrentcache->batch = r_spanbatch;

	if( s->insubmodel )
	{
		//
		// restore the old drawing state
		// FIXME: we don't want to do this every time!
		// TODO: speed up
		//
		VectorCopy( world_transformed_modelorg,
			    transformed_modelorg );
		VectorCopy( RI.base_vpn, RI.vforward );
		VectorCopy( RI.base_vup, RI.vup );
		VectorCopy( RI.base_vright, RI.vright );
		R_TransformFrustum();
		RI.currententity = NULL; // &r_worldentity;
	}
}

/*
==============
D_DrawSurface

A surface some of which is seen: get what it is drawn with ready, and queue it. Its
spans are queued by r_scan.c, for the number left in cmd (none: it isn't drawn).
D_StartSurfaces comes before the first of a list, D_EndSurfaces after the last
==============
*/
void D_StartSurfaces( void )
{
	VectorSubtract( RI.rvp.vieworigin, vec3_origin, tr.modelorg );
	TransformVector( tr.modelorg, transformed_modelorg );
	VectorCopy( transformed_modelorg, world_transformed_modelorg );
}

void D_DrawSurface( surf_t *s )
{
	if( sw_drawflat.value )
	{
		// to see how the world is cut up: a colour for each surface, always the same
		d_zistepu = s->d_zistepu;
		d_zistepv = s->d_zistepv;
		d_ziorigin = s->d_ziorigin;
		s->cmd = R_QueueSpans( SPAN_FLAT, 0, 0, D_ColorFrom565((uintptr_t)s->msurf & 0xFFFF ));
	}
	else if( alphaspans )
		D_AlphaSurf( s );
	else if( s == &surfaces[1] ) // nothing is there, a hole in the world: better the sky than the last frame
		D_BackgroundSurf( s );
	else if( s->flags & SURF_DRAWSKY )
		D_BackgroundSurf( s );
	else if( s->flags & SURF_DRAWTURB )
		D_TurbulentSurf( s );
	else
		D_SolidSurf( s );
}

void D_EndSurfaces( void )
{
	VectorSubtract( RI.rvp.vieworigin, vec3_origin, tr.modelorg );
	R_TransformFrustum();
}
