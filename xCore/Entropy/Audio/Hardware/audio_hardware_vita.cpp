//==============================================================================
//  audio_hardware_vita.cpp -- the audio backend (audio_hardware.hpp) on the Vita
//
//  Channels are acquired and released as on the Xbox (audio_hardware_xbox.cpp),
//  so the channel manager and voice manager run normally; audio RAM is ordinary
//  memory, as on the Xbox, so packages load.
//
//  Sound (2026-12-23) goes through the software mixer (vita/src/vita_mixer.cpp)
//  with volume, pan and pitch (slow motion too); it also says where a sound is and when it has ended.
//  Samples in memory (HOT) play from where they are. A stream (COLD: music,
//  speech, ambience) plays from its 64 KiB ring buffer per side, refilled in
//  halves by UpdateStream; a stereo one is a single mixer voice, the left
//  channel's. AudioMixer in config.ini: 1 all, 2 only samples in memory,
//  0 silent as before (also when there is no audio port).
//  GetAudioLevel stays 0 on purpose: no player ever sees it (see there).
//
//  Silent clock (2026-12-21): with positions stuck at 0 and channels never
//  ending, scripted dialogue and voice-timed cinemas waited forever (the
//  intro froze about 2 s in). What the mixer does not play yet keeps
//  time instead: samples played = elapsed time x sample rate (pauses
//  excluded, pitch ignored), and a non-looping sample ends after its length,
//  so voices progress and finish as they would with sound. A stream counts
//  as one pass of its whole length (its ring buffer loops on the Xbox, the
//  stream does not).
//==============================================================================

#include "audio_hardware.hpp"
#include "audio_stream_mgr.hpp"
#include "audio_voice_mgr.hpp"
#include "audio_channel_mgr.hpp"
#include <psp2/kernel/processmgr.h>
#include "vita_log.hpp"
#include "vita_mixer.hpp"

s32 vita_config_Int( const char* pKey, s32 Default );    // vita_engine.cpp

// Dev counters for streamed (cold) lines, so a script that waits on dialogue
// shows where it stalls. The audio and disc threads have 8 KiB stacks, too
// small for a formatted log line (that crashed the game), so they only count;
// the main thread reports them with the frame timing (vita_audio_StreamReport).
volatile s32 g_VitaStreamOpenFail = 0;      // audio_stream_mgr.cpp
volatile s32 g_VitaStreamWarmed   = 0;      // audio_stream_mgr.cpp
static volatile s32 s_nLoading = 0, s_nStarted = 0, s_nEnded = 0;
static volatile s32 s_LastLengthMS = 0;

#define MAX_HARDWARE_CHANNELS   (64)                        // as the Xbox

static channel s_Channels[ MAX_HARDWARE_CHANNELS ];
static s32     s_AudioRamUsed = 0;
static xbool   s_bMixer = FALSE;        // the mixer runs (else everything is on the silent clock)
static xbool   s_bStreams = FALSE;      // and it plays the streams too

// Half ring buffers read so far, per stream: set to 0 by InitChannelStreamed,
// counted by the disc thread once the data is in the ring (audio_stream_xbox.cpp).
s32 g_VitaStreamHalves[ MAX_AUDIO_STREAMS ];
static volatile s32 s_nRefills = 0;

#define RING_BLOCKS     (STREAM_BUFFER_SIZE * 2 / 36)       // 1820; the last 16 bytes are padding
#define HALF_BLOCKS     (STREAM_BUFFER_SIZE / 36)           // 910 whole ones in the first half, the next straddles

audio_hardware g_AudioHardware;

//------------------------------------------------------------------------------

audio_hardware::audio_hardware( void )
{
    m_FirstChannel   = s_Channels;
    m_LastChannel    = s_Channels + (MAX_HARDWARE_CHANNELS - 1);
    m_InterruptLevel = 0;
    m_InterruptState = FALSE;
    m_PitchFactor    = 1.0f;
    m_VolumeFactor   = 1.0f;
}

