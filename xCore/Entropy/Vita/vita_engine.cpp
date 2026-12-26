//==============================================================================
//  vita_engine.cpp -- the engine core (eng_*, Entropy.hpp) on the Vita
//
//  The main loop on the GPU. eng_Init starts the display (vita/src/vita_gxm.cpp)
//  and input; eng_PageFlip ends the frame's GPU scene and begins the next with a
//  clear. R2: draw_* and textures (vita_draw.cpp, vita_vram.cpp); the game's 3D
//  renderer arrives in R3-R7 (vita/docs/RENDERER_PLAN.md).
//
//  Screen space: the game sees the Xbox's 640x480 with g_b480P set, the
//  Xbox "480p widescreen" mode (16:9 projection on a 640x480 frame, main.cpp).
//  UI and HUD keep their Xbox layout; the draw layer scales 640x480 to 960x544.
//==============================================================================

#include "x_files.hpp"
#include "Entropy.hpp"
#include "vita_gxm.hpp"
#include "vita_queue.hpp"
#include "vita_work.hpp"
#include "vita_log.hpp"
#include "vita_sys.hpp"
#include "vita_config_edit.hpp"
#include <psp2/power.h>

#include <psp2/rtc.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/dmac.h>

//------------------------------------------------------------------------------
//  Screen globals (Xbox: Xbox.cpp)
//------------------------------------------------------------------------------

u32   g_PhysW   = 640;                  // game-side frame, scaled to the panel by the draw layer
u32   g_PhysH   = 480;
u32   g_PhysFPS = 60;                   // locked cap (vita_gxm); 60 by default since 2026-12-21 (measured to fit at 444-500 MHz), FPSCap = 30 in config.ini for 30
// Safe area: the Xbox's values for 640x480 progressive (Xbox.cpp: 85% of the
// width, 90% of the height), though the Vita panel has no overscan. The layout
// was made with these: dialogs sit at g_TEdge-10 and the HUD is inset by them,
// as in Xbox footage. Decided 2026-12-21.
u32   g_LEdge   = 48;                   // (640 - 640*0.85) / 2
u32   g_TEdge   = 24;                   // (480 - 480*0.90) / 2
u32   g_REdge   = 640 - 48;
u32   g_BEdge   = 480 - 24;
xbool g_b480P   = TRUE;                 // 16:9 projection (see top of file)

//------------------------------------------------------------------------------

static struct eng_state
{
    view    View;
    xcolor  BackColor;
    xbool   bInBegin;
    xbool   bInitialized;
    xtick   FrameTime[8];               // last 8 frame times, for eng_GetFPS
    s32     iFrame;
    xtick   LastFlip;
} s;

static xbool s_bGpu = FALSE;            // R1 GPU path running (vita_gxm_init_gpu)

// The back colour in the framebuffer's byte order: A8B8G8R8, R in the low byte.
static u32 BackColorABGR( void )
{
    return (u32)s.BackColor.R | ((u32)s.BackColor.G << 8) | ((u32)s.BackColor.B << 16);   // alpha 0: the glow mask starts empty (R8d)
}

//------------------------------------------------------------------------------
//  Dev auto-quit: ux0:data/area51/autoquit holds a number of seconds (text).
//  Without the file the game plays normally. Not in retail builds.
//------------------------------------------------------------------------------

static s32 s_AutoQuitSecs = 0;

static void ReadAutoQuit( void )
{
#if !defined(X_RETAIL)
    SceUID fd = sceIoOpen( "ux0:data/area51/autoquit", SCE_O_RDONLY, 0 );
    if( fd < 0 )
        return;
    char Text[16];
    s32  n = sceIoRead( fd, Text, sizeof(Text) - 1 );
    sceIoClose( fd );
    Text[ (n > 0) ? n : 0 ] = 0;
    s_AutoQuitSecs = x_atoi( Text );
    vita_log( VB_INFO, "autoquit: exiting after %d s (ux0:data/area51/autoquit)", (int)s_AutoQuitSecs );
#endif
}

//------------------------------------------------------------------------------
//  Dev captures: ux0:data/area51/capture holds seconds, comma or space
//  separated ("8,20"). At each, the frame on screen goes to cap_<s>.raw
//  (vita_gxm_capture). Not in retail builds.
//------------------------------------------------------------------------------

static s32 s_CapSecs[16];
static s32 s_nCaps, s_iCap;

static void ReadCaptures( void )
{
#if !defined(X_RETAIL)
    SceUID fd = sceIoOpen( "ux0:data/area51/capture", SCE_O_RDONLY, 0 );
    if( fd < 0 )
        return;
    char Text[128];
    s32  n = sceIoRead( fd, Text, sizeof(Text) - 1 );
    sceIoClose( fd );
    Text[ (n > 0) ? n : 0 ] = 0;
    const char* p = Text;
    while( *p && s_nCaps < 16 )
    {
        while( *p && (*p < '0' || *p > '9') ) p++;
        if( !*p ) break;
        s_CapSecs[ s_nCaps++ ] = x_atoi( p );
        while( *p >= '0' && *p <= '9' ) p++;
    }
    vita_log( VB_INFO, "capture: %d capture time(s) (ux0:data/area51/capture)", (int)s_nCaps );
#endif
}

static void CheckCaptures( void )
{
    if( s_iCap >= s_nCaps || vita_time_s() < (double)s_CapSecs[ s_iCap ] )
        return;
    vita_queue_wait();                  // RenderOverlap: the frame may still be on its way
    const s32 Secs = s_CapSecs[ s_iCap++ ];
    char Path[64];
    x_sprintf( Path, "ux0:data/area51/cap_%03d.raw", (int)Secs );
    const int us = vita_gxm_capture( Path );
    if( us < 0 )
        vita_log( VB_INFO, "capture: %s FAILED", Path );
    else
        vita_log( VB_INFO, "capture: %s (%.1f ms, the frame on screen at %d s; this frame is late by that much)",
                  Path, us / 1000.0, (int)Secs );
}

//------------------------------------------------------------------------------
//  Dev screenshots for matching a picture with the log: config.ini CapEvery = ms
//  (0 = off). From the first armed enemy drawn, a frame every CapEvery
//  ms goes to ux0:data/area51/shots.bin (header, then R5G6B5 pixels), written by a
//  background thread. g_VitaShot is the shot's number while its frame is rendered
//  (-1 otherwise), so rendering code can log what it draws there (Actor.cpp).
//------------------------------------------------------------------------------

s32   g_VitaShot      = -1;
xbool g_VitaArmedSeen = FALSE;

#if !defined(X_RETAIL)
s32 vita_config_Int( const char* pKey, s32 Default );

struct shot_header { u32 Magic; s32 Index, Ms, Width, Height, Overlap; };

static const s32     SHOT_MAX = 400;
static const s32     SHOT_PIXELS = VITA_SCREEN_W * VITA_SCREEN_H;
static shot_header   s_Shot;
static u32*          s_pShot;
static SceUID        s_ShotSema = -1;
static volatile s32  s_ShotBusy;        // 1 from the copy until the file is closed
static s32           s_ShotEvery = -1, s_ShotNext, s_nShots;

static int ShotThread( SceSize, void* )
{
    for( ;; )
    {
        sceKernelWaitSema( s_ShotSema, 1, NULL );
        u16* p = (u16*)s_pShot;         // in place: each result lies at or before its source
        for( s32 i = 0; i < SHOT_PIXELS; i++ )
        {
            const u32 C = s_pShot[i];   // R in the low byte
            const u16 Q = (u16)( ((C & 0xF8) << 8) | ((C >> 5) & 0x07E0) | ((C >> 19) & 0x1F) );
            __builtin_memcpy( p + i, &Q, 2 );
        }
        const SceUID fd = sceIoOpen( "ux0:data/area51/shots.bin", SCE_O_WRONLY | SCE_O_CREAT |
                                     (s_Shot.Index ? SCE_O_APPEND : SCE_O_TRUNC), 0666 );
        if( fd >= 0 )
        {
            sceIoWrite( fd, &s_Shot, sizeof(s_Shot) );
            sceIoWrite( fd, s_pShot, SHOT_PIXELS * 2 );
            sceIoClose( fd );
        }
        __sync_synchronize();
        s_ShotBusy = 0;
    }
    return 0;
}

