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
void CG_Shutdown( void ); // finishes the queue; read-only again, now

// A file for the card is written to memory (the descriptor) and closed with its
// path: a thread writes it, beside the old one, and then in its place. Not good:
// the old one stays
int  CG_OpenWrite( const char *path );
void CG_CloseWrite( int fd, const char *path, bool good );
// in the same queue
void CG_Rename( const char *from, const char *to );
void CG_Delete( const char *path );
// before reading a file (NULL: before listing a folder): wait for the queue, if it
// has anything to do with it
void CG_Settle( const char *path );

// How often the files in a folder have changed: nobody else writes to the card, so a
// list of them is good until this does
unsigned int CG_FolderChanges( const char *folder );
void CG_FoldersChanged( void ); // any of them, by other means than the queue

// The running game's own files, save/NAME.HL1..3, are in RAM: under what name?
bool CG_IsScratchName( const char *path ); // (a pattern, save/*.HL?, too)
bool CG_Scratch( const char *path, char *out, size_t size );
const char *CG_ScratchDir( void );

#endif // CARDGUARD_H