audio_hardware::~audio_hardware( void ) { }

//------------------------------------------------------------------------------
//  Channels on the mixer (Hardware.IsMixed). Voice number = channel index; the
//  right side of a stereo stream (IsMixed 2) belongs to the left one's voice.
//------------------------------------------------------------------------------
static s32 vita_ChannelIndex( const channel* pChannel ) { return (s32)( pChannel - s_Channels ); }

// After this the mixer no longer reads the sample, so its package may be freed.
static void vita_MixerStop( channel* pChannel )
{
    hardware_data& H = pChannel->Hardware;
    if( H.IsMixed == 1 )
        vita_mixer_stop( H.MixVoice );
    else if( H.IsMixed == 2 )
        vita_mixer_gain2( H.MixVoice, H.MixPlay, 0.0f, 0.0f );
    H.IsMixed = 0;
}

// As the mix bin volumes in audio_hardware_xbox.cpp: volume x pan per speaker,
// under 0.01 is silence. The Vita has two speakers: the rear ones (only used
// by the ProLogic setting; Z back right, W back left) go to their front side.
static void vita_ChannelGains( const channel* pChannel, f32& Left, f32& Right )
{
    const vector4& Pan = pChannel->Pan3d;
    Left  = pChannel->Volume * ( Pan.GetX() + 0.7071f * Pan.GetW() );
    Right = pChannel->Volume * ( Pan.GetY() + 0.7071f * Pan.GetZ() );
    if( Left  < 0.01f ) Left  = 0.0f;
    if( Right < 0.01f ) Right = 0.0f;
    if( Left  > 1.0f )  Left  = 1.0f;       // DSBVOLUME_MAX
    if( Right > 1.0f )  Right = 1.0f;
}

// As the pitch part of audio_hardware::Update in audio_hardware_xbox.cpp: the
// channel's pitch and the slow motion factor (PerceptionMgr), unless locked.
static s32 vita_ChannelRate( const channel* pChannel )
{
    const hot_sample* pS = pChannel->Sample.pHotSample;
    if( !pS )
        return 0;
    if( pChannel->pElement && pChannel->pElement->pVoice && pChannel->pElement->pVoice->bPitchLock )
        return pS->SampleRate;
    const s32 Rate = (s32)( (f32)pS->SampleRate * pChannel->Pitch * g_AudioHardware.GetPitchFactor() );
    return (Rate < 188) ? 188 : Rate;       // DSBFREQUENCY_MIN
}

static void vita_MixerSettings( channel* pChannel )
{
    const hardware_data& H = pChannel->Hardware;
    f32 Left, Right;
    vita_ChannelGains( pChannel, Left, Right );
    if( H.IsMixed == 1 )
    {
        vita_mixer_gain( H.MixVoice, Left, Right );
        vita_mixer_rate( H.MixVoice, vita_ChannelRate( pChannel ) );
    }
    else if( H.IsMixed == 2 ) vita_mixer_gain2( H.MixVoice, H.MixPlay, Left, Right );
}

static void vita_SetMixed( channel* pChannel, s32 Side, s32 Voice, u32 Play )
{
    pChannel->Hardware.IsMixed  = Side;
    pChannel->Hardware.MixVoice = Voice;
    pChannel->Hardware.MixPlay  = Play;
}

// Blocks of this stream that are in its ring (or were), from its start. All
// asked for and read: no limit, so a wrong length cannot make a voice wait forever.
static s32 vita_StreamValid( const audio_stream* pStream, s32 nHalves )
{
    if( pStream->StreamDone && (nHalves * pStream->ReadBufferSize >= pStream->WaveformCursor) )
        return 0x7FFFFFFF;
    return (nHalves / 2) * RING_BLOCKS + (nHalves & 1) * HALF_BLOCKS;
}

