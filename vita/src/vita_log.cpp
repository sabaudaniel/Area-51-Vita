// vita_log.cpp -- see vita_log.hpp.
#include "vita_log.hpp"

#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <stdio.h>
#include <string.h>

static SceUID  s_fd = -1;
static SceInt64 s_t0;

// Logging never touches the SD card in the caller's thread (errors aside):
// lines collect in one of two buffers, and the writer thread swaps them and
// writes + syncs the full one about once a second. The sync is what makes a
// reboot keep log.txt; it costs 6-10 ms (measured 2026-12-21), which used to
// land in the main thread's frame.
#define LOG_BUF_BYTES   (32 * 1024)
static char    s_buf[2][LOG_BUF_BYTES];
static int     s_cur;                   // buffer lines go into
static int     s_len;                   // bytes in s_buf[s_cur]

// s_lock guards the buffers (held only for a memcpy). s_io orders the writes:
// swap and write happen under it, so lines reach the file in order whether
// the writer thread or an urgent flush writes them. Lock order: s_io, then
// s_lock; vita_log never holds s_lock while it takes s_io.
static SceKernelLwMutexWork s_lock;
static SceKernelLwMutexWork s_io;
static bool    s_lock_ok;
static SceUID  s_wake = -1;             // signals the writer early when a buffer is half full

#define LOG_WRITER_PRIORITY 160         // below the game (127) and the IO dispatcher (124)

static void lock  ( SceKernelLwMutexWork* m ) { if( s_lock_ok ) sceKernelLockLwMutex  ( m, 1, NULL ); }
static void unlock( SceKernelLwMutexWork* m ) { if( s_lock_ok ) sceKernelUnlockLwMutex( m, 1 ); }

// Take the filled buffer and write it; optionally commit the file to the card.
static void write_out( bool sync )
{
    lock( &s_io );
    lock( &s_lock );
    int idx = s_cur;
    int len = s_len;
    s_cur ^= 1;
    s_len  = 0;
    unlock( &s_lock );
    if( s_fd >= 0 && len > 0 )
        sceIoWrite( s_fd, s_buf[idx], len );
    if( s_fd >= 0 && sync )
        sceIoSyncByFd( s_fd, 0 );
    unlock( &s_io );
}

static int log_writer_thread( SceSize, void* )
{
    for( ;; )
    {
        SceUInt timeout = 1000 * 1000;
        sceKernelWaitSema( s_wake, 1, &timeout );   // woken early, or once a second
        SceInt64 t = sceKernelGetProcessTimeWide();
        write_out( true );
        int ms = (int)((sceKernelGetProcessTimeWide() - t) / 1000);
        if( ms >= 100 )
            vita_log( VB_BANDWIDTH, "log writer: SD write + sync took %d ms (background thread, not frame time)", ms );
    }
    return 0;
}

static const char* bound_label( vita_bound b )
{
    switch( b )
    {
        case VB_CPU:        return "[CPU-bound]      ";
        case VB_GPU:        return "[GPU-bound]      ";
        case VB_VMEM:       return "[VMEM-bound]     ";
        case VB_RAM:        return "[RAM-bound]      ";
        case VB_BANDWIDTH:  return "[bandwidth-bound]";
        case VB_NOT_BOUND:  return "[not-bound]      ";
        default:            return "[info]           ";
    }
}

double vita_time_s( void )
{
    return (double)(sceKernelGetProcessTimeWide() - s_t0) / 1e6;
}

void vita_log_init( void )
{
    static bool s_done = false;     // the game opens the log from a constructor, then main() calls this again
    if( s_done )
        return;
    s_done = true;
    s_t0 = sceKernelGetProcessTimeWide();
    s_lock_ok = sceKernelCreateLwMutex( &s_lock, "vita_log", SCE_KERNEL_MUTEX_ATTR_RECURSIVE, 0, NULL ) >= 0
             && sceKernelCreateLwMutex( &s_io,   "vita_log_io", SCE_KERNEL_MUTEX_ATTR_RECURSIVE, 0, NULL ) >= 0;
    sceIoMkdir( "ux0:data/area51", 0777 );
    // Keep the previous boot's log: a restart after a crash used to wipe it.
    sceIoRemove( "ux0:data/area51/log.prev.txt" );
    sceIoRename( "ux0:data/area51/log.txt", "ux0:data/area51/log.prev.txt" );
    s_fd = sceIoOpen( "ux0:data/area51/log.txt", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666 );

    s_wake = sceKernelCreateSema( "vita_log_wake", 0, 0, 1, NULL );
    SceUID t = sceKernelCreateThread( "vita_log_writer", log_writer_thread, LOG_WRITER_PRIORITY, 0x4000, 0, 0, NULL );
    if( s_wake >= 0 && t >= 0 && s_lock_ok )
    {
        sceKernelStartThread( t, 0, NULL );
        vita_thread_Register( t, NULL );   // dev thread-time report (vita_engine.cpp)
    }
    else
        vita_log( VB_INFO, "log writer thread not started (sema 0x%08X, thread 0x%08X): only flushes write log.txt",
                  (unsigned)s_wake, (unsigned)t );
}