// Every flip, on the game thread
static void CheckShots( void )
{
    if( s_ShotEvery < 0 )
    {
        s_ShotEvery = vita_config_Int( "CapEvery", 0 );
        if( s_ShotEvery > 0 )
        {
            const SceUID m = sceKernelAllocMemBlock( "shots", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, (SHOT_PIXELS * 4 + 4095) & ~4095, NULL );
            s_ShotSema     = sceKernelCreateSema( "shots", 0, 0, 1, NULL );
            const SceUID t = sceKernelCreateThread( "vita_shots", ShotThread, 0xB0, 0x4000, 0, 0, NULL );
            if( m < 0 || s_ShotSema < 0 || t < 0 || sceKernelGetMemBlockBase( m, (void**)&s_pShot ) < 0 )
                s_ShotEvery = 0;
            else
                sceKernelStartThread( t, 0, NULL );
            vita_log( VB_INFO, "shots: every %d ms, up to %d", (int)s_ShotEvery, (int)SHOT_MAX );
        }
    }
    if( s_ShotEvery <= 0 )
        return;
    const s32 Ms = (s32)( vita_time_s() * 1000.0 );
    if( g_VitaShot >= 0 )
    {
        vita_queue_wait();              // RenderOverlap: this frame's flip may still be on its way
        const SceInt64 T0  = sceKernelGetProcessTimeWide();
        const u32*     pFB = vita_gxm_last_frame_pixels();
        const SceInt64 T1  = sceKernelGetProcessTimeWide();
        if( pFB )
        {
            if( sceDmacMemcpy( s_pShot, pFB, SHOT_PIXELS * 4 ) < 0 )
                x_memcpy( s_pShot, pFB, SHOT_PIXELS * 4 );
            s_Shot.Magic   = 0x544F4853;    // "SHOT"
            s_Shot.Index   = g_VitaShot;
            s_Shot.Ms      = Ms;
            s_Shot.Width   = VITA_SCREEN_W;
            s_Shot.Height  = VITA_SCREEN_H;
            s_Shot.Overlap = vita_queue_overlaps() ? 1 : 0;
            __sync_synchronize();
            s_ShotBusy = 1;
            sceKernelSignalSema( s_ShotSema, 1 );
        }
        vita_log( VB_INFO, "shot %d taken: GPU wait %.1f ms, copy %.1f ms", (int)g_VitaShot, (T1 - T0) / 1000.0f,
                  (sceKernelGetProcessTimeWide() - T1) / 1000.0f );
        g_VitaShot = -1;
    }
    if( g_VitaArmedSeen && !s_ShotBusy && (s_nShots < SHOT_MAX) && (Ms >= s_ShotNext) )
    {
        g_VitaShot = s_nShots++;
        s_ShotNext = Ms + s_ShotEvery;
    }
}
#endif

//------------------------------------------------------------------------------
//  Dev watchdog: if no frame is presented for WATCHDOG_SECS, log it and fault on
//  purpose. The core dump then holds every thread's registers, so the hung main
//  thread's PC and stack show where it is stuck (a hang leaves no dump, and the
//  log just stops; first seen 2026-12-20 at about 81 s into a level). Level loads
//  present no frames for about 2.5 s, so the limit is far above that.
//------------------------------------------------------------------------------

#if !defined(X_RETAIL)
#define WATCHDOG_SECS   10
static volatile s32 s_FlipCount = 0;

static int WatchdogThread( SceSize Args, void* pArgp )
{
    (void)Args; (void)pArgp;
    s32 Last  = -1;
    s32 Still = 0;                      // half-seconds without a new frame
    for( ;; )
    {
        sceKernelDelayThread( 500 * 1000 );
        s32 Now = s_FlipCount;
        Still = (Now == Last && Now > 0) ? Still + 1 : 0;
        Last  = Now;
        if( Still >= WATCHDOG_SECS * 2 )
        {
            // No vita_log here: the hang may be inside the log's own lock (an SD
            // sync that never returns). A dump crashing in "vita_watchdog" with
            // R0 = 0xDEAD is this; the other threads show where the game is stuck.
            volatile u32 Marker = 0xDEAD;
            *(volatile u32*)0 = Marker;     // data abort in this thread: the dump shows the others as they are
        }
    }
    return 0;
}

static void StartWatchdog( void )
{
    // Highest user priority, so it still runs if a game thread spins.
    SceUID t = sceKernelCreateThread( "vita_watchdog", WatchdogThread, 64, 0x2000, 0, 0, NULL );
    if( t >= 0 )
        sceKernelStartThread( t, 0, NULL );
    else
        vita_log( VB_INFO, "watchdog: thread not created (0x%08X)", (unsigned)t );
}
#endif

//------------------------------------------------------------------------------

// Options in ux0:data/area51/config.ini (the game's options file) read
// before GXM starts; the game's own config reader ignores these keys.
//   FPSCap    = 30 | 60   locked frame rate (default 60); Port Settings menu
//   AimHold   = 0 | 1     aim down sights: toggle (default), hold; Port Settings menu (dlg_PortSettings.cpp)
//   RemasteredControls = 1 | 0  the Vita's buttons (default), the original ones; Port Settings menu
//   ReflectionsAB = 1     dev A/B: cube-map reflections off, then on, every 600 frames (vita_pipeline.inl)
//   Overclock = 1 | 0     raise clocks at boot (default 1, decided 2026-12-21)
//   MSAA      = 4 | 2 | 0 samples per pixel (default 0)
//   DetailFade = 0..1200  detail maps fade in over this many units before the 1200 cut-off (default 900)
//   RawMode   = 1 | 0 | 2  decals and particle sprites: draw (default), off, A/B every 600 frames (vita_Render.cpp)
//   MagentaBack = 1       clear to magenta: cracks in the world show magenta (main.cpp)
//   DebugInfo = 1         show the developer figures on screen (default 0; vita_DebugInfo)
// Returns Default when the file or key is missing.
s32 vita_config_Int( const char* pKey, s32 Default );   // main.cpp dev options

#define CONFIG_PATH "ux0:data/area51/config.ini"
#define CONFIG_TEMP "ux0:data/area51/config.tmp"
#define CONFIG_MAX  4096                // the whole file, terminator included

static SceUID s_ConfigLock = -1;        // a reader must not meet the moment the file is replaced (eng_Init makes it)

// The file's text into Text[CONFIG_MAX]. Returns its length, or the error if it cannot be opened or read.
static s32 ReadConfigText( char* pText )
{
    pText[0] = 0;
    if( s_ConfigLock >= 0 )
        sceKernelLockMutex( s_ConfigLock, 1, NULL );
    s32 n = sceIoOpen( CONFIG_PATH, SCE_O_RDONLY, 0 );
    if( n >= 0 )
    {
        const SceUID fd = n;
        n = sceIoRead( fd, pText, CONFIG_MAX - 1 );
        sceIoClose( fd );
        pText[ (n > 0) ? n : 0 ] = 0;
    }
    if( s_ConfigLock >= 0 )
        sceKernelUnlockMutex( s_ConfigLock, 1 );
    return n;
}

static s32 ReadConfigInt( const char* pKey, s32 Default )
{
    char Text[CONFIG_MAX];              // not static: the game and the render thread both read switches
    if( ReadConfigText( Text ) < 0 )
        return Default;
    const s32 KeyLen = x_strlen( pKey );
    for( const char* p = Text; p && *p; p = x_strchr( p, '\n' ) ? x_strchr( p, '\n' ) + 1 : NULL )
    {
        while( *p == ' ' || *p == '\t' ) p++;
        if( x_strncmp( p, pKey, KeyLen ) )
            continue;
        const char* q = p + KeyLen;
        while( *q == ' ' || *q == '\t' ) q++;
        if( *q != '=' )
            continue;
        return x_atoi( q + 1 );
    }
    return Default;
}

#if defined(X_RETAIL)
// Release builds read the players' settings only. Every other key is a test
// switch of the development builds and keeps its default.
s32 vita_config_Int( const char* pKey, s32 Default )
{
    static const char* const s_pPlayerKeys[] =
    {
        "FPSCap", "AimHold", "RemasteredControls", "ControllerDeadzoneLeft", "ControllerDeadzoneRight",  // Port Settings
        "DetailFade", "PointLightPixel", "SpriteLowRes", "Shadows", "MovieGain", "GameGain",
    };
    for( u32 i = 0; i < sizeof(s_pPlayerKeys) / sizeof(s_pPlayerKeys[0]); i++ )
        if( !x_strcmp( pKey, s_pPlayerKeys[i] ) )
            return ReadConfigInt( pKey, Default );
    return Default;
}
#else
s32 vita_config_Int( const char* pKey, s32 Default ) { return ReadConfigInt( pKey, Default ); }
#endif

// Before the first read. A stop between removing the old file and renaming the
// new one (below) leaves only the complete new one: take it.
static void InitConfig( void )
{
    s_ConfigLock = sceKernelCreateMutex( "vita_config", 0, 0, NULL );
    SceIoStat St;
    if( sceIoGetstat( CONFIG_PATH, &St ) < 0 && sceIoGetstat( CONFIG_TEMP, &St ) >= 0 )
        vita_log( VB_INFO, "config.ini: missing, config.tmp taken (0x%08X)", (unsigned)sceIoRename( CONFIG_TEMP, CONFIG_PATH ) );
}

// Changes one key in config.ini and leaves the rest of the file alone
// (vita_config_edit.hpp). Written beside, then replaced, so the settings
// survive a crash on the way. Game thread only.
xbool vita_config_SetInt( const char* pKey, s32 Value )
{
    static char Old[CONFIG_MAX], New[CONFIG_MAX];
    const s32 OldLen = ReadConfigText( Old );
    if( OldLen < 0 && OldLen != (s32)0x80010002 )       // no such file: start one. Any other error: do not replace what is there
    {
        vita_log( VB_INFO, "config.ini: %s not saved: reading failed (0x%08X)", pKey, (unsigned)OldLen );
        return FALSE;
    }
    const s32 NewLen = (OldLen >= CONFIG_MAX - 1) ? -1 : config_set_int( Old, pKey, Value, New, sizeof(New) );
    if( NewLen < 0 || (OldLen > 0 && (s32)strlen( Old ) != OldLen) )
    {
        vita_log( VB_INFO, "config.ini: %s not saved: the file is over %d bytes or not plain text", pKey, CONFIG_MAX - 1 );
        return FALSE;
    }

    const SceUID fd = sceIoOpen( CONFIG_TEMP, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666 );
    s32 r = (fd >= 0) ? sceIoWrite( fd, New, NewLen ) : fd;
    if( fd >= 0 )
    {
        const s32 Sync  = sceIoSyncByFd( fd, 0 );
        const s32 Close = sceIoClose( fd );
        if( r == NewLen && (Sync < 0 || Close < 0) )
            r = (Sync < 0) ? Sync : Close;
    }
    if( r != NewLen )
    {
        vita_log( VB_INFO, "config.ini: %s not saved: writing failed (0x%08X)", pKey, (unsigned)r );
        sceIoRemove( CONFIG_TEMP );
        return FALSE;
    }

    if( s_ConfigLock >= 0 )
        sceKernelLockMutex( s_ConfigLock, 1, NULL );
    sceIoRemove( CONFIG_PATH );
    r = sceIoRename( CONFIG_TEMP, CONFIG_PATH );
    if( s_ConfigLock >= 0 )
        sceKernelUnlockMutex( s_ConfigLock, 1 );
    if( r < 0 )
        vita_log( VB_INFO, "config.ini: renaming config.tmp failed (0x%08X)", (unsigned)r );
    return r >= 0;
}

