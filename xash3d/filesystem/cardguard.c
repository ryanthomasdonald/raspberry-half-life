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
Four rules, the first two learnt on Raspberry DOOM:

1. The card's FAT partition is mounted read-only, and made writable only around
   writes. Mounted read-write, a FAT partition is marked "in use" until it is
   unmounted: a power cut then leaves a card other computers distrust.
   Half-Life writes in bursts, so the card goes back to read-only a moment after
   the last write.

2. A file (a savegame, the settings) is written under another name, flushed, and
   only then renamed over the old one: a power cut leaves the old file or the new
   one, never half of one.

3. The game doesn't wait for the card. A file is written to memory; closing it
   puts it in a queue, with the renames and deletions of the older saves, which a
   thread carries out in order. Who then asks for one of those files, or lists a
   folder, waits until the queue is empty (CG_Settle).

4. The .HL1/.HL2/.HL3 files in save/ are the running game's own scratch files,
   rewritten at each level change and autosave, and packed into every savegame:
   worthless once the game has stopped. They are kept in RAM (CG_Scratch).

RHL_BOOT_MOUNT names the mount point (the launcher sets it on the Pi). Without it,
on a PC, nothing is ever remounted; the rest is the same.
*/

#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <time.h>
#include <unistd.h>
#include "cardguard.h"

#define CG_OPTIONS "flush,umask=022" // of /etc/fstab's line, kept across remounts
#define CG_IDLE_MS 700

// something to do to the card
typedef struct cg_op_s
{
	struct cg_op_s *next;
	int            fd;    // write what is in this one to path; or -1:
	char           *path; // rename path to path2, or, without one, delete it
	char           *path2;
} cg_op_t;

static struct
{
	pthread_mutex_t lock;
	pthread_cond_t  wake;
	pthread_cond_t  settled; // the queue is empty
	cg_op_t         *queue;  // the first stays in it until it is done
	pthread_t       thread;
	bool            thread_up, quit;
	bool            writable;
	int             depth;
	unsigned int    writes; // finished so far
} cg = { .lock = PTHREAD_MUTEX_INITIALIZER, .wake = PTHREAD_COND_INITIALIZER, .settled = PTHREAD_COND_INITIALIZER };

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

static const char *CG_BaseName( const char *path )
{
	const char *slash = strrchr( path, '/' ), *backslash = strrchr( path, '\\' );

	if( backslash > slash )
		slash = backslash;
	return slash ? slash + 1 : path;
}

// the file at last, by rule 2
static bool CG_WriteFile( int from, const char *path )
{
	char    temp[4096 + 16];
	static char buf[65536]; // (one thread only)
	bool    good = true;
	ssize_t n;

	snprintf( temp, sizeof( temp ), "%s.rhltmp", path );

	const int to = open( temp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666 );

	if( to < 0 )
		return false;

	for( off_t at = 0; good; at += n )
	{
		n = pread( from, buf, sizeof( buf ), at );
		if( n == 0 )
			break;
		if( n < 0 || write( to, buf, n ) != n )
			good = false;
	}

	if( fsync( to ) != 0 )
		good = false;
	if( close( to ) != 0 )
		good = false;

	if( good && rename( temp, path ) == 0 )
		return true;

	unlink( temp );
	return false;
}

// (folders that share a number are listed once too often: no harm)
#define CG_FOLDERS 64
static atomic_uint cg_changes[CG_FOLDERS], cg_allchanges;

static unsigned int CG_FolderNumber( const char *folder, size_t len )
{
	unsigned int hash = 5381;

	while( len > 0 && folder[len - 1] == '/' )
		len--;
	for( size_t i = 0; i < len; i++ )
		hash = hash * 33 + tolower((unsigned char)folder[i] );
	return hash % CG_FOLDERS;
}

unsigned int CG_FolderChanges( const char *folder )
{
	return 1 + atomic_load( &cg_changes[CG_FolderNumber( folder, strlen( folder ))] ) + atomic_load( &cg_allchanges );
}

