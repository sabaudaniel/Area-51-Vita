//==============================================================================
//  movieplayer_vita.cpp -- see movieplayer_vita.hpp.
//
//  sceAvPlayer reads the file and decodes on its own threads. Decode(), called
//  once per rendered frame, takes the picture that is due and draws it with the
//  blit program; the GPU reads the decoder's YUV picture itself, so there is no
//  copy and no new shader. A thread hands the sound to an audio port of its own:
//  the mixer (vita_mixer.cpp) keeps the main port and is not involved.
//
//  The decoder reuses a picture's memory after the next one was taken, and Close
//  frees it. Both first wait until the GPU has finished the frames that read it.
//==============================================================================
#include "MoviePlayer.hpp"
#include "movie_gain_vita.hpp"
#include "vita_gxm.hpp"
#include "vita_queue.hpp"
#include "vita_log.hpp"
#include <psp2/avplayer.h>
#include <psp2/audioout.h>
#include <psp2/sysmodule.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <malloc.h>
#include <string.h>

s32  vita_config_Int     ( const char* pKey, s32 Default );     // vita_engine.cpp
void vita_thread_Register( int Uid, const char* pName );

movie_player Movie;                 // the game's one player (Bink build: MoviePlayer_Bink.cpp)

#define MOVIE_DIR       "ux0:data/area51/movies/"
#define MAX_SAMPLES     2048        // per block of sound (AAC: 1024)
#define STUCK_CALLS     600         // Decode calls without a new picture (10 s at 60 FPS) before giving up

static SceAvPlayerHandle    s_Player;               // 0: none
static char                 s_Path[128];
static xbool                s_bBackground;          // behind the menus: fills the screen
static xbool                s_bPicture;             // s_Tex holds one
static SceGxmTexture        s_Tex;
static s32                  s_Stuck;

// Sound thread
static SceUID               s_SoundThread = -1;
static volatile int         s_bStopSound;
static volatile int         s_SoundVolume = SCE_AUDIO_OUT_MAX_VOL;
static movie_gain           s_Gain;                 // the sound thread's, read by Stop after its end
static s16                  s_Sound[2][MAX_SAMPLES * 2] __attribute__((aligned(64)));

// For the log
static SceInt64             s_OpenUS, s_FirstUS;
static u32                  s_GpuWaitUS, s_Calls;
static volatile s32         s_SoundTime = -1;       // ms: time stamp of the block handed over last
static volatile s32         s_SoundBlocks, s_SoundError;
static s32                  s_LeadN, s_LeadSum, s_LeadMin, s_LeadMax;    // picture ahead of sound, ms

//==============================================================================
//  Memory. The pictures: video memory the GPU can read, or physically contiguous
//  main memory (which nothing else uses) if a level has left too little of it.
//==============================================================================

struct picture_block { void* pBase; SceUID Uid; };
static picture_block s_Blocks[16];

static void* AllocData( void*, uint32_t Align, uint32_t Size )
{
    void* p = memalign( (Align < 16) ? 16 : Align, Size );
    if( !p )
        vita_log( VB_RAM, "movie: %u KiB for the player not allocated", (unsigned)(Size >> 10) );
    return p;
}

static void FreeData( void*, void* p ) { free( p ); }

static void* AllocPicture( void*, uint32_t Align, uint32_t Size )
{
    static const struct { SceKernelMemBlockType Type; u32 Unit; const char* pName; } Kind[2] =
    {
        { SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW,           256 * 1024,  "video memory"      },
        { SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, 1024 * 1024, "contiguous memory" },
    };
    for( s32 i = 0; i < 16; i++ )
    {
        if( s_Blocks[i].pBase )
            continue;
        for( s32 k = 0; k < 2; k++ )
        {
            const u32 Unit  = MAX( Kind[k].Unit, Align );
            const u32 Bytes = (Size + Unit - 1) & ~(Unit - 1);
            SceKernelAllocMemBlockOpt Opt;
            memset( &Opt, 0, sizeof(Opt) );
            Opt.size      = sizeof(Opt);
            Opt.attr      = SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_ALIGNMENT;
            Opt.alignment = Unit;
            const SceUID Uid = sceKernelAllocMemBlock( "movie_picture", Kind[k].Type, Bytes, &Opt );
            void* pBase = NULL;
            int   r     = Uid;
            if( Uid >= 0 )
            {
                sceKernelGetMemBlockBase( Uid, &pBase );
                r = sceGxmMapMemory( pBase, Bytes, (SceGxmMemoryAttribFlags)(SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE) );
                if( r >= 0 )
                {
                    s_Blocks[i].Uid   = Uid;
                    s_Blocks[i].pBase = pBase;
                    vita_log( VB_INFO, "movie: picture memory %u KiB (align %u) in %s", (unsigned)(Bytes >> 10), (unsigned)Align, Kind[k].pName );
                    return pBase;
                }
                sceKernelFreeMemBlock( Uid );
            }
            vita_log( VB_VMEM, "movie: %u KiB of %s not available (0x%08X)", (unsigned)(Bytes >> 10), Kind[k].pName, (unsigned)r );
        }
        break;
    }
    return NULL;
}