static s32 vita_StreamHalves( const audio_stream* pStream )
{
    return __atomic_load_n( &g_VitaStreamHalves[ pStream->Index ], __ATOMIC_ACQUIRE );
}

static void vita_MixerPlayStream( channel* pChannel )
{
    audio_stream* pStream = pChannel->StreamData.pStream;
    if( !s_bStreams || !pStream || pStream->Type == INACTIVE )
        return;
    channel* pLeft  = pStream->pChannel[ LEFT_CHANNEL ];
    channel* pRight = (pStream->Type == STEREO_STREAM) ? pStream->pChannel[ RIGHT_CHANNEL ] : NULL;
    if( (pChannel != pLeft) && (pChannel != pRight) )
        return;
    // A stereo one starts with the second of its two channels
    if( !pLeft->Hardware.IsStarted || (pRight && !pRight->Hardware.IsStarted) )
        return;
    const hot_sample* pS = pLeft->Sample.pHotSample;
    if( !pS || pS->CompressionType != ADPCM )
        return;

    f32 Left, Right, Left2 = 0.0f, Right2 = 0.0f;
    vita_ChannelGains( pLeft, Left, Right );
    if( pRight )
        vita_ChannelGains( pRight, Left2, Right2 );
    const s32 Voice = vita_ChannelIndex( pLeft );
    const u32 Play  = vita_mixer_stream( Voice, (const void*)pStream->ARAM[ LEFT_CHANNEL ][0],
                                         pRight ? (const void*)pStream->ARAM[ RIGHT_CHANNEL ][0] : NULL,
                                         STREAM_BUFFER_SIZE * 2, vita_StreamValid( pStream, vita_StreamHalves( pStream ) ),
                                         pS->nSamples, vita_ChannelRate( pLeft ), Left, Right, Left2, Right2 );
    vita_SetMixed( pLeft, 1, Voice, Play );
    if( pRight )
        vita_SetMixed( pRight, 2, Voice, Play );
}

static void vita_MixerPlay( channel* pChannel )
{
    if( pChannel->Type == COLD_SAMPLE )
    {
        vita_MixerPlayStream( pChannel );
        return;
    }
    const hot_sample* pS = pChannel->Sample.pHotSample;
    if( !s_bMixer || pChannel->Type != HOT_SAMPLE || !pS || !pS->AudioRam || pS->CompressionType != ADPCM )
        return;
    f32 Left, Right;
    vita_ChannelGains( pChannel, Left, Right );
    const s32 Voice = vita_ChannelIndex( pChannel );
    vita_SetMixed( pChannel, 1, Voice,
                   vita_mixer_play( Voice, (const void*)pS->AudioRam, pS->WaveformLength, pS->nSamples,
                                    pChannel->Hardware.IsLooped != FALSE, pS->LoopStart, pS->LoopEnd, vita_ChannelRate( pChannel ), Left, Right ) );
}

//------------------------------------------------------------------------------

void audio_hardware::Init( s32 MemSize )
{
    (void)MemSize;
    for( s32 i = 0; i < MAX_HARDWARE_CHANNELS; i++ )
    {
        s_Channels[i].Hardware.InUse     = FALSE;
        s_Channels[i].Hardware.IsStarted = FALSE;
        s_Channels[i].Hardware.IsMixed   = FALSE;
    }
    m_PitchFactor  = 1.0f;
    m_VolumeFactor = 1.0f;
    ASSERT( MAX_HARDWARE_CHANNELS == VITA_MIX_VOICES );     // voice = channel index
    const s32 Mode = vita_config_Int( "AudioMixer", 1 );
    s_bMixer   = Mode && vita_mixer_start();
    s_bStreams = s_bMixer && (Mode != 2);
    vita_log( VB_INFO, "audio: AudioMixer = %d (1 all sound, 2 no streams, 0 silent): %s", (int)Mode, s_bMixer ? "on" : "silent" );
}

