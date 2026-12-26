/*
 * music.h - what the stats panel asks of the music player. Half-Life's
 * music is MP3 files that the engine decodes itself, on the game's
 * thread: it counts as the game's own load (snd_rpi.c reports none).
 */
#ifndef RHL_MUSIC_H
#define RHL_MUSIC_H

/* The music's load so far: CPU seconds spent producing it, and seconds
 * of audio produced. Their ratio is the share of one core. */
void rm_load(double *cpu_seconds, double *audio_seconds);

#endif