//  DebugInfo (config.ini): 1 = the original's developer figures on screen: CPU/GPU bars (StatsMgr.cpp),
//  frame rate counts (HudObject.cpp), memory and level name while loading (ui_manager.cpp). 0 = default.
xbool vita_DebugInfo( void )
{
    static s32 s_On = -1;
    if( s_On < 0 )
        s_On = vita_config_Int( "DebugInfo", 0 ) ? 1 : 0;
    return s_On;
}

//  NpcHalfRate (config.ini; character::HalfRateSkip): 1 = default, 0 = off, 2 = A/B per timing report
xbool vita_NpcHalfRate( void )
{
    static s32 s_Mode = -1, s_Was = -1;
    if( s_Mode < 0 )
    {
        s_Mode = vita_config_Int( "NpcHalfRate", 1 );
        vita_log( VB_INFO, "npc logic: NpcHalfRate = %d (1 out of view every second frame, 0 all every frame, 2 A/B per timing report)", (int)s_Mode );
    }
    if( s_Mode != 2 )
        return s_Mode != 0;
    const s32 bOn = (vita_gxm_gpu_log_count() & 1) ? 1 : 0;
    if( s_Was != bOn )
        vita_log( VB_INFO, "NpcHalfRate A/B: %s from frame %u", bOn ? "ON" : "OFF", vita_gxm_frame_number() );
    s_Was = bOn;
    return bOn;
}

//  FxWorker (config.ini; fx_Mgr.cpp): 1 = default, 0 = off, 2 = A/B per timing report
xbool vita_FxWorker( void )
{
    static s32 s_Mode = -1, s_Was = -1;
    if( s_Mode < 0 )
    {
        s_Mode = vita_config_Int( "FxWorker", 1 );
        vita_log( VB_INFO, "effects: FxWorker = %d (1 their logic runs on the third core, 0 on the game thread, 2 A/B per timing report)", (int)s_Mode );
    }
    if( s_Mode != 2 )
        return s_Mode != 0;
    const s32 bOn = (vita_gxm_gpu_log_count() & 1) ? 1 : 0;
    if( s_Was != bOn )
        vita_log( VB_INFO, "FxWorker A/B: %s from frame %u", bOn ? "ON" : "OFF", vita_gxm_frame_number() );
    s_Was = bOn;
    return bOn;
}

//  NpcThink30 (config.ini; God.cpp): 1 = default, 0 = off, 2 = A/B, two timing reports each (apart from FxWorker)
xbool vita_NpcThink30( void )
{
    static s32 s_Mode = -1, s_Was = -1;
    if( s_Mode < 0 )
    {
        s_Mode = vita_config_Int( "NpcThink30", 1 );
        vita_log( VB_INFO, "npc thinking: NpcThink30 = %d (1 thirty times a second as on the Xbox, 0 every frame, 2 A/B per two timing reports)", (int)s_Mode );
    }
    if( s_Mode != 2 )
        return s_Mode != 0;
    const s32 bOn = (vita_gxm_gpu_log_count() & 2) ? 1 : 0;
    if( s_Was != bOn )
        vita_log( VB_INFO, "NpcThink30 A/B: %s from frame %u", bOn ? "ON" : "OFF", vita_gxm_frame_number() );
    s_Was = bOn;
    return bOn;
}

//  SurfJob (config.ini; PlaySurfaceMgr.cpp): 1 = default, 0 = off, 2 = A/B per timing report
xbool vita_SurfJob( void )
{
    static s32 s_Mode = -1, s_Was = -1;
    if( s_Mode < 0 )
    {
        s_Mode = vita_config_Int( "SurfJob", 1 );
        vita_log( VB_INFO, "level pieces: collect: SurfJob = %d (1 on the render thread, 0 on the game thread, 2 A/B)", (int)s_Mode );
    }
    if( s_Mode != 2 )
        return s_Mode != 0;
    const s32 bOn = (vita_gxm_gpu_log_count() & 1) ? 1 : 0;
    if( s_Was != bOn )
        vita_log( VB_INFO, "SurfJob A/B: %s from frame %u", bOn ? "ON" : "OFF", vita_gxm_frame_number() );
    s_Was = bOn;
    return bOn;
}

//  ShadowJob (config.ini; Render.cpp): 1 = default, 0 = off, 2 = A/B, two timing reports each (apart from SurfJob)
xbool vita_ShadowJob( void )
{
    static s32 s_Mode = -1, s_Was = -1;
    if( s_Mode < 0 )
    {
        s_Mode = vita_config_Int( "ShadowJob", 1 );
        vita_log( VB_INFO, "shadow casters: draw: ShadowJob = %d (1 on the render thread, 0 on the game thread, 2 A/B)", (int)s_Mode );
    }
    if( s_Mode != 2 )
        return s_Mode != 0;
    const s32 bOn = (vita_gxm_gpu_log_count() & 2) ? 1 : 0;
    if( s_Was != bOn )
        vita_log( VB_INFO, "ShadowJob A/B: %s from frame %u", bOn ? "ON" : "OFF", vita_gxm_frame_number() );
    s_Was = bOn;
    return bOn;
}

//  InstNoWait (config.ini; Render.cpp): 1 = default, 0 = off, 2 = A/B per timing report
xbool vita_InstNoWait( void )
{
    static s32 s_Mode = -1, s_Was = -1;
    if( s_Mode < 0 )
    {
        s_Mode = vita_config_Int( "InstNoWait", 1 );
        vita_log( VB_INFO, "render instances: InstNoWait = %d (1 logic adds and removes them while the last frame is drawn, 0 it waits, "
                           "2 A/B per timing report)", (int)s_Mode );
    }
    if( s_Mode != 2 )
        return s_Mode != 0;
    const s32 bOn = (vita_gxm_gpu_log_count() & 1) ? 1 : 0;
    if( s_Was != bOn )
        vita_log( VB_INFO, "InstNoWait A/B: %s", bOn ? "ON" : "OFF" );
    s_Was = bOn;
    return bOn;
}
void vita_InstReport( void );           // Render.cpp
void vita_AddLaterWait( void );         // Render.cpp: SurfJob

static void ReadFPSCap( void )
{
    const s32 Cap = ReadConfigInt( "FPSCap", (s32)g_PhysFPS );
    if( Cap == 30 || Cap == 60 )
        g_PhysFPS = (u32)Cap;
    else
        vita_log( VB_INFO, "config.ini: FPSCap = %d ignored: 30 or 60 only", (int)Cap );
    vita_log( VB_INFO, "config.ini: FPSCap = %d", (int)g_PhysFPS );
}

// Port Settings (dlg_PortSettings.cpp): works while the game runs
void vita_SetFPSCap( s32 Cap )
{
    if( Cap != 30 && Cap != 60 )
        return;
    g_PhysFPS = (u32)Cap;
    vita_gxm_set_fps_cap( Cap );
}

static s32  s_Contrast = -1;            // config.ini Contrast; below, with the brightness
static void ApplyBrightness( void );

