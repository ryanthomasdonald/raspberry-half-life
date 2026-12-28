/*
sw_encoding.h - Raspberry Half-Life: what the software renderer's pixels mean

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.
*/
#ifndef SW_ENCODING_H
#define SW_ENCODING_H

#include <math.h>

/*
A pixel is 5-6-5 bits of red, green and blue, but the steps aren't even: a
channel's value v (0..1) is shown as v ^ SW_CURVE. Half-Life is a dark game, and
with even steps the darkest shades of red and blue are 8 apart (of 255), so dark
walls broke up into patches of colour. On the curve the first steps are about 3
apart, and the last, where nobody can tell, 11.

It costs nothing: the screen's colours come out of a table in any case (the
platform's, see engine/platform/rpi/vid_rpi.c).
*/
#define SW_CURVE 1.35

// a channel's bits to what is shown, 0..1, and back
static inline double SW_Decode( int bits, int max )
{
	return pow( (double)bits / max, SW_CURVE );
}

static inline int SW_Encode( double shown, int max )
{
	const int bits = (int)( pow( shown < 0.0 ? 0.0 : shown, 1.0 / SW_CURVE ) * max + 0.5 );

	return bits > max ? max : bits;
}

// pixel to XRGB8888
static inline unsigned int SW_PixelToXRGB( unsigned int p )
{
	const unsigned int r = (unsigned int)( SW_Decode( p >> 11 & 31, 31 ) * 255.0 + 0.5 );
	const unsigned int g = (unsigned int)( SW_Decode( p >> 5 & 63, 63 ) * 255.0 + 0.5 );
	const unsigned int b = (unsigned int)( SW_Decode( p & 31, 31 ) * 255.0 + 0.5 );

	return 0xff000000u | r << 16 | g << 8 | b;
}

#endif // SW_ENCODING_H