// Synchronous: for lines that must be on the card before a likely crash.
void vita_log_flush( void )
{
    write_out( false );
}

// Synchronous write + commit: before the process exits on purpose.
void vita_log_sync( void )
{
    write_out( true );
}

void vita_log( vita_bound bound, const char* fmt, ... )
{
    char line[512];
    int  n = snprintf( line, sizeof(line), "[%9.3f] %s ", vita_time_s(), bound_label( bound ) );
    va_list args;
    va_start( args, fmt );
    n += vsnprintf( line + n, sizeof(line) - n - 1, fmt, args );
    va_end( args );
    if( n > (int)sizeof(line) - 2 )
        n = sizeof(line) - 2;
    line[n++] = '\n';
    line[n]   = 0;

    sceClibPrintf( "%s", line );
    for( ;; )
    {
        lock( &s_lock );
        if( s_len + n <= LOG_BUF_BYTES )
        {
            memcpy( s_buf[s_cur] + s_len, line, n );
            s_len += n;
            bool half = s_len > LOG_BUF_BYTES / 2;
            unlock( &s_lock );
            if( half && s_wake >= 0 )
                sceKernelSignalSema( s_wake, 1 );   // fails harmlessly if already signalled
            break;
        }
        unlock( &s_lock );
        vita_log_flush();                           // full: write it here (never while holding s_lock)
    }
    // Perf warnings wake the writer, so that a crash soon after still leaves them in the file.
    // Never write them here: the render thread waited 0.43 s for a slow card that way. Errors
    // (vita_log_engine_text) are still written by their own thread.
    if( bound != VB_INFO && bound != VB_NOT_BOUND )
    {
        if( s_wake >= 0 )
            sceKernelSignalSema( s_wake, 1 );
        else
            vita_log_flush();
    }
}

#if !defined(X_RETAIL)
int vita_config_Int( const char* key, int def );    // vita_engine.cpp

// Called by the game thread only.
void vita_event( const char* fmt, ... )
{
    static int s_on = -1, s_second = -1, s_lines, s_skipped;
    if( s_on < 0 )
        s_on = vita_config_Int( "Events", 1 );
    if( !s_on )
        return;
    const int second = (int)vita_time_s();
    if( second != s_second )
    {
        if( s_skipped )
            vita_log( VB_INFO, "event: %d lines skipped (more than 60 in a second)", s_skipped );
        s_second = second;
        s_lines  = s_skipped = 0;
    }
    if( ++s_lines > 60 )
    {
        s_skipped++;
        return;
    }
    char text[400];
    va_list args;
    va_start( args, fmt );
    vsnprintf( text, sizeof(text), fmt, args );
    va_end( args );
    vita_log( VB_INFO, "event: %s", text );
}
#endif

extern "C" void vita_log_engine_text( const char* text )
{
    bool urgent = false;
    while( text && *text )
    {
        const char* end = strchr( text, '\n' );
        int len = end ? (int)(end - text) : (int)strlen( text );
        if( len > 0 && text[len - 1] == '\r' )
            len--;
        if( len > 0 )
        {
            // x_DebugMsg puts a timestamp first ("0.31: *** ..."), so search the line.
            for( int i = 0; i + 2 < len; i++ )
                if( text[i] == '*' && text[i + 1] == '*' && text[i + 2] == '*' ) { urgent = true; break; }
            vita_log( VB_INFO, "engine: %.*s", len, text );
        }
        text = end ? end + 1 : NULL;
    }
    if( urgent )
        vita_log_flush();
}
