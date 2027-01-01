/*
r_vector.h - Raspberry Half-Life: four pixels at once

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
What r_local.h does with one pixel, to the bit, for the processor's vector unit: NEON
on the Pi, SSE on a PC. The compiler knows both
*/
#ifndef R_VECTOR_H
#define R_VECTOR_H

typedef uint32_t uint4 __attribute__(( vector_size( 16 )));
typedef int32_t  int4 __attribute__(( vector_size( 16 )));
typedef uint8_t  byte16 __attribute__(( vector_size( 16 )));
typedef int16_t  short8 __attribute__(( vector_size( 16 )));
typedef uint16_t ushort8 __attribute__(( vector_size( 16 )));
typedef uint64_t long2 __attribute__(( vector_size( 16 )));
typedef float    float4 __attribute__(( vector_size( 16 )));

static inline __attribute__(( always_inline )) uint4 R_Lit4( uint4 p, uint4 r, uint4 g, uint4 b )
{
	return ( p & PIXEL_OPAQUE )
		| ((( p >> 16 & 0xFF ) * r + 0x8000 ) & 0xFF0000 )
		| ((( p >> 8 & 0xFF ) * g + 0x8000 ) >> 8 & 0xFF00 )
		| ((( p & 0xFF ) * b + 0x8000 ) >> 16 );
}

// Red and blue, or green and alpha, side by side in 16 bits each: nothing below is more
// than 255 * 256 + 128
static inline __attribute__(( always_inline )) ushort8 R_RedBlue( uint4 p ) { return (ushort8)( p & 0xFF00FF ); }
static inline __attribute__(( always_inline )) ushort8 R_AlphaGreen( uint4 p ) { return (ushort8)( p >> 8 & 0xFF00FF ); }
static inline __attribute__(( always_inline )) uint4 R_Pixels( ushort8 rb, ushort8 ag ) // both times 256
{
	return (uint4)( rb >> 8 ) | ( (uint4)ag & 0xFF00FF00 );
}

static inline __attribute__(( always_inline )) uint4 R_Blend4( uint4 alpha, uint4 src, uint4 dst )
{
	const uint4   whole = alpha + ( alpha >> 7 );
	const ushort8 a = (ushort8)( whole | whole << 16 ), b = 256 - a;

	return PIXEL_OPAQUE | R_Pixels( R_RedBlue( src ) * a + R_RedBlue( dst ) * b + 0x80, R_AlphaGreen( src ) * a + R_AlphaGreen( dst ) * b + 0x80 );
}

typedef struct { ushort8 rb, ag; } color8_t;

static inline color8_t R_SetColor8( pixel_t color )
{
	const uint4 rb = (uint4){ 0 } + ( color & 0xFF00FF ) + 0x10001, g = (uint4){ 0 } + ( color >> 8 & 0xFF ) + 1;

	return (color8_t){ (ushort8)rb, (ushort8)( g | 0x1000000 ) };
}

static inline __attribute__(( always_inline )) uint4 R_Color4( uint4 p, const color8_t c )
{
	return R_Pixels( R_RedBlue( p ) * c.rb, R_AlphaGreen( p ) * c.ag );
}

// times alpha / 255, rounded (PIXEL_LIT with alpha * 257 is one off now and then). No alpha
static inline __attribute__(( always_inline )) uint4 R_Fade4( uint4 p, uint4 alpha )
{
	const ushort8 a = (ushort8)( alpha | alpha << 16 );
	const ushort8 rb = R_RedBlue( p ) * a + 128, g = R_AlphaGreen( p & 0xFFFFFF ) * a + 128;

	return R_Pixels( rb + ( rb >> 8 ), g + ( g >> 8 ));
}

static inline __attribute__(( always_inline )) uint4 R_Add4( uint4 src, uint4 dst )
{
	const byte16 a = (byte16)src, sum = a + (byte16)dst;

	return PIXEL_OPAQUE | (uint4)( sum | (byte16)( sum < a )); // full if it went over
}