void audio_hardware::Kill( void )
{
    for( s32 i = 0; i < MAX_HARDWARE_CHANNELS; i++ )
        vita_MixerStop( &s_Channels[i] );
    s_bMixer = s_bStreams = FALSE;      // the thread stays, and Init uses it again
}
void audio_hardware::ResizeMemory( s32 MemSize )  { (void)MemSize; }


// From the periodic thread every 10 ms for the channels of a stream, as the
// Xbox: tell the mixer what has arrived, and read the next half when the half
// it goes over has been played.
void audio_hardware::UpdateStream( channel* pChannel )
{
    if( !s_bStreams || !pChannel )
        return;
    // The hardware thread may release the channel meanwhile, hence the lock.
    // The read is asked for without it: that can wait for the disc.
    audio_stream* pRead = NULL;
    Lock();
    audio_stream* pStream = pChannel->StreamData.pStream;
    if( (pChannel->State == STATE_RUNNING) && (pChannel->Hardware.IsMixed == 1) && pStream &&
        (pStream->Type != INACTIVE) && (pStream->pChannel[ LEFT_CHANNEL ] == pChannel) )
    {
        const s32 Voice = pChannel->Hardware.MixVoice;
        const s32 nRead = vita_StreamHalves( pStream );
        const s32 nNext = (s32)( pStream->WaveformCursor / pStream->ReadBufferSize );   // the half to ask for
        vita_mixer_fill( Voice, vita_StreamValid( pStream, nRead ) );
        if( !pStream->StreamDone && (nRead >= nNext) )
        {
            const s32 Over = nNext - 2;         // the half it overwrites, and the first block after that
            const s32 Free = (Over < 0) ? 0 : (Over / 2) * RING_BLOCKS + ((Over & 1) ? RING_BLOCKS : HALF_BLOCKS + 1);
            if( vita_mixer_block( Voice ) >= Free )
                pRead = pStream;
        }
    }
    Unlock();
    if( pRead && g_AudioStreamMgr.ReadStream( pRead ) )
        s_nRefills++;
}

void audio_hardware::UpdateMP3   ( audio_stream* pStream ) { (void)pStream; }

//------------------------------------------------------------------------------
//  Audio RAM: main memory (the Xbox's was too).
//------------------------------------------------------------------------------

void* audio_hardware::AllocAudioRam( s32 nBytes )
{
    void* p = x_malloc( nBytes );
    if( p ) s_AudioRamUsed += nBytes;
    return p;
}

void audio_hardware::FreeAudioRam   ( void* pBuffer ) { x_free( pBuffer ); }
s32  audio_hardware::GetAudioRamFree( void )          { return 0x7FFFFFFF; }

//------------------------------------------------------------------------------
//  Channels
//------------------------------------------------------------------------------

s32      audio_hardware::NumChannels     ( void ) { return MAX_HARDWARE_CHANNELS; }
channel* audio_hardware::GetChannelBuffer( void ) { return s_Channels; }

xbool audio_hardware::AcquireChannel( channel* pChannel )
{
    ASSERT( !pChannel->Hardware.InUse );
    pChannel->Hardware.InUse = TRUE;
    return TRUE;
}

// Dev log: how each streamed sound ended and how much of it was played. Noted
// here by any thread, written by the main thread (vita_audio_StreamReport).
struct stream_end
{
    f32         At;                     // seconds since the start
    f32         Played, Length;         // seconds
    const char* pWhy;
    char        Name[40];
};
static stream_end   s_StreamEnds[ 32 ];
static s32          s_nStreamEnds = 0, s_nStreamEndsLogged = 0;
static const char*  s_pEndWhy = NULL;   // set by Update around its own releases