static void FreePicture( void*, void* p )
{
    for( s32 i = 0; p && i < 16; i++ )
        if( s_Blocks[i].pBase == p )
        {
            sceGxmUnmapMemory( p );
            sceKernelFreeMemBlock( s_Blocks[i].Uid );
            s_Blocks[i].pBase = NULL;
            return;
        }
}

// Every frame before the one being built is off the GPU.
static void WaitForGpu( void )
{
    vita_queue_sync( "a movie picture" );
    s_GpuWaitUS += vita_gxm_wait_frame_done( vita_gxm_frame_number() - 1 );
}

//==============================================================================
//  Sound
//==============================================================================

// The movies are quiet as they are on the disc (-12 to -19 LUFS) although their peaks are near
// full scale, and a port cannot make sound louder. config.ini MovieGain: percent, 100 leaves
// the sound as it is.
static s32 GainPercent( void )
{
    static const s32 s_Percent = vita_config_Int( "MovieGain", 200 );
    return MINMAX( 100, s_Percent, 800 );
}

static int SoundThread( SceSize, void* )
{
    const s32 Percent = GainPercent();
    s_Gain.Init( Percent / 100.0f );
    int Port = -1, Volume = -1, Rate = 0, Samples = 0, Channels = 0, Turn = 0;
    while( !s_bStopSound )
    {
        SceAvPlayerFrameInfo Info;
        memset( &Info, 0, sizeof(Info) );
        if( !sceAvPlayerGetAudioData( s_Player, &Info ) || !Info.pData )
        {
            sceKernelDelayThread( 2000 );
            continue;
        }
        const int C = Info.details.audio.channelCount;
        const int N = (C > 0) ? (int)( Info.details.audio.size / (2 * C) ) : 0;
        if( C < 1 || C > 2 || N < 1 || N > MAX_SAMPLES )
        {
            s_SoundError = -1;
            sceKernelDelayThread( 2000 );
            continue;
        }
        if( Port < 0 || C != Channels || N != Samples || (int)Info.details.audio.sampleRate != Rate )
        {
            if( Port >= 0 )
                sceAudioOutReleasePort( Port );
            Channels = C, Samples = N, Rate = Info.details.audio.sampleRate, Volume = -1;
            Port = sceAudioOutOpenPort( SCE_AUDIO_OUT_PORT_TYPE_BGM, N, Rate, (C == 2) ? SCE_AUDIO_OUT_MODE_STEREO : SCE_AUDIO_OUT_MODE_MONO );
            vita_log( VB_INFO, "movie: sound %d Hz, %d channel(s), %d samples per block, port 0x%08X; gain %d%%, volume %d%%", Rate, C, N, (unsigned)Port,
                      (int)Percent, s_SoundVolume * 100 / SCE_AUDIO_OUT_MAX_VOL );
            s_Gain.Init( Percent / 100.0f );
        }
        if( Port >= 0 && Volume != s_SoundVolume )
        {
            Volume = s_SoundVolume;
            int Both[2] = { Volume, Volume };
            sceAudioOutSetVolume( Port, (SceAudioOutChannelFlag)(SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH), Both );
        }
        // The port plays from this memory until the next block has been taken
        if( Percent == 100 || (N % movie_gain::PIECE) )
            memcpy( s_Sound[Turn], Info.pData, N * C * 2 );
        else
            s_Gain.Apply( s_Sound[Turn], (const s16*)Info.pData, N, C );
        s_SoundTime = (s32)Info.timeStamp;
        s_SoundBlocks++;
        const int r = (Port >= 0) ? sceAudioOutOutput( Port, s_Sound[Turn] ) : Port;
        Turn ^= 1;
        if( r < 0 )                             // no sound: keep the time, the pictures follow it
        {
            s_SoundError = r;
            sceKernelDelayThread( (SceUInt)( N * 1000000ll / MAX( Rate, 1 ) ) );
        }
    }
    if( Port >= 0 )
    {
        sceAudioOutOutput( Port, NULL );        // until the last block has played
        sceAudioOutReleasePort( Port );
    }
    return 0;
}