void eng_Init( void )
{
    InitConfig();
    ReadAutoQuit();
    ReadFPSCap();
    ReadCaptures();
#if !defined(X_RETAIL)
    StartWatchdog();
#endif

    vita_gxm_info Info;
    const xbool bGxmUp = vita_gxm_init( g_PhysFPS, Info );
    // After GXM starts (the GPU clock reads 0 before it).
    // Overclocking raises heat and can shorten the console's life.
    if( ReadConfigInt( "Overclock", 1 ) )
        vita_sys_raise_clocks();
    else
        vita_log( VB_INFO, "clocks: Overclock = 0 in config.ini: left as they are" );
    if( !bGxmUp )
        vita_log( VB_VMEM, "eng_Init: GXM start failed (display buffers need %d bytes of CDRAM)", Info.cdram_bytes );
    // R1: every frame is a GPU scene. If the GPU path cannot start (no shader
    // compiler and no cache, or memory), the CPU clears as in R0 and the game
    // still runs.
    vita_gxm_gpu_info Gpu;
    // Anti-aliasing: off by default (decided 2026-12-21). 4x costs 1-3 ms of
    // GPU time at 60 FPS (measured 14.7-15 ms of 16.7); the seam it softened
    // is patched at load instead (vita_Render.cpp, vita_SeamLift).
    vita_gxm_set_msaa( ReadConfigInt( "MSAA", 0 ) );
    vita_gxm_set_depth_vram( ReadConfigInt( "DepthVram", 1 ) );
    s_bGpu = vita_gxm_init_gpu( Gpu );
    if( !s_bGpu )
        vita_log( VB_INFO, "eng_Init: GPU path not started: CPU clear only (R0 behaviour)" );
    input_Init();

    // Per-frame scratch memory, double-buffered: smem_Toggle in eng_PageFlip swaps
    // the halves. Same 2 MiB as the Xbox (Xbox.cpp SCRATCH_MEM_SIZE).
    smem_Init( 262144 * 8 );

    s.BackColor    = XCOLOR_BLACK;
    s.bInBegin     = FALSE;
    s.iFrame       = 0;
    s.LastFlip     = x_GetTime();
    x_memset( s.FrameTime, 0, sizeof(s.FrameTime) );
    s.View.SetViewport( 0, 0, g_PhysW, g_PhysH );
    s.bInitialized = TRUE;
    if( s_bGpu )
    {
        const s32 Late = vita_config_Int( "LateScreen", 1 );
        vita_gxm_set_late_screen( Late );
        vita_log( VB_INFO, "GXM: LateScreen = %d (1 no empty pass before the shadows, 0 as before, 2 A/B per timing report)", Late );
        vita_gxm_begin_frame( BackColorABGR() );   // the first frame's scene
        vita_queue_set_overlap( vita_config_Int( "RenderOverlap", 1 ) );
        // An engine thread, as jobs may use x_files (xfs needs its per-thread data). Same priority as
        // the game thread, any core. Shaders compile on their own thread's stack.
        if( vita_queue_set_mode( vita_config_Int( "RenderThread", 1 ) ) )
            new xthread( vita_queue_worker, "Render", 256 * 1024, 0 );
        vita_queue_begin_frame();
        ApplyBrightness();
    }
    // Below the game, the render thread and all audio threads (priorities 0 to 4): it takes the core
    // they leave. An engine thread, as a failed ASSERT uses x_files.
    vita_work_init();
    new xthread( vita_work_thread, "Logic worker", 64 * 1024, -8 );
    vita_log( VB_INFO, "eng_Init: %ux%u game frame on the 960x544 panel, %u FPS cap", g_PhysW, g_PhysH, g_PhysFPS );
}

void eng_GetRes( s32& XRes, s32& YRes )
{
    XRes = (s32)g_PhysW;
    YRes = (s32)g_PhysH;
}

//------------------------------------------------------------------------------
//  Views
//------------------------------------------------------------------------------

void        eng_SetView         ( const view& View )    { s.View = View; }      // draws read the view's matrices at draw_Begin
const view* eng_GetView         ( void )                { return &s.View; }
void        eng_SetViewport     ( const view& View )    { (void)View; }         // draws take the viewport from the view (vita_draw.cpp)
void        eng_MaximizeViewport( view& View )          { View.SetViewport( 0, 0, g_PhysW, g_PhysH ); }
void        eng_SetBackColor    ( xcolor Color )        { s.BackColor = Color; }

// Debug overlay of the TV safe area (Xbox: Xbox.cpp). The Vita panel has none.
void        eng_ShowSafeArea    ( xbool bShow )         { (void)bShow; }

//------------------------------------------------------------------------------
//  Frame
//------------------------------------------------------------------------------

xbool eng_Begin( const char* pTaskName )
{
    (void)pTaskName;
    ASSERT( !s.bInBegin );
    s.bInBegin = TRUE;
    return TRUE;
}

void  eng_End       ( void ) { ASSERT( s.bInBegin ); s.bInBegin = FALSE; }
xbool eng_InBeginEnd( void ) { return s.bInBegin; }

// End this frame's scene and queue it for display, then begin the next scene
// with a GPU clear to the back colour (as the Xbox clears at the start of each
// frame). Without the GPU path, the CPU writes the clear (R0, about 2 MiB).
//------------------------------------------------------------------------------
//  Frame timing (logged every 5 s by eng_PageFlip). The game loop reports its
//  logic and render phases (main.cpp, vita_frame_Phase); the flip is timed
//  here; the GPU by vita_gxm_gpu_times. Sums since the last log.
//------------------------------------------------------------------------------

struct frame_timing
{
    SceInt64    LogicUS, RenderUS, FlipUS, FrameUS;
    u32         MaxFrameUS, MaxLogicUS, MaxRenderUS;
    u32         Frames, LogicN, RenderN;
};
static frame_timing s_T;

//------------------------------------------------------------------------------
//  Dev pause report (2026-12-21, gunfire hitches): how long the game thread
//  was not running during its logic and render phases (wall time less its own
//  run clocks), and which registered threads ran during the worst pause.
//  main.cpp calls vita_frame_PhaseBegin before each phase; vita_frame_Phase
//  ends it. Threads register when they start (vita_thread_Register).
//------------------------------------------------------------------------------

#if !defined(X_RETAIL)
struct thread_entry { SceUID Uid; char Name[32]; SceUInt64 Run0, Flip0; };   // run clocks at the phase's start / the last flip
static thread_entry      s_Thr[24];
static volatile s32      s_nThr;
static SceUID            s_GameUid;
static SceUInt64         s_GameRun0;
struct pause_stats { SceInt64 US; u32 MaxUS; char Worst[200]; };
static pause_stats       s_Pause[2];

static SceUInt64 ThreadRunUS( SceUID Uid, SceKernelThreadInfo* pInfo )
{
    pInfo->size = sizeof(*pInfo);
    if( sceKernelGetThreadInfo( Uid, pInfo ) < 0 ) return 0;
    return (SceUInt64)pInfo->runClocks;     // microseconds
}
#endif

void vita_thread_Register( int Uid, const char* pName )
{
#if !defined(X_RETAIL)
    const s32 i = s_nThr;
    if( Uid < 0 || i >= 24 ) return;
    SceKernelThreadInfo Info;
    ThreadRunUS( Uid, &Info );
    s_Thr[i].Uid = Uid;
    if( pName ) x_strncpy( s_Thr[i].Name, pName, 31 );
    else        x_sprintf( s_Thr[i].Name, "%.20s/%d", Info.name, (int)(Info.currentPriority & 0xFFFF) );
    s_nThr = i + 1;
#else
    (void)Uid; (void)pName;
#endif
}

//  A registered thread by its name; -1: none (always so in a retail build)
int vita_thread_Find( const char* pName )
{
#if !defined(X_RETAIL)
    for( s32 i = 0; i < s_nThr; i++ )
        if( !x_strcmp( s_Thr[i].Name, pName ) ) return s_Thr[i].Uid;
#else
    (void)pName;
#endif
    return -1;
}

void vita_frame_PhaseBegin( void )
{
#if !defined(X_RETAIL)
    SceKernelThreadInfo Info;
    if( !s_GameUid ) s_GameUid = sceKernelGetThreadId();
    s_GameRun0 = ThreadRunUS( s_GameUid, &Info );
    const s32 n = s_nThr;
    for( s32 i = 0; i < n; i++ )
        s_Thr[i].Run0 = ThreadRunUS( s_Thr[i].Uid, &Info );
#endif
}

#if !defined(X_RETAIL)
static u32 s_SlowPhaseUS[2];            // this frame's logic and render phase (SlowFrame)

static void PhasePause( s32 Phase, u32 US )
{
    if( !s_GameUid ) return;
    SceKernelThreadInfo Info;
    const SceUInt64 Ran   = ThreadRunUS( s_GameUid, &Info ) - s_GameRun0;
    const s32       Core  = Info.currentCpuId;
    const u32       Pause = (u32)( US > Ran ? US - Ran : 0 );
    pause_stats& P = s_Pause[Phase];
    P.US += Pause;
    if( Pause <= P.MaxUS ) return;
    P.MaxUS = Pause;

    // The worst pause so far: which threads ran meanwhile (most first)
    const s32 n = s_nThr;
    u32 Delta[24];
    for( s32 i = 0; i < n; i++ )
        Delta[i] = (u32)( ThreadRunUS( s_Thr[i].Uid, &Info ) - s_Thr[i].Run0 );
    s32 Len = x_sprintf( P.Worst, "%.1f of %.1f ms (game on core %d)", Pause / 1000.0f, US / 1000.0f, Core );
    for( s32 k = 0; k < 4; k++ )
    {
        s32 Best = -1;
        for( s32 i = 0; i < n; i++ )
            if( Delta[i] >= 200 && (Best < 0 || Delta[i] > Delta[Best]) ) Best = i;
        if( Best < 0 ) break;
        Len += x_sprintf( P.Worst + Len, "%s %s ran %.1f", k ? "," : ";", s_Thr[Best].Name, Delta[Best] / 1000.0f );
        Delta[Best] = 0;
    }
}
#endif

void vita_frame_Phase( s32 Phase, u32 US )
{
#if !defined(X_RETAIL)
    PhasePause( Phase ? 1 : 0, US );
    s_SlowPhaseUS[Phase ? 1 : 0] += US;
#endif
    if( Phase == 0 ) { s_T.LogicUS  += US; s_T.LogicN++;  if( US > s_T.MaxLogicUS )  s_T.MaxLogicUS  = US; }
    else             { s_T.RenderUS += US; s_T.RenderN++; if( US > s_T.MaxRenderUS ) s_T.MaxRenderUS = US; }
}

void vita_audio_StreamReport( void );   // audio_hardware_vita.cpp (dev counters)

