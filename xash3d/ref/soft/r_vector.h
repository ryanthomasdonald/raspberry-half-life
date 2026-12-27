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
typedef uint64_t long2 __attribute__(( vector_size( 16 )));

static inline __attribute__(( always_inline )) uint4 R_Lit4( uint4 p, uint4 r, uint4 g, uint4 b )
{
	return ( p & PIXEL_OPAQUE )
		| ((( p >> 16 & 0xFF ) * r + 0x8000 ) & 0xFF0000 )
		| ((( p >> 8 & 0xFF ) * g + 0x8000 ) >> 8 & 0xFF00 )
		| ((( p & 0xFF ) * b + 0x8000 ) >> 16 );
}

static inline __attribute__(( always_inline )) uint4 R_Blend4( uint4 alpha, uint4 src, uint4 dst )
{
	const uint4 a = alpha + ( alpha >> 7 ), b = 256 - a;
	const uint4 rb = (( src & 0xFF00FF ) * a + ( dst & 0xFF00FF ) * b + 0x800080 ) >> 8;
	const uint4 g = (( src >> 8 & 0xFF ) * a + ( dst >> 8 & 0xFF ) * b + 0x80 ) & 0xFF00;

	return PIXEL_OPAQUE | ( rb & 0xFF00FF ) | g;
}

// c: the colour's red, green and blue, one more each
static inline __attribute__(( always_inline )) uint4 R_Color4( uint4 p, const uint4 c[3] )
{
	return ( p & PIXEL_OPAQUE )
		| ((( p >> 16 & 0xFF ) * c[0] ) << 8 & 0xFF0000 )
		| ((( p >> 8 & 0xFF ) * c[1] ) & 0xFF00 )
		| ((( p & 0xFF ) * c[2] ) >> 8 );
}

static inline __attribute__(( always_inline )) uint4 R_Add4( uint4 src, uint4 dst )
{
	const byte16 a = (byte16)src, sum = a + (byte16)dst;

	return PIXEL_OPAQUE | (uint4)( sum | (byte16)( sum < a )); // full if it went over
}

#endif
