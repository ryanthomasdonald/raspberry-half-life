/*
cardguard.h - Raspberry Half-Life: writing to the SD card so that pulling the
power at any moment loses nothing

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.
*/
#ifndef CARDGUARD_H
#define CARDGUARD_H

#include <stdbool.h>
#include <stddef.h>

// the card is writable between these (calls nest, any thread)
void CG_Begin( void );
void CG_End( void );
void CG_Shutdown( void ); // read-only again, now

// should this file be written beside the old one, then take its place?
bool CG_Atomic( const char *path );
void CG_TempName( const char *path, char *out, size_t size );
// put the finished file in place (or, !good, throw it away and keep the old one)
bool CG_Commit( int fd, const char *temp, const char *path, bool good );

#endif // CARDGUARD_H