static void vita_NoteStreamEnd( channel* pChannel )
{
    const hot_sample* pS = pChannel->Sample.pHotSample;
    if( (pChannel->Type != COLD_SAMPLE) || !pChannel->Hardware.IsStarted || (pChannel->Hardware.IsMixed == 2) || !pS || (pS->SampleRate <= 0) )
        return;
    stream_end& E = s_StreamEnds[ __atomic_fetch_add( &s_nStreamEnds, 1, __ATOMIC_RELAXED ) & 31 ];
    E.At     = (f32)( (f64)sceKernelGetProcessTimeWide() / 1000000.0 );
    E.Played = (f32)g_AudioHardware.GetSamplesPlayed( pChannel ) / (f32)pS->SampleRate;
    E.Length = (f32)pS->nSamples / (f32)pS->SampleRate;
    E.pWhy   = s_pEndWhy ? s_pEndWhy : "stopped by the game";
    const char* pName = NULL;
    if( pChannel->pElement && pChannel->pElement->pVoice )
        pName = pChannel->pElement->pVoice->pDescriptorName;
    s32 i = 0;
    for( ; pName && pName[i] && (i < 39); i++ )
        E.Name[i] = pName[i];
    E.Name[i] = 0;
}

// As audio_hardware_xbox.cpp, less DirectSound: unlink a segue (and mark
// the queued next voice to start), and give a stream's slot back. Until
// 2026-12-21 the Vita only cleared InUse: every finished streamed line kept
// one of the MAX_AUDIO_STREAMS (4) slots, so the fifth line (the teller
// scientist's, before the pistol) never got one and the level script stalled.
void audio_hardware::ReleaseChannel( channel* pChannel )
{
    // Look for segue.
    if( pChannel->pElement && pChannel->pElement->pVoice )
    {
        voice* pVoice = pChannel->pElement->pVoice;
        voice* pNext  = pVoice->pSegueVoiceNext;
        voice* pPrev  = pVoice->pSegueVoicePrev;

        // Take it out of list
        if( pPrev )
        {
            pPrev->pSegueVoiceNext = NULL;
        }

        if( pNext && (pNext->StartQ == 0) )
        {
            // Mark the queued voice to start.
            pNext->StartQ          = 1;
            pNext->pSegueVoicePrev = NULL;
        }
    }

    if( pChannel->Hardware.InUse )
        vita_NoteStreamEnd( pChannel );
    vita_MixerStop( pChannel );

    if( pChannel->Hardware.InUse )
    {
        // Does this channel have a stream? If so, give its slot back.
        if( pChannel->StreamData.pStream && pChannel->StreamData.StreamControl )
        {
            g_AudioStreamMgr.ReleaseStream( pChannel->StreamData.pStream );
            pChannel->StreamData.pStream = NULL;
        }
    }

    pChannel->Hardware.InUse     = FALSE;
    pChannel->Hardware.IsStarted = FALSE;
    pChannel->Hardware.IsPaused  = FALSE;
}

void  audio_hardware::ClearChannel      ( channel* pChannel )                { vita_MixerStop( pChannel );  pChannel->Hardware.IsStarted = FALSE; }
void  audio_hardware::DuplicatePriority ( channel* pDest, channel* pSrc )    { pDest->Hardware.Priority = pSrc->Hardware.Priority; }
static s64 vita_Now( void ) { return (s64)sceKernelGetProcessTimeWide(); }

static const hot_sample* vita_Sample( const channel* pChannel )
{
    const hot_sample* p = pChannel->Sample.pHotSample;
    return (p && p->SampleRate > 0 && p->nSamples > 0) ? p : NULL;
}

// Microseconds of play so far (silent clock)
static s64 vita_PlayedUS( const channel* pChannel )
{
    const hardware_data& H = pChannel->Hardware;
    if( !H.IsStarted )
        return 0;
    const s64 End = H.IsPaused ? H.PauseAtUS : vita_Now();
    const s64 T = End - H.StartUS - H.PausedUS;
    return (T > 0) ? T : 0;
}