//==============================================================================

movie_private::movie_private( void )
{
    m_IsRunning = FALSE;
    Init();
}

void movie_private::Init( void )
{
    if( m_IsRunning )
        Close();
    m_IsFinished = TRUE;  m_IsLooped = FALSE;  m_IsPaused = FALSE;  m_nBitmaps = 0;
    m_Width = 0;  m_Height = 0;  m_CurrentFrame = 0;  m_FrameCount = 0;
    m_Language = 0;  m_Pos.Set( 0, 0, 0 );
    SetVolume( 1.0f );
}

//==============================================================================

xbool movie_private::Start( void )
{
    SceAvPlayerInitData Data;
    memset( &Data, 0, sizeof(Data) );
    Data.memoryReplacement.allocate          = AllocData;
    Data.memoryReplacement.deallocate        = FreeData;
    Data.memoryReplacement.allocateTexture   = AllocPicture;
    Data.memoryReplacement.deallocateTexture = FreePicture;
    Data.basePriority                = 125;     // above the game: short bursts, the decoding is in hardware
    Data.numOutputVideoFrameBuffers  = 3;
    Data.autoStart                   = SCE_TRUE;

    s_OpenUS   = sceKernelGetProcessTimeWide();
    s_FirstUS  = 0;
    s_bPicture = FALSE;
    s_Stuck    = 0;
    s_GpuWaitUS = s_Calls = 0;
    s_SoundTime = -1;  s_SoundBlocks = 0;  s_SoundError = 0;
    s_LeadN = s_LeadSum = 0;  s_LeadMin = S32_MAX;  s_LeadMax = S32_MIN;
    m_CurrentFrame = 0;

    s_Player = sceAvPlayerInit( &Data );
    if( s_Player == 0 || ((u32)s_Player & 0xFFFF0000) == 0x806A0000 )
    {
        vita_log( VB_INFO, "movie: sceAvPlayerInit failed (0x%08X)", (unsigned)s_Player );
        s_Player = 0;
        return FALSE;
    }
    const int r = sceAvPlayerAddSource( s_Player, s_Path );
    if( r < 0 )
    {
        vita_log( VB_INFO, "movie: %s not opened (0x%08X)", s_Path, (unsigned)r );
        sceAvPlayerClose( s_Player );
        s_Player = 0;
        return FALSE;
    }
    const int l = m_IsLooped ? sceAvPlayerSetLooping( s_Player, SCE_TRUE ) : 0;

    s_bStopSound  = 0;
    s_SoundThread = sceKernelCreateThread( "area51_movie_sound", SoundThread, 100, 32 * 1024, 0, 0, NULL );
    if( s_SoundThread >= 0 )
    {
        const int t = sceKernelStartThread( s_SoundThread, 0, NULL );
        if( t < 0 )
        {
            sceKernelDeleteThread( s_SoundThread );
            s_SoundThread = t;
        }
    }
    if( s_SoundThread < 0 )
        vita_log( VB_INFO, "movie: no sound thread (0x%08X)", (unsigned)s_SoundThread );

    vita_log( VB_INFO, "movie: %s opened in %.1f ms%s (looping 0x%08X)", s_Path,
              (sceKernelGetProcessTimeWide() - s_OpenUS) / 1000.0, m_IsLooped ? ", looped" : "", (unsigned)l );
    return TRUE;
}

//==============================================================================