//------------------------------------------------------------------------------
//  Dev logic profile (2026-12-21, gunfire frame drops): named buckets of time
//  added by VITA_PROF in main.cpp / obj_mgr.cpp, logged as the top entries
//  per frame with each frame-timing line. The name pointer is the key.
//------------------------------------------------------------------------------

struct prof_bucket { const char* pName; SceInt64 US; u32 MaxUS, N, Frame, CurUS; };    // CurUS: in frame Frame
struct prof_table  { prof_bucket B[96]; s32 n; };
static prof_table  s_ProfLogic, s_ProfRender;
static u32         s_ProfFrame;

u32 vita_prof_NowUS( void ) { return (u32)sceKernelGetProcessTimeWide(); }

static void ProfAdd( prof_table& T, const char* pName, u32 US )
{
    s32 i = 0;
    while( i < T.n && T.B[i].pName != pName ) i++;
    if( i == T.n )
    {
        if( T.n == 96 )
        {
            static xbool s_bTold = FALSE;
            if( !s_bTold ) { s_bTold = TRUE; vita_log( VB_INFO, "profile: table full, %s left out", pName ); }
            return;
        }
        T.B[T.n++].pName = pName;
    }
    T.B[i].US += US;
    T.B[i].N++;
    if( T.B[i].Frame != s_ProfFrame ) { T.B[i].Frame = s_ProfFrame; T.B[i].CurUS = 0; }
    T.B[i].CurUS += US;
    if( US > T.B[i].MaxUS ) T.B[i].MaxUS = US;
}
void vita_prof_Add      ( const char* pName, u32 US ) { ProfAdd( s_ProfLogic,  pName, US ); }
void vita_prof_AddRender( const char* pName, u32 US ) { ProfAdd( s_ProfRender, pName, US ); }

static void LogProfileTable( prof_table& T, const char* pWhat, u32 Frames )
{
    if( !T.n || !Frames ) return;
    char Line[512]; s32 Len = 0;
    for( s32 k = 0; k < 24; k++ )
    {
        // Busiest first; a bucket counts from 0.1 ms a frame, or from one 5 ms spike
        s32 Best = -1;
        for( s32 i = 0; i < T.n; i++ )
            if( T.B[i].N && (T.B[i].US >= (SceInt64)Frames * 100 || T.B[i].MaxUS >= 5000)
                && (Best < 0 || T.B[i].US > T.B[Best].US) ) Best = i;
        if( Best < 0 ) break;
        Len += x_sprintf( Line + Len, "%s%s %.1f (max %.1f, %.1f calls)", Len ? ", " : "", T.B[Best].pName,
                          T.B[Best].US / 1000.0f / Frames, T.B[Best].MaxUS / 1000.0f, (f32)T.B[Best].N / Frames );
        T.B[Best].N = 0;
        if( Len > 360 )     // the log line holds 512 characters: carry on in another
        {
            vita_log( VB_INFO, "%s profile (ms per frame): %s", pWhat, Line );
            Len = 0;
        }
    }
    if( Len )
        vita_log( VB_INFO, "%s profile (ms per frame): %s", pWhat, Line );
    for( s32 i = 0; i < T.n; i++ ) { T.B[i].US = 0; T.B[i].MaxUS = 0; T.B[i].N = 0; }
}

//  Parts of an NPC's logic, self time (vita_prof.hpp). Game thread only.
struct prof_part { const char* pName; SceInt64 US; u32 N; };
static prof_part s_Part[48];
static s32       s_nParts, s_PartStack[16], s_PartDepth;
static u32       s_PartT0, s_NpcCollUS, s_NpcCollN;
// Active NPCs by when they were last drawn: last frame | hidden under 0.25 s | longer, within 8 m | longer, farther
static u32       s_HidN[4], s_HidUS[4], s_HidT0;
static s32       s_HidKind = -1;         // of the NPC whose logic runs now
// Of those out of view, every frame: skipped | logic steps, seconds, cm moved, seconds stuck, bursts
static u32       s_FarSkipped, s_FarSteps, s_FarShots;
static f32       s_FarSecs, s_FarDist, s_FarStuck, s_FarMaxStep;
xbool vita_RawJobsOn( void );            // vita_draw.cpp
static xbool     s_bPartOn = TRUE;      // this frame is timed: with RawJobs on 1 in 7 (odd: NpcHalfRate alternates), about 0.4 ms in a fight
static u32       s_PartFrames;          // timed frames since the last report

static void PartNextFrame( void )
{
    static u32 s_Count;
    if( s_bPartOn ) s_PartFrames++;
    s_bPartOn = !vita_RawJobsOn() || (++s_Count % 7) == 0;
}

xbool vita_prof_PartEnter( const char* pName, xbool bRoot )
{
    if( (!s_PartDepth && (!bRoot || !s_bPartOn)) || s_PartDepth == 16 ) return FALSE;
    s32 i = 0;
    while( i < s_nParts && s_Part[i].pName != pName ) i++;
    if( i == 48 ) return FALSE;
    if( i == s_nParts ) s_Part[s_nParts++].pName = pName;
    const u32 Now = vita_prof_NowUS();
    if( s_PartDepth ) s_Part[ s_PartStack[s_PartDepth-1] ].US += Now - s_PartT0;
    s_PartStack[s_PartDepth++] = i;
    s_Part[i].N++;
    s_PartT0 = Now;
    return TRUE;
}

void vita_prof_PartLeave( void )
{
    const u32 Now = vita_prof_NowUS();
    s_Part[ s_PartStack[--s_PartDepth] ].US += Now - s_PartT0;
    s_PartT0 = Now;
    if( !s_PartDepth && s_HidKind >= 0 )
    {
        s_HidUS[s_HidKind] += Now - s_HidT0;
        s_HidN [s_HidKind]++;
        s_HidKind = -1;
    }
}

void vita_prof_NpcHidden( f32 Secs, f32 Dist )
{
    if( s_PartDepth != 1 ) return;      // not a timed frame
    s_HidT0   = s_PartT0;
    s_HidKind = (Secs <= 0.0f) ? 0 : (Secs < 0.25f) ? 1 : (Dist < 800.0f) ? 2 : 3;
}

void vita_prof_NpcSkipped( void ) { s_FarSkipped++; }

void vita_prof_NpcFar( f32 Secs, f32 Dist, xbool bStuck, xbool bShot )
{
    s_FarSteps++;
    s_FarSecs += Secs;
    s_FarDist += Dist;
    if( Secs > s_FarMaxStep ) s_FarMaxStep = Secs;
    if( bStuck ) s_FarStuck += Secs;
    if( bShot  ) s_FarShots++;
}

void vita_prof_NpcCollision( u32 US )
{
    if( s_PartDepth ) { s_NpcCollUS += US; s_NpcCollN++; }
}

//  Bone poses: NEON against the original maths (vita_prof.hpp)
extern s32 g_VitaFastMath;          // x_math.cpp
s32 vita_config_Int( const char* pKey, s32 Default );
static SceInt64 s_PoseUS[2];
static u32      s_PoseN[2], s_PoseBones[2], s_ChkPoses, s_ChkValues, s_ChkBad;
static f32      s_ChkWorst;

s32 vita_math_PoseBegin( void )
{
    static s32 s_Mode = -1;
    static u32 s_n;
    if( s_Mode < 0 )
    {
        s_Mode = vita_config_Int( "FastMath", 1 );
        vita_log( VB_INFO, "bone poses: FastMath = %d (1 NEON, 0 original, 2 A/B every pose)", s_Mode );
    }
    s32 Ret = s_Mode ? 1 : 0;
    if( s_Mode == 2 )
    {
        s_n++;
        Ret = (s_n % 33 == 0) ? 2 : (s32)(s_n & 1);     // 33: odd, so no poses are always skipped
    }
    g_VitaFastMath = Ret ? 1 : 0;
    return Ret;
}

void vita_math_PoseEnd( s32 Mode, u32 US, s32 nBones )
{
    if( Mode == 2 ) return;         // the check's time is not the pose's
    s_PoseUS[Mode] += US; s_PoseN[Mode]++; s_PoseBones[Mode] += nBones;
}

void vita_math_PoseCheck( s32 nValues, s32 nDifferent, f32 Worst )
{
    s_ChkPoses++; s_ChkValues += nValues; s_ChkBad += nDifferent;
    if( Worst > s_ChkWorst ) s_ChkWorst = Worst;
}

static void LogPoses( u32 Frames )
{
    if( !Frames || !(s_PoseN[0] + s_PoseN[1]) ) return;
    f32 US[2], Bone[2];
    for( s32 m = 0; m < 2; m++ )
    {
        US[m]   = s_PoseN[m]     ? (f32)s_PoseUS[m] / s_PoseN[m]     : 0.0f;
        Bone[m] = s_PoseBones[m] ? (f32)s_PoseUS[m] / s_PoseBones[m] : 0.0f;
    }
    vita_log( VB_INFO, "bone poses: %.1f per frame, %.2f ms per frame; neon %.1f us (%.2f per bone, %u poses) | original %.1f us (%.2f per bone, %u poses); "
                       "check so far: %u poses, %u values, %u different, worst %g",
              (f32)(s_PoseN[0] + s_PoseN[1]) / Frames, (s_PoseUS[0] + s_PoseUS[1]) / 1000.0f / Frames,
              US[1], Bone[1], s_PoseN[1], US[0], Bone[0], s_PoseN[0], s_ChkPoses, s_ChkValues, s_ChkBad, s_ChkWorst );
    for( s32 m = 0; m < 2; m++ ) { s_PoseUS[m] = 0; s_PoseN[m] = 0; s_PoseBones[m] = 0; }
}