// As audio_hardware_xbox.cpp: active while acquired. A finished sample is
// released by Update (below), as the Xbox does when DirectSound stops it.
xbool audio_hardware::IsChannelActive( channel* pChannel )
{
    return pChannel->Hardware.InUse;
}

// Has this sample played to its end? (looping ones never do) The mixer knows
// for the ones it plays, the silent clock for the rest.
static xbool vita_IsFinished( const channel* pChannel )
{
    if( pChannel->Hardware.IsMixed )
        return vita_mixer_finished( pChannel->Hardware.MixVoice, pChannel->Hardware.MixPlay );
    const hot_sample* pS = vita_Sample( pChannel );
    if( !pChannel->Hardware.IsStarted || pChannel->Hardware.IsLooped || !pS )
        return FALSE;
    const s64 LengthUS = (s64)pS->nSamples * 1000000 / pS->SampleRate;
    return vita_PlayedUS( pChannel ) >= LengthUS;
}
// As UpdatePosition in audio_hardware_xbox.cpp: a voice released with a
// time (g_AudioMgr.Release( Id, Time ), e.g. the SMP's firing loop) sets
// ReleasePosition; once that many samples have played, the channel goes.
// Looped samples never finish, so without this they kept their channel.
static xbool vita_BeforeRelease( channel* pChannel )
{
    if( pChannel->ReleasePosition )
    {
        pChannel->PlayPosition = g_AudioHardware.GetSamplesPlayed( pChannel );
        if( pChannel->PlayPosition >= pChannel->ReleasePosition )
            return FALSE;
    }
    return TRUE;
}

void audio_hardware::StartChannel( channel* pChannel )
{
    hardware_data& H = pChannel->Hardware;
    if( H.IsStarted )
        return;
    H.IsStarted = TRUE;  H.IsPaused = FALSE;
    H.StartUS = vita_Now();  H.PausedUS = 0;  H.PauseAtUS = 0;
    vita_MixerPlay( pChannel );
    if( pChannel->Type == COLD_SAMPLE )
        s_nStarted++;
}
void  audio_hardware::StopChannel       ( channel* pChannel )                { vita_MixerStop( pChannel );  pChannel->Hardware.IsStarted = FALSE; }
void audio_hardware::PauseChannel( channel* pChannel )
{
    hardware_data& H = pChannel->Hardware;
    if( H.IsStarted && !H.IsPaused ) { H.IsPaused = TRUE;  H.PauseAtUS = vita_Now(); }
    if( H.IsMixed == 1 ) vita_mixer_pause( H.MixVoice, true );
}
void audio_hardware::ResumeChannel( channel* pChannel )
{
    hardware_data& H = pChannel->Hardware;
    if( H.IsStarted && H.IsPaused ) { H.IsPaused = FALSE;  H.PausedUS += vita_Now() - H.PauseAtUS; }
    if( H.IsMixed == 1 ) vita_mixer_pause( H.MixVoice, false );
}
void audio_hardware::InitChannel( channel* pChannel )
{
    // as audio_hardware_xbox.cpp: a sample with a loop end loops
    pChannel->Hardware.IsStarted = FALSE;
    pChannel->Hardware.IsLooped  = pChannel->Sample.pHotSample && (pChannel->Sample.pHotSample->LoopEnd != 0);
}
void audio_hardware::InitChannelStreamed( channel* pChannel )
{
    pChannel->Hardware.IsStarted = FALSE;
    pChannel->Hardware.IsLooped  = FALSE;   // one pass of the whole stream (see the top)
    if( pChannel->StreamData.pStream )      // before its first read is asked for
        __atomic_store_n( &g_VitaStreamHalves[ pChannel->StreamData.pStream->Index ], 0, __ATOMIC_RELEASE );
    const hot_sample* pS = vita_Sample( pChannel );
    s_nLoading++;
    s_LastLengthMS = pS ? (s32)( (s64)pS->nSamples * 1000 / pS->SampleRate ) : -1;
}
u32 audio_hardware::GetSamplesPlayed( channel* pChannel )
{
    const hot_sample* pS = vita_Sample( pChannel );
    if( !pS )
        return 0;
    if( pChannel->Hardware.IsMixed )
        return vita_mixer_played( pChannel->Hardware.MixVoice, pChannel->Hardware.MixPlay );
    return (u32)( vita_PlayedUS( pChannel ) * pS->SampleRate / 1000000 );
}

