/*
snd_rpi.c - Raspberry Half-Life sound output

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.
*/
#include "platform/platform.h"
#if XASH_SOUND == SOUND_RPI
#include <stdatomic.h>
#include "common.h"
#include "sound.h"
#include "hw/audio.h"
#include "hw/music.h"

/*
The engine mixes its sound into a ring buffer, a little ahead of where a sound
card would be reading it. The "card" is src/platform's audio thread (ALSA on the
Pi, a WAV file on a PC): for every chunk it takes the next frames out of the ring,
and clears them, so a stalled game falls silent instead of repeating itself.
Everything is 16-bit stereo at 44100 Hz, the output's own format.
*/

#define RING_FRAMES 16384 // 0.37 s, must be a power of two

static int16_t     ring[RING_FRAMES * 2];
static atomic_uint read_frames; // taken out so far
static atomic_int  paused;

// on the audio thread
static void SNDDMA_Source( int32_t *acc, int frames )
{
	uint pos = atomic_load( &read_frames );

	if( atomic_load( &paused ))
		return;

	for( int i = 0; i < frames; i++ )
	{
		const uint idx = (( pos + i ) & ( RING_FRAMES - 1 )) * 2;

		acc[i * 2] += ring[idx];
		acc[i * 2 + 1] += ring[idx + 1];
		ring[idx] = ring[idx + 1] = 0;
	}

	atomic_store( &read_frames, pos + frames );
}

static void SNDDMA_UpdatePos( void )
{
	snd.samplepos = ( atomic_load( &read_frames ) & ( RING_FRAMES - 1 )) * 2;
}

qboolean SNDDMA_Init( void )
{
	if( ra_init() < 0 )
	{
		Con_Printf( "No sound output found: playing silently\n" );
		return false;
	}

	memset( ring, 0, sizeof( ring ));
	atomic_store( &read_frames, 0 );
	atomic_store( &paused, 0 );

	snd.format.speed = SOUND_DMA_SPEED;
	snd.format.width = 2;
	snd.format.channels = 2;
	snd.buffer = (byte *)ring;
	snd.samples = RING_FRAMES * 2; // mono samples
	snd.samplepos = 0;
	snd.backend_name = "Raspberry Half-Life (ALSA)";
	snd.initialized = true;

	ra_set_source( SNDDMA_Source );
	return true;
}

void SNDDMA_Shutdown( void )
{
	if( !snd.initialized )
		return;

	snd.initialized = false;
	ra_set_source( NULL );
	ra_shutdown();
	snd.buffer = NULL;
}

void SNDDMA_BeginPainting( void )
{
	SNDDMA_UpdatePos();
}

void SNDDMA_Submit( void )
{
}

void SNDDMA_Activate( qboolean active )
{
	if( snd.initialized )
		atomic_store( &paused, !active );
}

// (the engine decodes the music on the game's thread: nothing to add for the stats)
void rm_load( double *cpu_seconds, double *audio_seconds )
{
	*cpu_seconds = *audio_seconds = 0.0;
}

// no microphone
qboolean VoiceCapture_Init( void ) { return false; }
void VoiceCapture_Shutdown( void ) { }
qboolean VoiceCapture_Activate( qboolean activate ) { return false; }
qboolean VoiceCapture_Lock( qboolean lock ) { return false; }
#endif // XASH_SOUND == SOUND_RPI