//  Unpacked animation cache (AnimKeyData.cpp). config.ini AnimCacheKB: its size
//  (default 4096; the original is 300), or 2 = 300 and 4096 in turn, one timing window each
void anim_SetMaxAllowedDecompressedBytes( s32 NBytes );
void anim_GetDecompressedInfo( s32& nBlocks, s32& nBytes );
extern u32 g_VitaAnimUnpackN, g_VitaAnimUnpackUS, g_VitaAnimUnpackMaxUS;

static void LogAnimCache( u32 Frames )
{
    static s32 s_Mode = -1, s_KB = 4096;
    if( s_Mode >= 0 && Frames )
    {
        s32 nBlocks, nBytes;
        anim_GetDecompressedInfo( nBlocks, nBytes );
        vita_log( VB_INFO, "anim cache %d KB: %u unpacked, %.2f per frame, %.3f ms per frame, max %.2f ms; holds %d blocks, %d KB",
                  s_KB, g_VitaAnimUnpackN, (f32)g_VitaAnimUnpackN / Frames, g_VitaAnimUnpackUS / 1000.0f / Frames,
                  g_VitaAnimUnpackMaxUS / 1000.0f, nBlocks, nBytes / 1024 );
    }
    g_VitaAnimUnpackN = g_VitaAnimUnpackUS = g_VitaAnimUnpackMaxUS = 0;

    const xbool bFirst = (s_Mode < 0);
    if( bFirst )
    {
        s_Mode = vita_config_Int( "AnimCacheKB", 4096 );
        vita_log( VB_INFO, "anim cache: AnimCacheKB = %d (2: 300 and 4096 in turn)", s_Mode );
        if( s_Mode != 2 )
        {
            s_KB = (s_Mode < 300) ? 300 : s_Mode;
            anim_SetMaxAllowedDecompressedBytes( s_KB * 1024 );
        }
    }
    if( s_Mode == 2 )
    {
        s_KB = (s_KB == 300) ? 4096 : 300;
        anim_SetMaxAllowedDecompressedBytes( s_KB * 1024 );
    }
}

static void LogNpcParts( u32 AllFrames )
{
    const u32 Frames = s_PartFrames;    // the timed ones
    s_PartFrames = 0;
    SceInt64 Total = 0;
    for( s32 i = 0; i < s_nParts; i++ ) Total += s_Part[i].US;
    if( Total && Frames )
    {
        char Line[512]; s32 Len = 0;
        // Part 0 is the root: one call per active NPC
        vita_log( VB_INFO, "npc parts: %.2f ms per frame, %.1f active NPCs, %.0f us each; collision checks inside them %.2f ms (%.1f calls)",
                  Total / 1000.0f / Frames, (f32)s_Part[0].N / Frames, (f32)Total / (s_Part[0].N ? s_Part[0].N : 1),
                  s_NpcCollUS / 1000.0f / Frames, (f32)s_NpcCollN / Frames );
        f32 N[4], Each[4];
        for( s32 k = 0; k < 4; k++ )
        {
            N[k]    = (f32)s_HidN[k] / Frames;
            Each[k] = s_HidN[k] ? (f32)s_HidUS[k] / s_HidN[k] : 0.0f;
        }
        vita_log( VB_INFO, "npc view: %.1f drawn (%.0f us each), hidden under 0.25 s %.1f (%.0f us), hidden near %.1f (%.0f us), "
                           "hidden beyond 8 m %.1f (%.0f us)",
                  N[0], Each[0], N[1], Each[1], N[2], Each[2], N[3], Each[3] );
        for( s32 i = 0; i < s_nParts; i++ )
        {
            Len += x_sprintf( Line + Len, "%s%s %.2f (%.1f calls)", Len ? ", " : "", s_Part[i].pName,
                              s_Part[i].US / 1000.0f / Frames, (f32)s_Part[i].N / Frames );
            if( Len > 360 || i == s_nParts-1 )
            {
                vita_log( VB_INFO, "npc parts (self ms per frame): %s", Line );
                Len = 0;
            }
        }
    }
    for( s32 i = 0; i < s_nParts; i++ ) { s_Part[i].US = 0; s_Part[i].N = 0; }
    if( AllFrames && s_FarSecs > 0.0f )
        vita_log( VB_INFO, "npc out of view: %.1f steps and %.1f skipped per frame, step %.1f ms (max %.1f); per NPC and second: %.0f cm moved, "
                           "%.3f s stuck, %.2f bursts (%.0f s in all)",
                  (f32)s_FarSteps / AllFrames, (f32)s_FarSkipped / AllFrames, s_FarSecs * 1000.0f / s_FarSteps, s_FarMaxStep * 1000.0f,
                  s_FarDist / s_FarSecs, s_FarStuck / s_FarSecs, s_FarShots / s_FarSecs, s_FarSecs );
    s_FarSkipped = s_FarSteps = s_FarShots = 0;
    s_FarSecs = s_FarDist = s_FarStuck = s_FarMaxStep = 0.0f;
    s_NpcCollUS = s_NpcCollN = 0;
    for( s32 k = 0; k < 4; k++ ) s_HidN[k] = s_HidUS[k] = 0;
}

static void LogProfile( u32 Frames )
{
    LogNpcParts( Frames );
    LogPoses( Frames );
    LogAnimCache( Frames );
    LogProfileTable( s_ProfLogic,  "logic",  Frames );
    LogProfileTable( s_ProfRender, "render", Frames );
}

//------------------------------------------------------------------------------
//  Dev slow frames (2026-12-23): one line for each frame over 24 ms with what ran in it, at
//  most 10 per timing report, and a count per report. Nested buckets are in their parent too.
//  Thread times only move when a thread is switched out: right for those that sleep in between.
//------------------------------------------------------------------------------

#if !defined(X_RETAIL)
#define SLOW_US     24000
#define SLOW_WAIT   3000
static u32 s_SlowN, s_SlowWaitN, s_WaitN, s_WaitFrames;

static s32 SlowBuckets( prof_table& T, char* pOut )
{
    s32 Len = 0;
    pOut[0] = 0;
    for( s32 k = 0; k < 6; k++ )
    {
        s32 Best = -1;
        for( s32 i = 0; i < T.n; i++ )
            if( T.B[i].Frame == s_ProfFrame && T.B[i].CurUS >= 700 && (Best < 0 || T.B[i].CurUS > T.B[Best].CurUS) ) Best = i;
        if( Best < 0 ) break;
        Len += x_sprintf( pOut + Len, "%s%.24s %.1f", Len ? ", " : "", T.B[Best].pName, T.B[Best].CurUS / 1000.0f );
        T.B[Best].CurUS = 0;
    }
    return Len;
}

// GPU cost of one frame, or the average of several: vertex+pixel ms per pass (they overlap), and the effects' area
static void LogGpuFrame( const char* pWhat, const vita_gpu_frame& F )
{
    const f32 n = 1000.0f * (f32)F.frames;
    vita_log( VB_INFO, "%s: GPU %.1f ms = shadow %.1f+%.1f (%.1f), small targets %.1f+%.1f (%.1f), distortion %.1f+%.1f, screen before a target "
                       "%.1f+%.1f (%.1f), last pass %.1f+%.1f | screens covered: sprites normal %.2f, add %.2f, sub %.2f (faint %.2f, big %.2f), "
                       "decals %.2f; %.0f sprites", pWhat, F.busy_us / n,
              F.vertex_us[0] / n, F.pixel_us[0] / n, (f32)F.pass_n[0] / F.frames, F.vertex_us[1] / n, F.pixel_us[1] / n, (f32)F.pass_n[1] / F.frames,
              F.vertex_us[2] / n, F.pixel_us[2] / n, F.vertex_us[3] / n, F.pixel_us[3] / n, (f32)F.pass_n[3] / F.frames,
              F.vertex_us[4] / n, F.pixel_us[4] / n, F.cover[VITA_COVER_NORMAL] / n, F.cover[VITA_COVER_ADD] / n, F.cover[VITA_COVER_SUB] / n,
              F.cover[VITA_COVER_FAINT] / n, F.cover[VITA_COVER_BIG] / n, F.cover[VITA_COVER_DECAL] / n, (f32)F.sprites / F.frames );
}
static u32 s_CostlyN;