/*
How far away something is, as the depth buffer has it. Quake's way is 32768 / distance in
whole numbers: as far as 256 units, where the next one is 2 units on, and at 1000 it is
30. The glass of Half-Life's doors runs through their bars, 2 units behind the front: from
the other end of the room it was in front of them, in bands.

These 16 bits are the upper ones of a floating-point number, 1 / distance, with the sign
and what all its exponents have in common left out: to one part in 4096, or a quarter of a
unit at 1000. From 16384 units (the farthest there is in a map: -32768) to a quarter of
one (32767). What is nearer is the larger number, as before
*/
#define DEPTH_SCALE    8388608.0f // for 1 / distance: the exponents begin with 1000 in binary, and end with 0111
#define DEPTH_FARTHEST 0x44000000 // 512.0, as it is in memory

// each in the upper half of 32 bits; zi: 1 / distance * 0x80000000, as triangles have it
static inline __attribute__(( always_inline )) int4 R_Depth4( uint4 zi )
{
#ifdef __ARM_NEON
	const int32x4_t f = vreinterpretq_s32_f32( vcvtq_n_f32_s32( (int32x4_t)zi, 8 ));

	return (int4)vshlq_n_s32( vmaxq_s32( f, vdupq_n_s32( DEPTH_FARTHEST )), 5 ) & (int4){ -0x10000, -0x10000, -0x10000, -0x10000 };
#else
	const int4 f = (int4)( __builtin_convertvector( (int4)zi, float4 ) * ( 1.0f / 0x100 )), farthest = (int4){ 0 } + DEPTH_FARTHEST;
	const int4 nearer = f > farthest;

	return (int4)((uint4)(( f & nearer ) | ( farthest & ~nearer )) << 5 & 0xFFFF0000 );
#endif
}

// f: 1 / distance * DEPTH_SCALE
static inline __attribute__(( always_inline )) short8 R_FloatDepth8( float4 f0, float4 f1 )
{
#ifdef __ARM_NEON
	const int32x4_t farthest = vdupq_n_s32( DEPTH_FARTHEST );

	return (short8)vshrn_high_n_s32( vshrn_n_s32( vmaxq_s32( (int32x4_t)f0, farthest ), 11 ), vmaxq_s32( (int32x4_t)f1, farthest ), 11 );
#else
	const int4 farthest = (int4){ 0 } + DEPTH_FARTHEST, a = (int4)f0, b = (int4)f1, nearer0 = a > farthest, nearer1 = b > farthest;

	return __builtin_shuffle( (short8)((uint4)(( a & nearer0 ) | ( farthest & ~nearer0 )) << 5 ),
		(short8)((uint4)(( b & nearer1 ) | ( farthest & ~nearer1 )) << 5 ), (short8){ 1, 3, 5, 7, 9, 11, 13, 15 } );
#endif
}

static inline __attribute__(( always_inline )) short8 R_Depth8( uint4 z0, uint4 z1 )
{
#ifdef __ARM_NEON
	return R_FloatDepth8( (float4)vcvtq_n_f32_s32( (int32x4_t)z0, 8 ), (float4)vcvtq_n_f32_s32( (int32x4_t)z1, 8 ));
#else
	return R_FloatDepth8( __builtin_convertvector( (int4)z0, float4 ) * ( 1.0f / 0x100 ), __builtin_convertvector( (int4)z1, float4 ) * ( 1.0f / 0x100 ));
#endif
}

static inline short R_FloatDepth( float f )
{
	int bits;

	memcpy( &bits, &f, sizeof( bits ));
	return (short)( Q_max( bits, DEPTH_FARTHEST ) >> 11 );
}

static inline short R_Depth( int zi ) { return R_FloatDepth( (float)zi * ( 1.0f / 0x100 )); }

#endif
