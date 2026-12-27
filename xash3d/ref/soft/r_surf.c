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
// r_surf.c: surface-related refresh code

#include "r_local.h"
#include "mod_local.h"

// this view's own copy: the main thread may be adding one (a shot, a spark) while the
// others light surfaces
dlight_t r_framedlights[MAX_DLIGHTS];

// Lighting a surface's texture is a job for any thread (R_BuildSurface): what it works
// with is each thread's own
static _Thread_local drawsurf_t r_drawsurf;
static _Thread_local matrix4x4  r_drawsurfmatrix;   // of the brush model it is in
static _Thread_local qboolean   r_drawsurfmoved;    // (not the world: that is an identity)

// light at a corner of a block, 0..LIGHT_FULL for red, green and blue
typedef int blocklight_t[3];

static _Thread_local uint         blocksize, blockdivshift, sourcetstep;
static _Thread_local pixel_t      *prowdestbase, *pbasesource;
static _Thread_local int          surfrowbytes;
static _Thread_local blocklight_t *r_lightptr;
static _Thread_local int          r_stepback;
static _Thread_local int          r_lightwidth;
static _Thread_local int          r_numhblocks, r_numvblocks;
static _Thread_local pixel_t      *r_source, *r_sourcemax;
static _Thread_local float        worldlux_s, worldlux_t;
static _Thread_local blocklight_t blocklights[10240]; // allow some very large lightmaps

static qboolean        r_cache_thrash;         // set if surface cache is thrashing

static int sc_size;
surfcache_t     *sc_rover;
static surfcache_t *sc_base;


static void R_BuildLightMap( void );

// the interpolation rounds down, up to 16 a direction, and must not go below zero
#define LM_LIGHT_MIN 32
/*
===============
R_AddDynamicLights
===============
*/
static void R_AddDynamicLights( const msurface_t *surf )
{
	const mextrasurf_t *info = surf->info;
	int sample_frac = 1.0;

	// no dlighted surfaces here
	if( !surf->dlightbits )
		return;

	float      sample_size = gEngfuncs.Mod_SampleSizeForFace( surf );
	int        smax = ( info->lightextents[0] / sample_size ) + 1;
	int        tmax = ( info->lightextents[1] / sample_size ) + 1;
	mtexinfo_t *tex = surf->texinfo;

	if( FBitSet( tex->flags, TEX_WORLD_LUXELS ))
	{
		if( surf->texinfo->faceinfo )
			sample_frac = surf->texinfo->faceinfo->texture_step;
		else if( FBitSet( surf->texinfo->flags, TEX_EXTRA_LIGHTMAP ))
			sample_frac = LM_SAMPLE_EXTRASIZE;
		else
			sample_frac = LM_SAMPLE_SIZE;
	}

	for( int lnum = 0; lnum < MAX_DLIGHTS; lnum++ )
	{
		vec3_t impact, origin_l;
		float  dist;

		if( !FBitSet( surf->dlightbits, BIT( lnum )))
			continue; // not lit by this light

		const dlight_t *dl = &r_framedlights[lnum];

		// transform light origin to local bmodel space
		if( r_drawsurfmoved )
			Matrix4x4_VectorITransform( r_drawsurfmatrix, dl->origin, origin_l );
		else
			VectorCopy( dl->origin, origin_l );

		float rad = dl->radius;
		dist = PlaneDiff( origin_l, surf->plane );
		rad -= fabs( dist );

		// rad is now the highest intensity on the plane
		float minlight = dl->minlight;
		if( rad < minlight )
			continue;

		minlight = rad - minlight;

		if( surf->plane->type < 3 )
		{
			VectorCopy( origin_l, impact );
			impact[surf->plane->type] -= dist;
		}
		else
			VectorMA( origin_l, -dist, surf->plane->normal, impact );

		float sl = DotProduct( impact, info->lmvecs[0] ) + info->lmvecs[0][3] - info->lightmapmins[0];
		float tl = DotProduct( impact, info->lmvecs[1] ) + info->lmvecs[1][3] - info->lightmapmins[1];

		const int color[3] = { LightToTexGamma( dl->color.r * 4 ), LightToTexGamma( dl->color.g * 4 ), LightToTexGamma( dl->color.b * 4 ) };

		for( int t = 0; t < tmax; t++ )
		{
			int td = ( tl - sample_size * t ) * sample_frac;

			if( td < 0 )
				td = -td;

			for( int s = 0; s < smax; s++ )
			{
				int   sd = ( sl - sample_size * s ) * sample_frac;
				float dist;

				if( sd < 0 )
					sd = -sd;

				if( sd > td )
					dist = sd + ( td >> 1 );
				else
					dist = td + ( sd >> 1 );

				if( dist < minlight )
				{
					int *light = blocklights[s + t * smax];

					for( int c = 0; c < 3; c++ )
						light[c] += ((int)(( rad - dist ) * 256 ) * color[c] ) / 256;
				}
			}
		}
	}
}