static void SlowFrame( u32 FrameUS )
{
    vita_gpu_frame F;
    while( vita_gxm_costly_frame( &F ) )
    {
        if( vita_gxm_every_frame )      // PointLightOne = 2: a short line for every frame
        {
            vita_log( VB_INFO, "gpu ab %u %u", (unsigned)F.frame, (unsigned)F.busy_us );
            if( F.busy_us <= 20000 && F.cover[VITA_COVER_BIG] < 3000 )
                continue;
        }
        if( ++s_CostlyN <= (F.cover[VITA_COVER_BIG] >= 3000 ? 150u : 12u) )
            LogGpuFrame( xfs( "gpu frame %u", (unsigned)F.frame ), F );
    }

    static u32 s_LastGpu;
    vita_queue_frame Q;
    vita_queue_take_frame( &Q );
    const u32 Gpu   = vita_gxm_gpu_busy_total();
    const u32 GpuUS = Gpu - s_LastGpu;
    s_LastGpu = Gpu;
    const xbool bWait = Q.early_us >= SLOW_WAIT;
    s_WaitFrames++;
    if( bWait )             s_WaitN++;
    if( FrameUS > SLOW_US ) s_SlowN++;
    if( bWait && FrameUS > SLOW_US ) s_SlowWaitN++;

    const xbool bLog = FrameUS > SLOW_US && s_SlowN <= 10;
    char Threads[200]; s32 Len = 0;
    Threads[0] = 0;
    SceKernelThreadInfo Info;
    const s32 n = s_nThr;
    for( s32 i = 0; i < n; i++ )
    {
        const SceUInt64 Run = ThreadRunUS( s_Thr[i].Uid, &Info );
        const u32       US  = (u32)( Run - s_Thr[i].Flip0 );
        s_Thr[i].Flip0 = Run;
        if( bLog && US >= 300 && Run && s_Thr[i].Uid != s_GameUid && Len < 150 )
            Len += x_sprintf( Threads + Len, "%s%.24s %.1f", Len ? ", " : "", s_Thr[i].Name, US / 1000.0f );
    }
    if( bLog )
    {
        const u32 Known = s_SlowPhaseUS[0] + s_SlowPhaseUS[1] + Q.final_us + Q.pace_us;
        vita_log( VB_INFO, "slow frame %d: %.1f ms = logic %.1f (of it %u syncs %.1f, display held %.1f of those: %s) + wait before render %.1f "
                           "+ render %.1f + pace %.1f + rest %.1f; render thread work %.1f, held by the display %.1f; GPU busy %.1f",
                  (int)s.iFrame, FrameUS / 1000.0f, s_SlowPhaseUS[0] / 1000.0f, Q.early_n, Q.early_us / 1000.0f,
                  Q.early_held_us / 1000.0f, Q.early_why ? Q.early_why : "none", Q.final_us / 1000.0f, s_SlowPhaseUS[1] / 1000.0f,
                  Q.pace_us / 1000.0f, ((s32)FrameUS - (s32)Known) / 1000.0f, Q.work_us / 1000.0f, Q.held_us / 1000.0f, GpuUS / 1000.0f );
        char Logic[240], Render[240];
        SlowBuckets( s_ProfLogic,  Logic );
        SlowBuckets( s_ProfRender, Render );
        vita_log( VB_INFO, "slow frame %d: logic: %s | render: %s | threads: %s", (int)s.iFrame, Logic, Render, Threads );
    }
    s_SlowPhaseUS[0] = s_SlowPhaseUS[1] = 0;
    s_ProfFrame++;
}
#endif

static void LogFrameTiming( void )
{
#if !defined(X_RETAIL)
    vita_log( VB_INFO, "slow frames: %u of %u over %d ms, %u of those with syncs of 3 ms or more; such syncs in %u frames in all",
              s_SlowN, s_WaitFrames, SLOW_US / 1000, s_SlowWaitN, s_WaitN );
    s_SlowN = s_SlowWaitN = s_WaitN = s_WaitFrames = 0;
    vita_InstReport();
    {
        static const char* const s_pClass[4] = { "gpu frames up to 17 ms", "gpu frames 17 to 22 ms", "gpu frames over 22 ms", "gpu frames with pain blur" };
        vita_gpu_frame C[4];
        vita_gxm_frame_classes( C );
        for( s32 k = 0; k < 4; k++ )
            if( C[k].frames )
                LogGpuFrame( xfs( "%s (%u)", s_pClass[k], (unsigned)C[k].frames ), C[k] );
        s_CostlyN = 0;
    }
#endif
    const u32 n = s_T.Frames ? s_T.Frames : 1;
    const f32 Budget   = 1000.0f / (f32)g_PhysFPS;
    const f32 FrameMs  = (f32)(s_T.FrameUS  / n) / 1000.0f;
    const f32 FlipMs   = (f32)(s_T.FlipUS   / n) / 1000.0f;
    const f32 LogicMs  = s_T.LogicN  ? (f32)(s_T.LogicUS  / s_T.LogicN)  / 1000.0f : 0.0f;
    const f32 RenderMs = s_T.RenderN ? (f32)(s_T.RenderUS / s_T.RenderN) / 1000.0f : 0.0f;
    // CPU work: the whole frame less the time spent waiting in the flip
    const f32 CpuMs    = FrameMs - FlipMs;
    u32 GpuAvg = 0, GpuMax = 0, GpuN = 0;
    vita_gxm_gpu_times( &GpuAvg, &GpuMax, &GpuN );
    const f32 GpuMs = GpuAvg / 1000.0f;

    vita_bound   Tag = VB_NOT_BOUND;
    const char*  pWhy = "within budget";
    if( FrameMs > Budget * 1.05f )
    {
        if( GpuMs > CpuMs ) { Tag = VB_GPU; pWhy = "GPU time per frame is over the budget"; }
        else                { Tag = VB_CPU; pWhy = "CPU work per frame (logic + render submission) is over the budget"; }
    }
    vita_log( Tag, "frame timing over %u frames: frame %.1f ms (max %.1f) vs %.1f ms budget: %s. "
                   "CPU work %.1f ms = logic %.1f (max %.1f) + render %.1f (max %.1f) + other %.1f; "
                   "waiting in flip %.1f ms; GPU %.1f ms (max %.1f, %u frames); clocks CPU %d / GPU %d MHz",
              s_T.Frames, FrameMs, s_T.MaxFrameUS / 1000.0f, Budget, pWhy,
              CpuMs, LogicMs, s_T.MaxLogicUS / 1000.0f, RenderMs, s_T.MaxRenderUS / 1000.0f,
              CpuMs - LogicMs - RenderMs, FlipMs, GpuMs, GpuMax / 1000.0f, GpuN,
              scePowerGetArmClockFrequency(), scePowerGetGpuClockFrequency() );
#if !defined(X_RETAIL)
    vita_log( VB_INFO, "clocks: CPU measured %d MHz (reported %d)", vita_sys_measure_cpu_mhz(), scePowerGetArmClockFrequency() );
#endif
    {
        u32 BusyUS = 0, Scenes = 0;
        vita_gxm_gpu_busy( &BusyUS, &Scenes );
        vita_log( VB_INFO, "GPU busy: %.1f ms per frame, %.1f scenes per frame (submit to done of the last scene: %.1f ms)",
                  BusyUS / 1000.0f / n, (f32)Scenes / n, GpuMs );
        vita_queue_log( (u32)n );
        vita_work_log( (u32)n );
        vita_gxm_gpu_log_scenes( (u32)n );
    }
    LogProfile( s_T.Frames );
#if !defined(X_RETAIL)
    if( s_T.LogicN && s_T.RenderN )
        vita_log( VB_INFO, "game thread paused: logic %.1f ms per frame (max %.1f), render %.1f (max %.1f); "
                           "worst logic pause %s; worst render pause %s",
                  s_Pause[0].US / 1000.0f / s_T.LogicN,  s_Pause[0].MaxUS / 1000.0f,
                  s_Pause[1].US / 1000.0f / s_T.RenderN, s_Pause[1].MaxUS / 1000.0f,
                  s_Pause[0].MaxUS ? s_Pause[0].Worst : "none", s_Pause[1].MaxUS ? s_Pause[1].Worst : "none" );
    x_memset( s_Pause, 0, sizeof(s_Pause) );
#endif
    x_memset( &s_T, 0, sizeof(s_T) );
    vita_audio_StreamReport();
}

// RenderOverlap (vita_queue.hpp): the flip as a job. The main loop calls vita_frame_Overlap
// before the flip of a frame it rendered in play, and vita_queue_wait before it renders the
// next one. Every other flip (menus, loading, movies) waits for the drawing as before.
static xbool s_bMayOverlap;

void vita_frame_Overlap( void ) { s_bMayOverlap = TRUE; }

static void vita_RunFlipJob( const void* pData )
{
    const SceInt64 T0 = sceKernelGetProcessTimeWide();
    vita_gxm_end_frame();
    vita_queue_blocked( (u32)(sceKernelGetProcessTimeWide() - T0) );
    vita_gxm_begin_frame( *(const u32*)pData );
}

#if defined(X_RETAIL)
// Release builds: one line every 30 seconds, so a player's log.txt shows how the game ran.
static void FrameSummary( u32 FrameUS )
{
    static u32 s_N, s_US, s_MaxUS, s_Late, s_Slow;
    s_N++;
    s_US += FrameUS;
    if( FrameUS > s_MaxUS ) s_MaxUS = FrameUS;
    if( FrameUS > 20000 )   s_Late++;       // missed a 60 FPS frame
    if( FrameUS > 36000 )   s_Slow++;       // missed a 30 FPS one
    if( s_US < 30000000 )
        return;
    vita_log( VB_INFO, "frame rate: %.1f FPS over %u s; frames under 60 FPS: %u%%, under 30 FPS: %u%%, longest %u ms",
              s_N * 1000000.0f / s_US, s_US / 1000000, s_Late * 100 / s_N, s_Slow * 100 / s_N, s_MaxUS / 1000 );
    s_N = s_US = s_MaxUS = s_Late = s_Slow = 0;
}
#endif