void  audio_hardware::SetReverbWetDryMix( f32 WetDryMix ) { (void)WetDryMix; }
f32   audio_hardware::GetAudioWetDryMix ( void )          { return 0.0f; }

void  audio_hardware::Lock  ( void ) { m_LockMutex.Acquire(); m_InterruptLevel++; }
void  audio_hardware::Unlock( void ) { m_InterruptLevel--; m_LockMutex.Release(); }

// Output level (Xbox: DirectSound peak). Unused on purpose: the HUD scanner bar
// it feeds is never drawn (hud_health::RenderVolScanner has no caller, on the
// Xbox neither), and the meter in main.cpp is debug-menu only.
s32 GetAudioLevel( void ) { return 0; }

//------------------------------------------------------------------------------
// Main thread only (vita_engine.cpp, with the frame timing): streamed-line
// counters, logged when they change, with the cold channels now waiting to
// start or playing (a line stuck waiting is how the tunnel stall showed).

void vita_audio_StreamReport( void )
{
    vita_mixer_log();

    const s32 nEnds = __atomic_load_n( &s_nStreamEnds, __ATOMIC_ACQUIRE );
    if( nEnds - s_nStreamEndsLogged > 32 )
        s_nStreamEndsLogged = nEnds - 32;
    for( ; s_nStreamEndsLogged < nEnds; s_nStreamEndsLogged++ )
    {
        const stream_end& E = s_StreamEnds[ s_nStreamEndsLogged & 31 ];
        vita_log( VB_INFO, "audio: at %.2f s stream %s ended: %.2f of %.2f s, %s", E.At, E.Name, E.Played, E.Length, E.pWhy );
    }
    static s32 s_Last[5] = { -1, -1, -1, -1, -1 };
    s32 nWaiting = 0, nPlaying = 0;
    for( s32 i = 0; i < MAX_HARDWARE_CHANNELS; i++ )
    {
        const channel& C = s_Channels[i];
        if( C.Hardware.InUse && C.Type == COLD_SAMPLE )
            (C.Hardware.IsStarted ? nPlaying : nWaiting)++;
    }
    const s32 Now[5] = { s_nLoading, (s32)g_VitaStreamWarmed, s_nStarted, s_nEnded, (s32)g_VitaStreamOpenFail };
    if( !x_memcmp( Now, s_Last, sizeof(Now) ) )
        return;                         // only when a count changed
    x_memcpy( s_Last, Now, sizeof(Now) );
    vita_log( VB_INFO, "audio: streamed lines so far: %d loading, %d first buffers read, %d started, %d ended, "
                       "%d files did not open; now %d waiting to start, %d playing (last length %d ms); %d refills",
              Now[0], Now[1], Now[2], Now[3], Now[4], nWaiting, nPlaying, (s32)s_LastLengthMS, (s32)s_nRefills );
}

//------------------------------------------------------------------------------
// Main thread only: a streamed sound found all MAX_AUDIO_STREAMS slots taken,
// so its voice is about to be freed. Log it and who holds the slots (the first
// 40 times). A holder whose channel no longer points back is a lost slot.

static const char* vita_VoiceName( const channel* pC )
{
    if( pC && pC->pElement && pC->pElement->pVoice && pC->pElement->pVoice->pDescriptorName )
        return pC->pElement->pVoice->pDescriptorName;
    return "?";
}