/*
=================
R_BuildLightmap

Combine and scale multiple lightmaps into the floating
format in r_blocklights
=================
*/
// a conveyor belt is always fully lit. It is drawn many times as long as its light map
// (upstream had enough of these for three times: the rest was in the light of the
// surface drawn before, whichever that was)
static int R_ConveyorLights( const msurface_t *surf )
{
	const int sample_size = gEngfuncs.Mod_SampleSizeForFace( surf );
	const int smax = ( surf->info->lightextents[0] / sample_size ) + 1;
	const int tmax = ( surf->info->lightextents[1] / sample_size ) + 1;

	return ( tmax + 1 ) * smax + surf->extents[0] / sample_size + 2;
}

static void R_BuildLightMap( void )
{
	const msurface_t   *surf = r_drawsurf.surf;
	const mextrasurf_t *info = surf->info;
	const int          sample_size = gEngfuncs.Mod_SampleSizeForFace( surf );
	int                smax = ( info->lightextents[0] / sample_size ) + 1;
	int                tmax = ( info->lightextents[1] / sample_size ) + 1;
	int                size = smax * tmax;

	if( FBitSet( surf->flags, SURF_CONVEYOR ))
	{
		size = R_ConveyorLights( surf );
		for( int i = 0; i < size; i++ )
			blocklights[i][0] = blocklights[i][1] = blocklights[i][2] = LIGHT_FULL;
		return;
	}

	memset( blocklights, 0, sizeof( blocklights[0] ) * size );

	// add all the lightmaps
	for( int map = 0; map < MAXLIGHTMAPS && surf->samples; map++ )
	{
		const color24 *lm = &surf->samples[map * size];

		if( surf->styles[map] >= 255 )
			break;

		uint scale = g_lightstylevalue[surf->styles[map]];

		for( int i = 0; i < size; i++ )
		{
			blocklights[i][0] += lm[i].r * scale;
			blocklights[i][1] += lm[i].g * scale;
			blocklights[i][2] += lm[i].b * scale;
		}
	}

	// add all the dynamic lights
	if( surf->dlightframe == tr.framecount )
		R_AddDynamicLights( surf );

	// through the light gamma
	for( int i = 0; i < size; i++ )
	{
		for( int c = 0; c < 3; c++ )
		{
			const uint light = LightToTexGamma( bound( 0, blocklights[i][c] >> 6, 1023 ));

			blocklights[i][c] = Q_max( light * LIGHT_FULL / 1023, LM_LIGHT_MIN );
		}
	}
}