void eng_PageFlip( void )
{
    const u32   BackColor = BackColorABGR();
    const xbool bOverlap  = s_bMayOverlap && s_bGpu && vita_queue_flip( vita_RunFlipJob, &BackColor, sizeof(BackColor) );
    s_bMayOverlap = FALSE;
    if( bOverlap )
        vita_AddLaterWait();            // SurfJob reads what the next logic changes

    // The recorded GPU work, before the clock: it (or the wait for
    // the render thread) counts as CPU work ("other"), not as waiting in the flip
    if( !bOverlap )
        vita_queue_end_frame();
    const SceInt64 FlipT0 = sceKernelGetProcessTimeWide();
    if( bOverlap )
        vita_queue_pace();
    else if( s_bGpu )
        vita_gxm_end_frame();
    else
        vita_gxm_present();
#if !defined(X_RETAIL)
    s_FlipCount++;                      // watchdog: a frame was presented
#endif

    if( bOverlap )
    {
        // the flip job begins the frame; the mode stays
    }
    else if( s_bGpu )
    {
        vita_gxm_begin_frame( BackColor );
        vita_queue_begin_frame();
    }
    else if( u32* pFB = (u32*)vita_gxm_back_buffer() )
    {
        u32 C = BackColorABGR();
        for( s32 i = 0; i < VITA_SCREEN_W * VITA_SCREEN_H; i++ )
            pFB[i] = C;
    }

    // Swap the scratch-memory halves for the next frame (Xbox.cpp: in eng_PageFlip).
    smem_Toggle();

    {
        static SceInt64 s_LastFlipEnd;
        const SceInt64 FlipEnd = sceKernelGetProcessTimeWide();
        s_T.FlipUS += FlipEnd - FlipT0;
        if( s_LastFlipEnd )
        {
            const u32 FrameUS = (u32)(FlipEnd - s_LastFlipEnd);
            s_T.FrameUS += FrameUS;
            if( FrameUS > s_T.MaxFrameUS ) s_T.MaxFrameUS = FrameUS;
            s_T.Frames++;
            PartNextFrame();
#if !defined(X_RETAIL)
            SlowFrame( FrameUS );
#else
            FrameSummary( FrameUS );
#endif
        }
        s_LastFlipEnd = FlipEnd;
    }

    xtick Now = x_GetTime();
    s.FrameTime[ s.iFrame++ & 7 ] = Now - s.LastFlip;
    s.LastFlip = Now;

#if !defined(X_RETAIL)
    CheckShots();
#endif

#if !defined(X_RETAIL)      // release builds neither time nor report frames
    // Once a second: the autoquit check. Every 5 seconds: a heartbeat with the
    // frame time against the budget.
    static xtick s_LastFlush = 0;
    static s32   s_Seconds   = 0;
    if( x_TicksToMs( Now - s_LastFlush ) >= 1000.0f )
    {
        s_LastFlush = Now;
        if( (++s_Seconds % 5) == 0 )
        {
            vita_queue_wait();          // RenderOverlap: the render thread counts too
            LogFrameTiming();
        }
        // log.txt is written and committed by the log writer thread (vita_log.cpp).

        if( s_Contrast == 2 )
            ApplyBrightness();          // A/B
        CheckCaptures();

        // Dev runs: leave by ourselves after the requested time, so a
        // run needs no hands (a remote quit did not work while the game ran).
        if( s_AutoQuitSecs > 0 && vita_time_s() >= (double)s_AutoQuitSecs )
        {
            vita_queue_wait();
            vita_log( VB_INFO, "autoquit: %d s reached on frame %d, exiting", (int)s_AutoQuitSecs, (int)s.iFrame );
            vita_log_sync();
            sceKernelExitProcess( 0 );
        }
    }
#endif
}

// Average of the last 8 frames, as the Xbox does.
f32 eng_GetFPS( void )
{
    xtick Sum = 0;
    for( s32 i = 0; i < 8; i++ )
        Sum += s.FrameTime[i];
    f32 Ms = x_TicksToMs( Sum );
    return (Ms > 0.0f) ? (f32)(s32)((8.0f / Ms) * 1000.0f + 0.5f) : 0.0f;
}

void eng_PrintStats( void ) { }

//------------------------------------------------------------------------------
//  Screenshots: TODO(vita): PNG of the back buffer to ux0:data/area51/
//------------------------------------------------------------------------------

void  eng_ScreenShot      ( const char* pFileName, s32 Size ) { (void)pFileName; (void)Size; vita_log( VB_INFO, "eng_ScreenShot: not on the Vita yet" ); }
xbool eng_ScreenShotActive( void )                            { return FALSE; }

//------------------------------------------------------------------------------
//  System
//------------------------------------------------------------------------------

s32 eng_GetProductCode( void ) { return 0; }

// The game asks to reboot to leave (Xbox: back to the dashboard). The Vita
// closes the app; LiveArea is the dashboard.
void eng_Reboot( reboot_reason ExitCode )
{
    vita_log( VB_INFO, "eng_Reboot(%d): exiting to LiveArea", (int)ExitCode );
    vita_log_flush();
    sceKernelExitProcess( 0 );
}

//------------------------------------------------------------------------------
//  Dates. A datestamp is an RTC tick: microseconds since 0001-01-01, local time.
//  (Xbox: a FILETIME. Saves only store and compare these, so the unit is free.)
//------------------------------------------------------------------------------

datestamp eng_GetDate( void )
{
    SceRtcTick Utc, Local;
    sceRtcGetCurrentTick( &Utc );
    sceRtcConvertUtcToLocalTime( &Utc, &Local );
    return (datestamp)Local.tick;
}

split_date eng_SplitDate( datestamp DateStamp )
{
    SceRtcTick   Tick;
    SceDateTime  T;
    split_date   D;
    Tick.tick = DateStamp;
    sceRtcSetTick( &T, &Tick );
    D.Year        = (u16)T.year;
    D.Month       = (u8)T.month;
    D.Day         = (u8)T.day;
    D.Hour        = (u8)T.hour;
    D.Minute      = (u8)T.minute;
    D.Second      = (u8)T.second;
    D.CentiSecond = (u8)(T.microsecond / 10000);
    return D;
}

//------------------------------------------------------------------------------
//  Debug text (e_Text.hpp): the debug overlay. TODO(vita): draw with the
//  debug font through the draw layer (dev builds only). Until then, nothing is drawn.
//------------------------------------------------------------------------------

#if !defined(X_RETAIL)      // e_Text.hpp makes these empty macros in retail builds
void text_BeginRender( void ) { }
void text_RenderStr  ( char* pStr, s32 NChars, xcolor Color, s32 PixelX, s32 PixelY ) { (void)pStr; (void)NChars; (void)Color; (void)PixelX; (void)PixelY; }
void text_EndRender  ( void ) { }
#endif

//------------------------------------------------------------------------------
//  Xbox engine helpers the kept Xbox code calls (Xbox: Xbox.cpp, xbox_render)
//------------------------------------------------------------------------------

void  xbox_GetRes( s32& XRes, s32& YRes ) { eng_GetRes( XRes, YRes ); }

// Brightness (Xbox: SetGamma's ramp, colour ^ (0.55 + (1 - slider) * 0.925)). The Vita has no
// ramp: the finished frame times a gain that matches the ramp at mid grey, relative to the
// slider's middle, which stays unchanged (R8d). Bright colours clip where the ramp bends.
//
// The ramp also raises the contrast: ramp * 1.0811 - 2.068 (of 255). config.ini Contrast: 1 = with
// it (default), 0 = the gain alone, 2 = A/B every 10 s. The black level is taken off before the gain
// (vita_gxm.cpp), in whole steps of 255. With the slider in the middle the result is within 2 of 255
// of the Xbox's ramp; away from it only mid grey is met, as without the contrast.
static f32 s_Brightness = 0.5f;

static void ApplyBrightness( void )
{
    static xbool s_bWasOn = -1;
    if( s_Contrast < 0 )
    {
        s_Contrast = vita_config_Int( "Contrast", 1 );
        vita_log( VB_INFO, "contrast: Contrast = %d (1 the Xbox's curve, 0 off, 2 A/B every 10 s)", (int)s_Contrast );
    }
    const xbool bOn = (s_Contrast == 2) ? (((s32)vita_time_s() / 10) & 1) : (s_Contrast != 0);
    if( bOn )
    {
        const f32 Gain = 1.0811f * x_pow( 2.0f, 0.925f * s_Brightness - 0.475f );
        vita_gxm_set_brightness( Gain, (u32)(2.068f / Gain + 0.5f) );
    }
    else
        vita_gxm_set_brightness( x_pow( 2.0f, 0.925f * (s_Brightness - 0.5f) ), 0 );
    if( s_Contrast == 2 && bOn != s_bWasOn )
        vita_log( VB_INFO, "Contrast A/B: %s", bOn ? "ON" : "OFF" );
    s_bWasOn = bOn;
}

f32   xbox_GetDefaultBrightness( void )          { return 0.5f; }
f32   xbox_GetBrightness       ( void )          { return s_Brightness; }
void  xbox_SetBrightness       ( f32 Brightness )
{
    const f32 Gain = x_pow( 2.0f, 0.925f * (Brightness - 0.5f) );
    if( Brightness != s_Brightness )
        vita_log( VB_INFO, "brightness: slider %.2f, frame gain %.2f", Brightness, Gain );
    s_Brightness = Brightness;
    ApplyBrightness();
}

// Picture-in-picture and frame copies (xbox_GetPipTexture, xbox_IsPipTarget,
// xbox_SetPipTarget, xbox_FrameCopy) are in Support/Render/vita_pipeline.inl (R7).

// Geometry registration (xbox_PreRegister/xbox_Unregister) is in
// Support/Render/vita_Render.cpp, next to the other render code.
