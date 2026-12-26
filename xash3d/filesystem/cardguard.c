/*
cardguard.c - Raspberry Half-Life: writing to the SD card so that pulling the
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

/*
Two rules, both learnt on Raspberry DOOM:

1. The card's FAT partition is mounted read-only, and made writable only around
   writes. Mounted read-write, a FAT partition is marked "in use" until it is
   unmounted: a power cut then leaves a card other computers distrust.
   Half-Life writes in bursts (a level change saves a dozen files), so the card
   goes back to read-only a moment after the last write, on a thread of its own:
   that step waits for the card, and the game shouldn't.

2. A file that matters (a savegame, the settings) is written under another name,
   flushed, and only then renamed over the old one: a power cut leaves the old
   file or the new one, never half of one. The .HL1/.HL2/.HL3 files in save/ are
   the running game's own scratch files, rewritten at each level change and
   packed into every savegame: they are written directly.

RHL_BOOT_MOUNT names the mount point (the launcher sets it on the Pi). Without it,
on a PC, nothing is ever remounted.
*/

#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mount.h>
#include <time.h>
#include <unistd.h>
#include "cardguard.h"

#define CG_OPTIONS "flush,umask=022" // of /etc/fstab's line, kept across remounts
#define CG_IDLE_MS 700

static struct
{
	pthread_mutex_t lock;
	pthread_cond_t  wake;
	pthread_t       thread;
	bool            thread_up, quit;
	bool            writable;
	int             depth;
	unsigned int    writes; // finished so far
} cg = { .lock = PTHREAD_MUTEX_INITIALIZER, .wake = PTHREAD_COND_INITIALIZER };

static bool CG_Remount( bool writable )
{
	const char *m = getenv( "RHL_BOOT_MOUNT" );
	const unsigned long flags = MS_REMOUNT | MS_NOATIME | ( writable ? 0 : MS_RDONLY );

	if( !m || !*m )
		return true;

	if( mount( NULL, m, NULL, flags, CG_OPTIONS ) == 0 || mount( NULL, m, NULL, flags, NULL ) == 0 )
		return true;

	fprintf( stderr, "cardguard: couldn't make %s %s\n", m, writable ? "writable" : "read-only" );
	return false;
}

static void *CG_Thread( void *arg )
{
	(void)arg;
	pthread_mutex_lock( &cg.lock );
	while( !cg.quit )
	{
		if( !cg.writable || cg.depth > 0 )
		{
			pthread_cond_wait( &cg.wake, &cg.lock );
			continue;
		}

		// idle: quiet for a while?
		const unsigned int before = cg.writes;
		struct timespec until;

		clock_gettime( CLOCK_REALTIME, &until );
		until.tv_nsec += CG_IDLE_MS * 1000000L;
		until.tv_sec += until.tv_nsec / 1000000000L;
		until.tv_nsec %= 1000000000L;
		while( !cg.quit && cg.depth == 0 && cg.writes == before
			&& pthread_cond_timedwait( &cg.wake, &cg.lock, &until ) == 0 );

		if( cg.quit || cg.depth > 0 || cg.writes != before )
			continue;

		CG_Remount( false );
		cg.writable = false; // (even if it failed: the next write starts afresh)
	}
	pthread_mutex_unlock( &cg.lock );
	return NULL;
}

void CG_Begin( void )
{
	pthread_mutex_lock( &cg.lock );
	cg.depth++;
	if( !cg.writable )
	{
		CG_Remount( true );
		cg.writable = true;
	}
	pthread_mutex_unlock( &cg.lock );
}

void CG_End( void )
{
	pthread_mutex_lock( &cg.lock );
	if( cg.depth > 0 )
		cg.depth--;
	cg.writes++;
	if( !cg.thread_up )
	{
		cg.quit = false;
		cg.thread_up = pthread_create( &cg.thread, NULL, CG_Thread, NULL ) == 0;
	}
	if( !cg.thread_up && cg.depth == 0 ) // no thread: right away
	{
		CG_Remount( false );
		cg.writable = false;
	}
	pthread_cond_signal( &cg.wake );
	pthread_mutex_unlock( &cg.lock );
}

void CG_Shutdown( void )
{
	pthread_mutex_lock( &cg.lock );
	cg.quit = true;
	const bool join = cg.thread_up;
	cg.thread_up = false;
	pthread_cond_signal( &cg.wake );
	pthread_mutex_unlock( &cg.lock );

	if( join )
		pthread_join( cg.thread, NULL );

	if( cg.writable && cg.depth == 0 )
	{
		CG_Remount( false );
		cg.writable = false;
	}
}

bool CG_Atomic( const char *path )
{
	const char *ext = strrchr( path, '.' );

	return !( ext && strncasecmp( ext, ".hl", 3 ) == 0 && ext[3] >= '0' && ext[3] <= '9' && ext[4] == 0 );
}

void CG_TempName( const char *path, char *out, size_t size )
{
	snprintf( out, size, "%s.rhltmp", path );
}

bool CG_Commit( int fd, const char *temp, const char *path, bool good )
{
	if( fsync( fd ) != 0 )
		good = false;
	if( close( fd ) != 0 )
		good = false;

	if( good && rename( temp, path ) == 0 )
		return true;

	unlink( temp );
	return false;
}