/*
===============
R_TextureAnimation

Returns the proper texture for a given time and surface
===============
*/
static texture_t *R_TextureAnimation( msurface_t *s )
{
	texture_t *base = s->texinfo->texture;
	int       reletive;

	if( RI.currententity && RI.currententity->curstate.frame )
	{
		if( base->alternate_anims )
			base = base->alternate_anims;
	}

	if( !base->anim_total )
		return base;

	if( base->name[0] == '-' )
	{
		int tx = (int)(( s->texturemins[0] + ( base->width << 16 )) / base->width ) % MOD_FRAMES;
		int ty = (int)(( s->texturemins[1] + ( base->height << 16 )) / base->height ) % MOD_FRAMES;

		reletive = rtable[tx][ty] % base->anim_total;
	}
	else
	{
		int speed;

		// Quake1 textures uses 10 frames per second
		if( FBitSet( R_GetTexture( base->gl_texturenum )->flags, TF_QUAKEPAL ))
			speed = 10;
		else
			speed = 20;

		reletive = (int)( gp_cl->time * speed ) % base->anim_total;
	}

	int count = 0;

	while( base->anim_min > reletive || base->anim_max <= reletive )
	{
		base = base->anim_next;

		if( !base || ++count > MOD_FRAMES )
			return s->texinfo->texture;
	}

	return base;
}

/*
===============
R_DrawSurfaceBlock

A column of blocks of the lit texture: the light is known at the blocks' corners,
and straight between them
===============
*/
static inline __attribute__(( always_inline )) void R_LightBlock( pixel_t *restrict dest, const pixel_t *restrict source, const int *restrict tl, const int *restrict tr, const int *restrict bl, const int *restrict br, const int tstep, const int rowbytes, const int shift )
{
	const int size = 1 << shift;
	int left[3], right[3], leftstep[3], rightstep[3];

	for( int c = 0; c < 3; c++ )
	{
		left[c] = tl[c];
		right[c] = tr[c];
		leftstep[c] = ( bl[c] - tl[c] ) >> shift;
		rightstep[c] = ( br[c] - tr[c] ) >> shift;
	}

	for( int i = 0; i < size; i++ )
	{
		const int rstep = ( left[0] - right[0] ) >> shift;
		const int gstep = ( left[1] - right[1] ) >> shift;
		const int bstep = ( left[2] - right[2] ) >> shift;

		// from the right
		const int r = right[0] + rstep * ( size - 1 ), g = right[1] + gstep * ( size - 1 ), b = right[2] + bstep * ( size - 1 );

		for( int x = 0; x < size; x++ )
			dest[x] = PIXEL_LIT( source[x], r - rstep * x, g - gstep * x, b - bstep * x );

		for( int c = 0; c < 3; c++ )
		{
			left[c] += leftstep[c];
			right[c] += rightstep[c];
		}
		source += tstep;
		dest += rowbytes;
	}
}

static void R_DrawSurfaceBlock( qboolean worldluxels )
{
	const pixel_t *source = pbasesource;
	pixel_t       *dest = prowdestbase;
	const int     tstep = sourcetstep, rowbytes = surfrowbytes;
	int           lightpos = 0;

	for( int v = 0; v < r_numvblocks; v++ )
	{
		const blocklight_t *top, *bottom;

		if( worldluxels )
		{
			// does not draw the lightmap correctly, but scales it correctly. Better than nothing
			top = &r_lightptr[( lightpos / r_lightwidth ) * r_lightwidth];
			lightpos += r_lightwidth / worldlux_s;
			bottom = &r_lightptr[( lightpos / r_lightwidth ) * r_lightwidth];
		}
		else
		{
			top = &r_lightptr[v * r_lightwidth];
			bottom = top + r_lightwidth;
		}

		// (a copy for each of the usual sizes)
		switch( blockdivshift )
		{
		case 4: R_LightBlock( dest, source, top[0], top[1], bottom[0], bottom[1], tstep, rowbytes, 4 ); break;
		case 3: R_LightBlock( dest, source, top[0], top[1], bottom[0], bottom[1], tstep, rowbytes, 3 ); break;
		case 2: R_LightBlock( dest, source, top[0], top[1], bottom[0], bottom[1], tstep, rowbytes, 2 ); break;
		default: R_LightBlock( dest, source, top[0], top[1], bottom[0], bottom[1], tstep, rowbytes, blockdivshift ); break;
		}

		source += tstep << blockdivshift;
		dest += rowbytes << blockdivshift;
		if( source >= r_sourcemax )
			source -= r_stepback;
	}
}