void CG_FoldersChanged( void )
{
	atomic_fetch_add( &cg_allchanges, 1 );
}

static void CG_Changed( const char *path )
{
	atomic_fetch_add( &cg_changes[CG_FolderNumber( path, CG_BaseName( path ) - path )], 1 );
}

// writes that didn't get onto the card: the stats panel says so (vid_rpi.c)
__attribute__(( visibility( "default" ))) atomic_int cg_failed;

static void CG_Do( const cg_op_t *op )
{
	if( op->fd >= 0 )
	{
		if( !CG_WriteFile( op->fd, op->path ))
		{
			atomic_fetch_add( &cg_failed, 1 );
			fprintf( stderr, "cardguard: couldn't write %s (%s): the old file, if any, is kept\n", op->path, strerror( errno ));
		}
	}
	else if( op->path2 )
	{
		if( rename( op->path, op->path2 ) != 0 && errno != ENOENT )
			fprintf( stderr, "cardguard: couldn't rename %s to %s: %s\n", op->path, op->path2, strerror( errno ));
	}
	else if( remove( op->path ) != 0 && errno != ENOENT )
		fprintf( stderr, "cardguard: couldn't delete %s: %s\n", op->path, strerror( errno ));

	CG_Changed( op->path );
	if( op->path2 )
		CG_Changed( op->path2 );
}

static void CG_FreeOp( cg_op_t *op )
{
	if( op->fd >= 0 )
		close( op->fd );
	free( op->path );
	free( op->path2 );
	free( op );
}

static void *CG_Thread( void *arg )
{
	(void)arg;
	pthread_mutex_lock( &cg.lock );
	while( !cg.quit || cg.queue )
	{
		cg_op_t *op = cg.queue;

		if( op )
		{
			pthread_mutex_unlock( &cg.lock );
			if( op->fd >= 0 || access( op->path, F_OK ) == 0 ) // (nothing to rename or delete: leave the card alone)
			{
				CG_Begin();
				CG_Do( op );
				CG_End();
			}
			pthread_mutex_lock( &cg.lock );

			cg.queue = op->next;
			CG_FreeOp( op );
			if( !cg.queue )
				pthread_cond_broadcast( &cg.settled );
			continue;
		}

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
		while( !cg.quit && !cg.queue && cg.depth == 0 && cg.writes == before
			&& pthread_cond_timedwait( &cg.wake, &cg.lock, &until ) == 0 );

		if( cg.quit || cg.queue || cg.depth > 0 || cg.writes != before )
			continue;

		CG_Remount( false );
		cg.writable = false; // (even if it failed: the next write starts afresh)
	}
	pthread_mutex_unlock( &cg.lock );
	return NULL;
}

// (with the lock held)
static bool CG_StartThread( void )
{
	if( !cg.thread_up )
	{
		cg.quit = false;
		cg.thread_up = pthread_create( &cg.thread, NULL, CG_Thread, NULL ) == 0;
	}
	return cg.thread_up;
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
	if( !CG_StartThread() && cg.depth == 0 ) // no thread: right away
	{
		CG_Remount( false );
		cg.writable = false;
	}
	pthread_cond_signal( &cg.wake );
	pthread_mutex_unlock( &cg.lock );
}

static void CG_Queue( int fd, const char *path, const char *path2 )
{
	cg_op_t *op = calloc( 1, sizeof( *op ));

	if( op )
	{
		op->fd = fd;
		op->path = strdup( path );
		op->path2 = path2 ? strdup( path2 ) : NULL;
	}
	if( !op || !op->path || ( path2 && !op->path2 ))
	{
		fprintf( stderr, "cardguard: out of memory: %s is left as it is\n", path );
		if( op ) CG_FreeOp( op );
		else if( fd >= 0 ) close( fd );
		return;
	}

	pthread_mutex_lock( &cg.lock );
	if( CG_StartThread( ))
	{
		cg_op_t **last = &cg.queue;

		while( *last )
			last = &( *last )->next;
		*last = op;
		pthread_cond_signal( &cg.wake );
		pthread_mutex_unlock( &cg.lock );
		return;
	}
	pthread_mutex_unlock( &cg.lock );

	// no thread: right away
	CG_Begin();
	CG_Do( op );
	CG_End();
	CG_FreeOp( op );
}

