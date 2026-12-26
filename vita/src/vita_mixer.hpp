// vita_mixer.hpp -- software mixer: Xbox ADPCM samples in memory to sceAudioOut.
//
// One thread mixes 512 samples (10.7 ms) at 48 kHz stereo at a time. A voice is the audio
// backend's hardware channel of the same number (audio_hardware_vita.cpp).
//
// Rules: calls for one voice are serialised by the caller (g_AudioHardware.Lock); the mixer
// takes no lock, so a caller never waits for a whole mix. The sample's memory must stay valid
// until vita_mixer_stop returns: from then on the mixer does not read it.
#pragma once

enum { VITA_MIX_VOICES = 64, VITA_MIX_GRAIN = 512, VITA_MIX_RATE = 48000 };

bool     vita_mixer_start ( void );     // opens the port and starts the thread (once); false: no sound

// A sample in memory. Returns this play's number, for the calls that ask about it later.
unsigned vita_mixer_play  ( int voice, const void* adpcm, int bytes, int samples,
                            bool looped, int loop_start, int loop_end,  // in samples, cut to whole blocks as on the Xbox
                            int rate, float left, float right );

// A stream: ring is a ring buffer of bytes / 36 blocks that the caller refills, ring2 the same
// for the right side of a stereo stream (else NULL): both sides are one voice, so they cannot
// drift apart. valid = blocks that have arrived, counted from the start of the stream; the
// voice waits (silent) rather than play further. Blocks before vita_mixer_block may be overwritten.
unsigned vita_mixer_stream( int voice, const void* ring, const void* ring2, int bytes, int valid, int samples,
                            int rate, float left, float right, float left2, float right2 );
void     vita_mixer_fill  ( int voice, int valid );
int      vita_mixer_block ( int voice );

void     vita_mixer_gain  ( int voice, float left, float right );       // ramped over one mix
void     vita_mixer_gain2 ( int voice, unsigned play, float left, float right );    // of ring2
void     vita_mixer_rate  ( int voice, int rate );      // samples per second: pitch, slow motion
void     vita_mixer_pause ( int voice, bool paused );
void     vita_mixer_stop  ( int voice );
bool     vita_mixer_finished( int voice, unsigned play );   // played to its end (a looped one never does), or stopped
unsigned vita_mixer_played  ( int voice, unsigned play );   // samples so far, loops included
void     vita_mixer_speakers( bool on );            // the sound comes out of the Vita's own speakers: make it louder
void     vita_mixer_log   ( void );     // main thread, with the frame timing
