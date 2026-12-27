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

#endif