int CG_OpenWrite( const char *path )
{
	return memfd_create( CG_BaseName( path ), MFD_CLOEXEC );
}

void CG_CloseWrite( int fd, const char *path, bool good )
{
	if( good )
		CG_Queue( fd, path, NULL );
	else close( fd );
}

void CG_Rename( const char *from, const char *to )
{
	CG_Queue( -1, from, to );
}

void CG_Delete( const char *path )
{
	CG_Queue( -1, path, NULL );
}

void CG_Settle( const char *path )
{
	const char *name = path ? CG_BaseName( path ) : NULL;
	bool wait = false;

	pthread_mutex_lock( &cg.lock );
	for( const cg_op_t *op = cg.queue; op && !wait; op = op->next )
	{
		wait = !name || !strcasecmp( CG_BaseName( op->path ), name )
			|| ( op->path2 && !strcasecmp( CG_BaseName( op->path2 ), name ));
	}
	while( wait && cg.queue )
		pthread_cond_wait( &cg.settled, &cg.lock );
	pthread_mutex_unlock( &cg.lock );
}

/*
The scratch files: save/NAME.HL1 is DIR/name.HL1
*/
static char cg_scratch[64];

const char *CG_ScratchDir( void )
{
	if( !cg_scratch[0] )
	{
		strcpy( cg_scratch, "/tmp/rhl-save-XXXXXX" );
		if( !mkdtemp( cg_scratch ))
			cg_scratch[0] = 0;
	}
	return cg_scratch[0] ? cg_scratch : NULL;
}

bool CG_IsScratchName( const char *path )
{
	const size_t len = strlen( path );

	return len > 9 && !strncasecmp( path, "save", 4 ) && ( path[4] == '/' || path[4] == '\\' ) && !strpbrk( path + 5, "/\\" )
		&& !strncasecmp( path + len - 4, ".hl", 3 ) && ( isdigit((unsigned char)path[len - 1] ) || path[len - 1] == '?' );
}

bool CG_Scratch( const char *path, char *out, size_t size )
{
	if( !CG_IsScratchName( path ) || !CG_ScratchDir( ))
		return false;

	const int len = snprintf( out, size, "%s/%s", cg_scratch, path + 5 );

	if( len < 0 || (size_t)len >= size )
		return false;

	// (whatever the case it is asked for in)
	for( char *p = out + strlen( cg_scratch ); *p; p++ )
		*p = tolower((unsigned char)*p );
	memcpy( out + len - 3, "HL", 2 );
	return true;
}

static void CG_RemoveScratch( void )
{
	DIR *dir = cg_scratch[0] ? opendir( cg_scratch ) : NULL;

	if( dir )
	{
		for( struct dirent *e = readdir( dir ); e; e = readdir( dir ))
		{
			if( e->d_name[0] != '.' )
				unlinkat( dirfd( dir ), e->d_name, 0 );
		}
		closedir( dir );
		rmdir( cg_scratch );
	}
	cg_scratch[0] = 0;
}

void CG_Shutdown( void )
{
	pthread_mutex_lock( &cg.lock );
	cg.quit = true;
	const bool join = cg.thread_up;
	pthread_cond_signal( &cg.wake );
	pthread_mutex_unlock( &cg.lock );

	if( join )
		pthread_join( cg.thread, NULL );
	cg.thread_up = false; // (not before: finishing its queue, it would start another)

	if( cg.writable && cg.depth == 0 )
	{
		CG_Remount( false );
		cg.writable = false;
	}
	CG_RemoveScratch();
}