void movie_private::Stop( void )
{
    if( !s_Player )
        return;
    const SceInt64 T0 = sceKernelGetProcessTimeWide();
    s_bStopSound = 1;
    if( s_SoundThread >= 0 )
    {
        sceKernelWaitThreadEnd( s_SoundThread, NULL, NULL );
        sceKernelDeleteThread( s_SoundThread );
        s_SoundThread = -1;
    }
    const u32 WaitUS = s_GpuWaitUS;
    WaitForGpu();
    s_bPicture = FALSE;
    sceAvPlayerStop ( s_Player );
    sceAvPlayerClose( s_Player );
    s_Player = 0;

    const SceInt64 T1 = sceKernelGetProcessTimeWide();
    vita_log( VB_INFO, "movie: %s closed in %.1f ms: %d pictures in %.1f s, the first after %.0f ms; waited for the GPU %.2f ms per frame; "
              "sound: %d blocks, error 0x%08X, limiter on in %.0f%% (down to %.0f%% of the gain); picture ahead of sound %.0f ms (%d..%d)", s_Path,
              (T1 - T0) / 1000.0, (int)m_CurrentFrame, (T0 - s_OpenUS) / 1000000.0, s_FirstUS ? (s_FirstUS - s_OpenUS) / 1000.0 : -1.0,
              WaitUS / 1000.0 / MAX( s_Calls, 1u ), (int)s_SoundBlocks, (unsigned)s_SoundError,
              s_Gain.Limited * 100.0 / MAX( s_Gain.Pieces, 1 ), (s_Gain.Wanted > 0.0f) ? s_Gain.Lowest * 100.0 / s_Gain.Wanted : 100.0,
              s_LeadN ? (f64)s_LeadSum / s_LeadN : 0.0, (int)(s_LeadN ? s_LeadMin : 0), (int)(s_LeadN ? s_LeadMax : 0) );
}

//==============================================================================

xbool movie_private::Open( const char* pFilename, xbool PlayResident, xbool IsLooped )
{
    (void)PlayResident;
    if( m_IsRunning )
        Close();

    // "MenuBackground_640x480_30" or "_15" (FPSCap 30): one file for both
    char Name[64];
    x_strncpy( Name, pFilename, sizeof(Name) - 1 );
    Name[ sizeof(Name) - 1 ] = 0;
    if( char* p = strstr( Name, "_640x480" ) )
        *p = 0;
    x_sprintf( s_Path, MOVIE_DIR "%s.mp4", Name );

    m_IsFinished = TRUE;
    SceIoStat Stat;
    const int Found = sceIoGetstat( s_Path, &Stat );
    if( Found < 0 )
    {
        vita_log( VB_INFO, "movie: %s is not on the card (0x%08X): skipped", s_Path, (unsigned)Found );
        return FALSE;
    }

    static xbool s_bLoaded = FALSE;
    if( !s_bLoaded )
    {
        const int r = sceSysmoduleLoadModule( SCE_SYSMODULE_AVPLAYER );
        vita_log( VB_INFO, "movie: player module loaded (0x%08X)", (unsigned)r );
        if( r < 0 )
            return FALSE;
        s_bLoaded = TRUE;
    }

    s_bBackground = !x_stricmp( Name, "MenuBackground" ) || !x_stricmp( Name, "StartScreen" );
    m_IsLooped    = IsLooped;
    m_IsPaused    = FALSE;
    m_Width       = 640;
    m_Height      = 480;
    if( !Start() )
        return FALSE;
    m_IsFinished  = FALSE;
    m_IsRunning   = TRUE;
    return TRUE;
}

//==============================================================================

void movie_private::Close( void )
{
    Stop();
    m_IsRunning  = FALSE;
    m_IsFinished = TRUE;
}

void movie_private::Kill         ( void )             { Close(); }
void movie_private::Shutdown     ( void )             { Close(); }
void movie_private::ReleaseBitmap( xbitmap* pBitmap ) { (void)pBitmap; }

void movie_private::SetVolume( f32 Volume )
{
    m_Volume      = Volume;
    s_SoundVolume = (int)( MINMAX( 0.0f, Volume, 1.0f ) * SCE_AUDIO_OUT_MAX_VOL );
}

void movie_private::Pause( void )
{
    if( s_Player && !m_IsPaused )
    {
        sceAvPlayerPause( s_Player );
        m_IsPaused = TRUE;
    }
}

void movie_private::Resume( void )
{
    if( s_Player && m_IsPaused )
    {
        sceAvPlayerResume( s_Player );
        m_IsPaused = FALSE;
    }
}

//==============================================================================
//  The picture that is due, on the frame being built
//==============================================================================

struct movie_job
{
    SceGxmTexture   Tex;
    f32             Dst[4];         // pixels of the panel
};