/*
===============
R_DrawSurface
===============
*/
void R_DrawSurface( void )
{
	pixel_t *basetptr;
	int     smax, tmax, twidth;
	int     u;
	int     soffset, basetoffset, texwidth;
	int     horzblockstep;
	pixel_t *pcolumndest;
	image_t *mt;
	uint    sample_size, sample_bits, sample_pot;

	surfrowbytes = r_drawsurf.rowbytes;

	sample_size = LM_SAMPLE_SIZE_AUTO( r_drawsurf.surf );
	if( sample_size == 16 )
		sample_bits = 4, sample_pot = sample_size;
	else
	{
		sample_bits = tr.sample_bits;

		if( sample_bits == -1 )
		{
			sample_bits = 0;
			for( sample_pot = 1; sample_pot < sample_size; sample_pot <<= 1, sample_bits++ )
				;
		}
		else
			sample_pot = 1 << sample_bits;
	}
	mt = r_drawsurf.image;

	r_source = mt->pixels[r_drawsurf.surfmip];

	texwidth = mt->width >> r_drawsurf.surfmip;

	blocksize = sample_pot >> r_drawsurf.surfmip;
	blockdivshift = sample_bits - r_drawsurf.surfmip;

	if( sample_size == 16 )
		r_lightwidth = ( r_drawsurf.surf->info->lightextents[0] >> 4 ) + 1;
	else
		r_lightwidth = ( r_drawsurf.surf->info->lightextents[0] / sample_size ) + 1;

	r_numhblocks = r_drawsurf.surfwidth >> blockdivshift;
	r_numvblocks = r_drawsurf.surfheight >> blockdivshift;


// ==============================

// TODO: only needs to be set when there is a display settings change
	horzblockstep = blocksize;

	smax = mt->width >> r_drawsurf.surfmip;
	twidth = texwidth;
	tmax = mt->height >> r_drawsurf.surfmip;
	sourcetstep = texwidth;
	r_stepback = tmax * twidth;

	r_sourcemax = r_source + ( tmax * smax );

	// glitchy and slow way to draw some lightmap
	if( r_drawsurf.surf->texinfo->flags & TEX_WORLD_LUXELS )
	{
		worldlux_s = r_drawsurf.surf->extents[0] / Q_max( r_drawsurf.surf->info->lightextents[0], 1 );
		worldlux_t = r_drawsurf.surf->extents[1] / Q_max( r_drawsurf.surf->info->lightextents[1], 1 );
		if( worldlux_s == 0 )
			worldlux_s = 1;
		if( worldlux_t == 0 )
			worldlux_t = 1;

		soffset = r_drawsurf.surf->texturemins[0];
		basetoffset = r_drawsurf.surf->texturemins[1];
		// soffset =  r_drawsurf.surf->info->lightmapmins[0] * worldlux_s;
		// basetoffset = r_drawsurf.surf->info->lightmapmins[1] * worldlux_t;
		// << 16 components are to guarantee positive values for %
		soffset = (( soffset >> r_drawsurf.surfmip ) + ( smax << 16 )) % smax;
		basetptr = &r_source[(((( basetoffset >> r_drawsurf.surfmip )
					+ ( tmax << 16 )) % tmax ) * twidth )];

		pcolumndest = r_drawsurf.surfdat;

		for( u = 0; u < r_numhblocks; u++ )
		{
			r_lightptr = blocklights + (int)( u / ( worldlux_s + 0.5f ));

			prowdestbase = pcolumndest;

			pbasesource = basetptr + soffset;

			R_DrawSurfaceBlock( true );

			soffset = soffset + blocksize;
			if( soffset >= smax )
				soffset = 0;

			pcolumndest += horzblockstep;
		}
		return;
	}

	soffset = r_drawsurf.surf->info->lightmapmins[0];
	basetoffset = r_drawsurf.surf->info->lightmapmins[1];

// << 16 components are to guarantee positive values for %
	soffset = (( soffset >> r_drawsurf.surfmip ) + ( smax << 16 )) % smax;
	basetptr = &r_source[(((( basetoffset >> r_drawsurf.surfmip )
				+ ( tmax << 16 )) % tmax ) * twidth )];

	pcolumndest = r_drawsurf.surfdat;

	for( u = 0; u < r_numhblocks; u++ )
	{
		r_lightptr = blocklights + u;

		prowdestbase = pcolumndest;

		pbasesource = basetptr + soffset;

		R_DrawSurfaceBlock( false );

		soffset = soffset + blocksize;
		if( soffset >= smax )
			soffset = 0;

		pcolumndest += horzblockstep;
	}
	// test what if we have very slow cache building
	// usleep(10000);
}