void vita_audio_LogNoStream( const channel* pRefused, const audio_stream* pStreams )
{
    static s32 s_nRefused = 0;
    if( ++s_nRefused > 40 )
        return;
    vita_log( VB_INFO, "audio: no stream slot for %s (refusal %d)", vita_VoiceName( pRefused ), s_nRefused );
    for( s32 i = 0; i < MAX_AUDIO_STREAMS; i++ )
    {
        const audio_stream& S = pStreams[i];
        const channel*      pC = S.pChannel[0];
        const xbool bHeld = pC && (pC->StreamData.pStream == &S);
        vita_log( VB_INFO, "audio:   slot %d: %s, %s%s", i, bHeld ? vita_VoiceName( pC ) : "LOST (channel moved on)",
                  (S.Type == STEREO_STREAM) ? "stereo" : "mono",
                  (bHeld && !pC->Hardware.IsStarted) ? ", not started" : "" );
    }
}

//------------------------------------------------------------------------------
// The channel state machine, run every 10 ms by the audio manager's hardware
// thread: a port of audio_hardware::Update in audio_hardware_xbox.cpp with the
// mixer and the silent clock in place of DirectSound. Until 2026-12-21 this was an empty
// stub, so no channel ever left STATE_STARTING: no sample started, finished or
// paused, and scripts waiting on dialogue (the tunnel guide) stalled.
// Volume, pan and pitch go to the mixer every time instead of by the Xbox's dirty
// bits: the game thread sets those without the lock, so one could get lost.

void audio_hardware::Update( void )
{
    // Ok to start sounds now? (set once per audio_mgr::Update, as on the Xbox)
    const xbool bCanStart = g_AudioHardware.GetDoHardwareUpdate();
    g_AudioHardware.ClearDoHardwareUpdate();
    xbool bQueueStart = FALSE;

    channel* pHead    = g_AudioChannelMgr.UsedList();
    channel* pChannel = pHead->Link.pPrev;      // lowest priority first, as the Xbox
    while( pChannel != pHead )
    {
        channel* pPrevChannel = pChannel->Link.pPrev;
        pChannel->Dirty = 0;
        vita_MixerSettings( pChannel );

        switch( pChannel->State )
        {
            case STATE_STARTING:
            {
                xbool bStart = bCanStart;
                if( pChannel->pElement && pChannel->pElement->pVoice && (pChannel->pElement->pVoice->StartQ == 2) )
                {
                    bStart      = TRUE;
                    bQueueStart = TRUE;
                }
                if( bStart )
                {
                    StartChannel( pChannel );
                    pChannel->State = STATE_RUNNING;
                }
                break;
            }
            case STATE_RUNNING:
                if( vita_IsFinished( pChannel ) || !vita_BeforeRelease( pChannel ) )
                {
                    if( pChannel->Type == COLD_SAMPLE )
                        s_nEnded++;
                    s_pEndWhy = vita_IsFinished( pChannel ) ? "played out" : "release time reached";
                    ReleaseChannel( pChannel );
                    s_pEndWhy = NULL;
                    pChannel->State = STATE_STOPPED;
                }
                break;
            case STATE_PAUSING:
                if( bCanStart ) { PauseChannel( pChannel );  pChannel->State = STATE_PAUSED; }
                break;
            case STATE_RESUMING:
                if( bCanStart ) { ResumeChannel( pChannel ); pChannel->State = STATE_RUNNING; }
                break;
            default:
                break;
        }
        pChannel = pPrevChannel;
    }

    // A queued sound has started: clear its queue flag (as the Xbox)
    if( bQueueStart )
    {
        for( pChannel = pHead->Link.pPrev; pChannel != pHead; pChannel = pChannel->Link.pPrev )
            if( pChannel->pElement && pChannel->pElement->pVoice && (pChannel->pElement->pVoice->StartQ == 2) )
                pChannel->pElement->pVoice->StartQ = 0;
    }
}