static void MovieJob( const void* pData )
{
    const movie_job& J = *(const movie_job*)pData;
    const f32 UV[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
    sceGxmSetYuvProfile( vita_gxm_context(), 0, SCE_GXM_YUV_PROFILE_BT601_STANDARD );   // CSC0
    vita_gxm_blit( &J.Tex, J.Dst, UV, NULL );
}

xbitmap* movie_private::Decode( void )
{
    if( !s_Player || m_IsFinished )
        return NULL;
    s_Calls++;
    if( !s_bBackground )
        sceKernelPowerTick( SCE_KERNEL_POWER_TICK_DEFAULT );    // no buttons for minutes: keep the screen on

    // Taking a picture hands the last one's memory back to the decoder
    if( s_bPicture )
        WaitForGpu();
    SceAvPlayerFrameInfo Info;
    memset( &Info, 0, sizeof(Info) );
    if( sceAvPlayerGetVideoData( s_Player, &Info ) && Info.pData )
    {
        const u32 W = Info.details.video.width, H = Info.details.video.height;
        if( m_CurrentFrame == 0 )
        {
            s_FirstUS = sceKernelGetProcessTimeWide();
            vita_log( VB_INFO, "movie: first picture %ux%u after %.0f ms", (unsigned)W, (unsigned)H, (s_FirstUS - s_OpenUS) / 1000.0 );
        }
        const int r = sceGxmTextureInitLinear( &s_Tex, Info.pData, SCE_GXM_TEXTURE_FORMAT_YVU420P2_CSC0, W, H, 0 );
        if( r < 0 )
            vita_log( VB_INFO, "movie: picture %ux%u is no texture (0x%08X)", (unsigned)W, (unsigned)H, (unsigned)r );
        else
        {
            sceGxmTextureSetMinFilter( &s_Tex, SCE_GXM_TEXTURE_FILTER_LINEAR );
            sceGxmTextureSetMagFilter( &s_Tex, SCE_GXM_TEXTURE_FILTER_LINEAR );
            sceGxmTextureSetUAddrMode( &s_Tex, SCE_GXM_TEXTURE_ADDR_CLAMP );
            sceGxmTextureSetVAddrMode( &s_Tex, SCE_GXM_TEXTURE_ADDR_CLAMP );
        }
        s_bPicture = (r >= 0);
        m_Width    = W;
        m_Height   = H;
        m_CurrentFrame++;
        s_Stuck    = 0;
        if( s_SoundTime >= 0 )
        {
            const s32 Lead = (s32)Info.timeStamp - s_SoundTime;
            s_LeadN++;
            s_LeadSum += Lead;
            s_LeadMin  = MIN( s_LeadMin, Lead );
            s_LeadMax  = MAX( s_LeadMax, Lead );
        }
    }
    else if( !m_IsPaused )
    {
        const xbool bStuck = ++s_Stuck >= STUCK_CALLS;
        if( bStuck )
            vita_log( VB_INFO, "movie: %s: no new picture for %d frames, given up", s_Path, STUCK_CALLS );
        if( bStuck || !sceAvPlayerIsActive( s_Player ) )
        {
            // The end. A looped movie comes here only if the player did not loop by itself.
            if( bStuck || !m_IsLooped || m_CurrentFrame == 0 )
                m_IsFinished = TRUE;
            else
            {
                Stop();
                if( !Start() )
                    m_IsFinished = TRUE;
            }
        }
    }

    if( s_bPicture )
    {
        // The menus are 4:3 pages stretched over the panel, their backgrounds with them. A movie
        // keeps its own shape, black at the sides (config.ini MovieStretch = 1: stretched too).
        static const s32 s_Stretch = vita_config_Int( "MovieStretch", 0 );
        const f32 W = (s_bBackground || s_Stretch) ? (f32)VITA_SCREEN_W : (f32)( (VITA_SCREEN_H * 4 + 2) / 3 );
        movie_job J;
        J.Tex    = s_Tex;
        J.Dst[0] = (VITA_SCREEN_W - W) * 0.5f;
        J.Dst[1] = 0.0f;
        J.Dst[2] = (VITA_SCREEN_W + W) * 0.5f;
        J.Dst[3] = (f32)VITA_SCREEN_H;
        vita_queue_push( MovieJob, &J, sizeof(J) );
    }
    return NULL;
}