// =============================================================================

// ============================================================================
/*
================
R_InitCaches

================
*/
void R_InitCaches( void )
{
	int size;
	int pix;

	// calculate size to allocate
	if( sw_surfcacheoverride.value )
	{
		size = sw_surfcacheoverride.value;
	}
	else
	{
		size = 32 * 1024 * 1024; // there is plenty: lit surfaces stay when the player turns around

		pix = vid.width * vid.height * 2;
		if( pix > 1920 * 1200 )
			size += ( pix - 1920 * 1200 ) * 6;
	}

	// round up to page size
	size = ( size + 8191 ) & ~8191;

	gEngfuncs.Con_Printf( "%s surface cache\n", Q_memprint( size ));

	sc_size = size;
	if( sc_base )
	{
		D_FlushCaches(  );
		Mem_Free( sc_base );
	}
	sc_base = (surfcache_t *)Mem_Calloc( r_temppool, size );
	sc_rover = sc_base;

	sc_base->next = NULL;
	sc_base->owner = NULL;
	sc_base->size = sc_size;
}


/*
==================
D_FlushCaches
==================
*/
void D_FlushCaches( void )
{
	// if newmap, surfaces already freed
	if( !tr.map_unload )
	{
		for( surfcache_t *c = sc_base; c; c = c->next )
		{
			if( c->owner )
				*c->owner = NULL;
		}
	}

	sc_rover = sc_base;
	sc_base->next = NULL;
	sc_base->owner = NULL;
	sc_base->size = sc_size;
}

// a block is about to be reused: what is still to be drawn from it comes first
static void D_SCFree( surfcache_t *c )
{
	R_FinishSpans( c->batch );
	*c->owner = NULL;
}

/*
=================
D_SCAlloc
=================
*/
static surfcache_t     *D_SCAlloc( int width, int size )
{
	surfcache_t *new;
	qboolean    wrapped_this_time;

	if(( width < 0 ))// || (width > 256))
		gEngfuncs.Host_Error( "%s: bad cache width %d\n", __func__, width );

	if(( size <= 0 ) || ( size > 0x10000000 ))
		gEngfuncs.Host_Error( "%s: bad cache size %d\n", __func__, size );

	size = offsetof( surfcache_t, data ) + size;
	size = ( size + 15 ) & ~15;
	if( size > sc_size )
		gEngfuncs.Host_Error( "%s: %i > cache size of %i", __func__, size, sc_size );

// if there is not size bytes after the rover, reset to the start
	wrapped_this_time = false;

	if( !sc_rover || (byte *)sc_rover - (byte *)sc_base > sc_size - size )
	{
		if( sc_rover )
		{
			wrapped_this_time = true;
		}
		sc_rover = sc_base;
	}

// colect and free surfcache_t blocks until the rover block is large enough
	new = sc_rover;
	if( sc_rover->owner )
		D_SCFree( sc_rover );

	while( new->size < size )
	{
		// free another
		sc_rover = sc_rover->next;
		if( !sc_rover )
			gEngfuncs.Host_Error( "%s: hit the end of memory", __func__ );
		if( sc_rover->owner )
			D_SCFree( sc_rover );

		new->size += sc_rover->size;
		new->next = sc_rover->next;
	}

// create a fragment out of any leftovers
	if( new->size - size > 256 )
	{
		sc_rover = (surfcache_t *)((byte *)new + size );
		sc_rover->size = new->size - size;
		sc_rover->next = new->next;
		sc_rover->width = 0;
		sc_rover->owner = NULL;
		new->next = sc_rover;
		new->size = size;
	}
	else
		sc_rover = new->next;

	new->width = width;
// DEBUG
	if( width > 0 )
		new->height = ( size - sizeof( *new ) + sizeof( new->data )) / width;

	new->owner = NULL; // should be set properly after return
	new->batch = 0;

	if( d_roverwrapped )
	{
		if( wrapped_this_time || ( sc_rover >= d_initial_rover ))
			r_cache_thrash = true;
	}
	else if( wrapped_this_time )
	{
		d_roverwrapped = true;
	}

	return new;
}

// =============================================================================
// the light at a point of the surface being drawn
static void R_SurfaceLight( int x, int y, uint light[3] )
{
	const int size = blocksize;
	const int bx = Q_min( x >> blockdivshift, r_lightwidth - 2 ), by = y >> blockdivshift;
	const int fx = x - bx * size, fy = y & ( size - 1 );
	const blocklight_t *top = &blocklights[by * r_lightwidth + bx], *bottom = top + r_lightwidth;

	for( int c = 0; c < 3; c++ )
	{
		const int l = top[0][c] * ( size - fx ) + top[1][c] * fx;
		const int m = bottom[0][c] * ( size - fx ) + bottom[1][c] * fx;

		light[c] = (( l >> blockdivshift ) * ( size - fy ) + ( m >> blockdivshift ) * fy ) >> blockdivshift;
	}
}

static void R_DrawSurfaceDecals( void )
{
	msurface_t *fa = r_drawsurf.surf;
	const qboolean lit = !FBitSet( fa->flags, SURF_CONVEYOR ) && !FBitSet( fa->texinfo->flags, TEX_WORLD_LUXELS ) && r_lightwidth >= 2;

	for( decal_t *p = fa->pdecals; p; p = p->pnext )
	{
		pixel_t      *dest, *source;
		image_t      *tex = R_GetTexture( p->texture );
		int          s1 = 0, t1 = 0, s2 = tex->width, t2 = tex->height;
		unsigned int height;
		unsigned int f, fstep;
		int          skip;
		pixel_t      *buffer;
		qboolean     transparent;
		int          x, y, u, v, sv, w, h;
		vec3_t       basis[3];

		vec4_t textureU = Vec4( fa->texinfo->vecs[0] );
		vec4_t textureV = Vec4( fa->texinfo->vecs[1] );

		R_DecalComputeBasis( fa, 0, basis );

		w = fabs( tex->width * DotProduct( textureU, basis[0] ))
		    + fabs( tex->height * DotProduct( textureU, basis[1] ));
		h = fabs( tex->width * DotProduct( textureV, basis[0] ))
		    + fabs( tex->height * DotProduct( textureV, basis[1] ));

		// project decal center into the texture space of the surface
		x = DotProduct( p->position, textureU ) + textureU[3] - fa->texturemins[0] - w / 2;
		y = DotProduct( p->position, textureV ) + textureV[3] - fa->texturemins[1] - h / 2;

		x = x >> r_drawsurf.surfmip;
		y = y >> r_drawsurf.surfmip;
		w = w >> r_drawsurf.surfmip;
		h = h >> r_drawsurf.surfmip;

		if( w < 1 || h < 1 )
			continue;

		if( x < 0 )
		{
			s1 += ( -x ) * ( s2 - s1 ) / w;
			w += x; // (or it is stretched)
			x = 0;
			if( w < 1 )
				continue;
		}
		if( x + w > r_drawsurf.surfwidth )
		{
			s2 -= ( x + w - r_drawsurf.surfwidth ) * ( s2 - s1 ) / w;
			w = r_drawsurf.surfwidth - x;
		}
		if( y + h > r_drawsurf.surfheight )
		{
			t2 -= ( y + h - r_drawsurf.surfheight ) * ( t2 - t1 ) / h;
			h = r_drawsurf.surfheight - y;
		}

		if( s1 < 0 )
			s1 = 0;
		if( t1 < 0 )
			t1 = 0;

		if( s2 > tex->width )
			s2 = tex->width;
		if( t2 > tex->height )
			t2 = tex->height;

		if( !tex->pixels[0] || s1 >= s2 || t1 >= t2 || w <= 0 || h <= 0 )
			continue;

		if( tex->alpha_pixels )
		{
			buffer = tex->alpha_pixels;
			transparent = true;
		}
		else
			buffer = tex->pixels[0];

		height = h;
		if( y < 0 )
		{
			skip = -y;
			height += y;
			y = 0;
		}
		else
			skip = 0;

		dest = ((pixel_t *)r_drawsurf.surfdat ) + y * r_drawsurf.rowbytes + x;

		for( v = 0; v < height; v++ )
		{
			// int alpha1 = vid.alpha;
			sv = ( skip + v ) * ( t2 - t1 ) / h + t1;
			source = buffer + sv * tex->width + s1;

			{
				f = 0;
				fstep = ( s2 - s1 ) * 0x10000 / w;
				if( w == s2 - s1 )
					fstep = 0x10000;

				for( u = 0; u < w; u++ )
				{
					pixel_t src = source[f >> 16];
					const uint alpha = transparent ? PIXEL_A( src ) : 255;

					f += fstep;
					if( alpha == 0 || dest[u] == TRANSPARENT_COLOR )
						continue;

					if( lit )
					{
						uint light[3];

						R_SurfaceLight( x + u, y + v, light );
						src = PIXEL_LIT( src, light[0], light[1], light[2] );
					}
					dest[u] = BLEND_ALPHA( alpha, src, dest[u] );
				}
			}
			dest += r_drawsurf.rowbytes;
		}
	}

}

static qboolean R_LightMapFits( const msurface_t *surf )
{
	const mextrasurf_t *info = surf->info;
	const int sample_size = gEngfuncs.Mod_SampleSizeForFace( surf );
	const int tmax = ( info->lightextents[1] / sample_size ) + 1;
	const int smax = ( info->lightextents[0] / sample_size ) + 1;

	if( FBitSet( surf->flags, SURF_CONVEYOR ))
		return smax > 0 && tmax > 0 && R_ConveyorLights( surf ) <= ARRAYSIZE( blocklights );

	return smax > 0 && tmax > 0 && smax <= ARRAYSIZE( blocklights ) / tmax;
}

/*
================
D_CacheSurface

returns NULL for surfaces that can't be lit through blocklights
================
*/
int r_newtexels; // drawn for the first time, in this frame

surfcache_t *D_CacheSurface( msurface_t *surface, int miplevel )
{
	image_t *image = R_GetTexture( R_TextureAnimation( surface )->gl_texturenum );
	surfcache_t *cache = CACHESPOT( surface )[miplevel];
	int width, height;

	// already done for this frame? (brush models are cut up by the world's walls, and
	// each piece of a surface asks)
	if( cache && cache->frame == tr.framecount && cache->entity == RI.currententity && cache->builtimage == image )
		return cache;

	// does not support conveyors with world luxels now
	if( surface->texinfo->flags & TEX_WORLD_LUXELS )
		surface->flags &= ~SURF_CONVEYOR;

	if( surface->flags & SURF_CONVEYOR )
	{
		const int sample_size = LM_SAMPLE_SIZE_AUTO( surface );

		// (a job for the other size may still be reading these)
		R_FlushSpans();
		if( miplevel >= 1 )
		{
			surface->extents[0] = surface->info->lightextents[0] * sample_size * 2;
			surface->info->lightmapmins[0] = -surface->info->lightextents[0] * sample_size;
		}
		else
		{
			surface->extents[0] = surface->info->lightextents[0] * sample_size;
			surface->info->lightmapmins[0] = -surface->info->lightextents[0] * sample_size / 2;
		}
	}

	// in a dynamic light: then it is drawn again in the next frame too, without it or
	// with it elsewhere
	const qboolean dlight = surface->dlightframe == tr.framecount && surface->dlightbits;
	qboolean changed = dlight;

	// a lamp that changed: that is once. (Upstream took it for a dynamic light, and drew
	// everything it lights a second time, as well as in the light of an explosion past)
	for( int maps = 0; maps < MAXLIGHTMAPS && surface->styles[maps] != 255; maps++ )
	{
		if( g_lightstylevalue[surface->styles[maps]] != surface->cached_light[maps] )
			changed = true;
	}

	if( cache && !cache->dlight && !changed && cache->image == image )
		return cache;

	if( changed )
	{
		// invalidate dlight cache
		for( int i = 0; i < 4; i++ )
		{
			if( CACHESPOT( surface )[i] )
				CACHESPOT( surface )[i]->image = NULL;
		}
	}

	if( !R_LightMapFits( surface ))
		return NULL;
//
// determine shape of surface
//
	if( surface->flags & SURF_CONVEYOR )
		width = surface->extents[0] >> miplevel;
	else
		width = surface->info->lightextents[0] >> miplevel;
	height = surface->info->lightextents[1] >> miplevel;

	// use texture space if world luxels used
	if( surface->texinfo->flags & TEX_WORLD_LUXELS )
	{
		width = surface->extents[0] >> miplevel;
		height = surface->extents[1] >> miplevel;
	}

//
// allocate memory if needed
//
	if( !cache ) // if a texture just animated, don't reallocate it
	{
		cache = D_SCAlloc( width, width * height * sizeof( pixel_t ));
		r_newtexels += width * height;
		CACHESPOT( surface )[miplevel] = cache;
		cache->owner = &CACHESPOT( surface )[miplevel];
		cache->mipscale = 1.0 / ( 1 << miplevel );
	}
	else R_FinishSpans( cache->batch ); // it is about to change (another light, another entity's texture)

	cache->dlight = dlight;
	cache->image = cache->builtimage = image;
	cache->frame = tr.framecount;
	cache->entity = RI.currententity;
	R_UpdateSurfaceCachedLight( surface );

//
// draw and light the surface texture: before it is drawn from, by whoever has time
//
	surfjob_t *job = R_QueueSurface();

	job->surf = surface;
	job->cache = cache;
	job->image = image;
	job->mip = miplevel;
	job->width = width;
	job->height = height;
	job->moved = !tr.modelviewIdentity;
	if( job->moved )
		Matrix4x4_Copy( job->matrix, RI.objectMatrix );

	return cache;
}

/*
================
R_BuildSurface

On any thread
================
*/
void R_BuildSurface( const surfjob_t *job )
{
	r_drawsurf.surf = job->surf;
	r_drawsurf.image = job->image;
	r_drawsurf.surfmip = job->mip;
	r_drawsurf.surfwidth = r_drawsurf.rowbytes = job->width;
	r_drawsurf.surfheight = job->height;
	r_drawsurf.surfdat = (pixel_t *)job->cache->data;
	r_drawsurfmoved = job->moved;
	if( job->moved )
		Matrix4x4_Copy( r_drawsurfmatrix, job->matrix );

	// calculate the lightings
	R_BuildLightMap( );

	// rasterize the surface into the cache
	R_DrawSurface();
	R_DrawSurfaceDecals();
}
