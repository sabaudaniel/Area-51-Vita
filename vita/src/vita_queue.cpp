// vita_queue.cpp -- see vita_queue.hpp.
#include "vita_queue.hpp"
#include "vita_gxm.hpp"
#include "vita_log.hpp"
#include <string.h>
#include <psp2/kernel/cpu.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

#define ALIGN16( x ) (((x) + 15u) & ~15u)

struct job_header                           // its data follows, 16-byte aligned
{
    vita_job    job;
    unsigned    bytes;                      // header + data
    unsigned    pad[2];
};

static unsigned char s_buf[256 * 1024] __attribute__((aligned( 16 )));
static unsigned      s_used;                // bytes recorded (recording thread)
static unsigned      s_read;                // where the next job is (render thread; reset while it is idle)
int                  vita_queue_pending;    // jobs recorded since the queue was last known empty
static int           s_mode;
static bool          s_on;                  // this frame records
static bool          s_threaded;            // this frame's jobs run on the render thread
static bool          s_running;             // the jobs are being run right here (not threaded)
static SceUID        s_owner  = -1;         // the thread that draws this frame
static SceUID        s_worker = -1;         // the render thread, once it runs

// Hand-over. Each side raises its flag, then looks at the counters again before it sleeps;
// the other side moves its counter, then looks at the flag. With a barrier between the two
// steps on both sides a wake-up cannot be missed; one too many only costs a second look.
static volatile unsigned s_pushed, s_done;  // jobs handed over / finished, ever
static volatile int      s_sleeping, s_waiting;
static SceUID            s_wake = -1, s_idle = -1;

// Since the last report
static unsigned      s_jobs, s_bytes, s_dropped;
static SceInt64      s_us, s_wait_us;       // running the jobs; the game thread waiting for them
static int           s_core = -1;           // where the render thread last ran

// RenderOverlap
int                  vita_queue_flip_pending;
static int           s_overlap_mode;
static bool          s_overlap;             // this frame may overlap the next one's logic
static bool          s_apart;               // ... but holds something that may not
static unsigned      s_blocked;             // us the display held the last flip job (render thread)
static bool          s_blocked_new;         // ... not yet used by vita_queue_pace
static int           s_pace;                // us the game thread is held back after a flip
static unsigned      s_flips;               // since the last report
static SceInt64      s_blocked_us, s_pace_us;
#define PACE_MARGIN  3000                   // us of display wait the render thread keeps in hand
#define PACE_MAX     16000
struct early_run { const char* why; unsigned n, us, max_us; };
#define MAX_EARLY 16
static early_run     s_early[MAX_EARLY];
static unsigned      s_reach_n, s_reach_us, s_reach_max;    // vita_queue_reach: waits since the last report

#if !defined(X_RETAIL)
static volatile unsigned s_total_work, s_total_held;    // ever; written by the thread that runs the jobs
static vita_queue_frame  s_frame;                       // game thread's part, since vita_queue_take_frame
static unsigned          s_frame_early_max;

void vita_queue_take_frame( vita_queue_frame* out )
{
    static unsigned s_last_work, s_last_held;
    const unsigned work = s_total_work, held = s_total_held;
    *out         = s_frame;
    out->work_us = work - s_last_work;
    out->held_us = held - s_last_held;
    s_last_work  = work;
    s_last_held  = held;
    memset( &s_frame, 0, sizeof(s_frame) );
    s_frame_early_max = 0;
}
#endif

bool vita_queue_recording( void ) { return s_on && !s_running; }

bool vita_queue_set_mode( int mode )
{
    s_mode = mode;
    vita_log( VB_INFO, "render queue: RenderThread = %d (0 draw at once, 1 render thread, 2 A/B per timing report, "
              "3 record and draw at the flip)", mode );
    if( mode != 1 && mode != 2 )
        return false;
    s_wake = sceKernelCreateSema( "render_wake", 0, 0, 1, NULL );
    s_idle = sceKernelCreateSema( "render_idle", 0, 0, 1, NULL );
    if( s_wake >= 0 && s_idle >= 0 )
        return true;
    vita_log( VB_INFO, "render queue: no semaphores (0x%08X, 0x%08X): drawing at the flip instead", s_wake, s_idle );
    return false;
}

// What the next frame should do. Both A/B switches on: off, thread, off, thread + overlap.
static bool want_on( void ) { return s_mode == 1 || s_mode == 3 || (s_mode == 2 && (vita_gxm_gpu_log_count() & 1)); }
static bool want_overlap( void )
{
    const unsigned n = vita_gxm_gpu_log_count();
    return (s_mode == 1 || s_mode == 2) && s_worker >= 0 && want_on()
        && (s_overlap_mode == 1 || (s_overlap_mode == 2 && ((s_mode == 2 ? n >> 1 : n) & 1)));
}

void vita_queue_begin_frame( void )
{
    s_owner = sceKernelGetThreadId();
    const bool on = want_on(), overlap = want_overlap();
    if( s_mode == 2 && on != s_on )
        vita_log( VB_INFO, "render queue A/B: %s from frame %u", on ? "ON" : "OFF", (unsigned)vita_gxm_frame_number() );
    if( overlap != s_overlap )
        vita_log( VB_INFO, "render overlap: %s from frame %u", overlap ? "ON" : "OFF", (unsigned)vita_gxm_frame_number() );
    s_on       = on;
    s_threaded = on && s_mode != 3 && s_worker >= 0;
    s_overlap  = overlap;
    s_apart    = false;
}

void vita_queue_worker( void )
{
    s_worker = sceKernelGetThreadId();
    for( ;; )
    {
        while( s_done == s_pushed )
        {
            s_sleeping = 1;
            __sync_synchronize();
            if( s_done == s_pushed )
                sceKernelWaitSema( s_wake, 1, NULL );
            s_sleeping = 0;
        }
        SceInt64 t0 = sceKernelGetProcessTimeWide();
        while( s_done != s_pushed )
        {
            __sync_synchronize();           // the job's bytes are there before its count
            const job_header* h = (const job_header*)(s_buf + s_read);
            h->job( h + 1 );
            s_read += h->bytes;
            const SceInt64 t1 = sceKernelGetProcessTimeWide();
            s_us  += t1 - t0;
#if !defined(X_RETAIL)
            s_total_work += (unsigned)(t1 - t0);
#endif
            s_core = sceKernelGetCpuId();
            t0     = t1;
            __sync_synchronize();           // all the job wrote is there before its count
            s_done = s_done + 1;            // nothing of ours is touched after the last one
            __sync_synchronize();
            if( s_waiting && s_done == s_pushed )   // the waiting thread pushes nothing meanwhile
                sceKernelSignalSema( s_idle, 1 );
        }
    }
}

// Until the render thread has nothing left; then the buffer starts over.
static void wait_idle( void )
{
    const SceInt64 t0 = sceKernelGetProcessTimeWide();
    while( s_done != s_pushed )
    {
        s_waiting = 1;
        __sync_synchronize();
        if( s_done != s_pushed )
            sceKernelWaitSema( s_idle, 1, NULL );
        s_waiting = 0;
    }
    __sync_synchronize();
    s_used = s_read = 0;
    vita_queue_pending = 0;
    vita_queue_flip_pending = 0;
    s_wait_us += sceKernelGetProcessTimeWide() - t0;
}

static void run_here( void )
{
    const SceInt64 t0 = sceKernelGetProcessTimeWide();
    const unsigned end = s_used;
    s_running          = true;              // a job that pushes or syncs goes straight on
    vita_queue_pending = 0;
    for( unsigned at = 0; at < end; )
    {
        const job_header* h = (const job_header*)(s_buf + at);
        h->job( h + 1 );
        at += h->bytes;
    }
    s_used    = 0;
    s_running = false;
    s_us     += sceKernelGetProcessTimeWide() - t0;
}

static void finish( void ) { if( s_threaded ) wait_idle(); else run_here(); }

// Another thread than the one that draws (a loader) is about to change what recorded jobs
// may read: let the render thread finish the ones there are. Not for ever: a job could need
// a lock this thread holds.
static void wait_from_other_thread( const char* why )
{
    static bool s_logged;
    const unsigned target = s_pushed;
    int ms = 0;
    while( s_threaded && (int)(s_done - target) < 0 && ms < 100 )
    {
        sceKernelDelayThread( 1000 );
        ms++;
    }
    __sync_synchronize();
    if( !s_logged || ms >= 100 )
    {
        s_logged = true;
        vita_log( VB_INFO, "render queue: another thread needs it empty (%s): %s", why,
                  !s_threaded ? "not waited for" : ms >= 100 ? "gave up after 100 ms" : "waited" );
    }
}

void vita_queue_run( const char* why )
{
    const SceUID me = sceKernelGetThreadId();
    if( !vita_queue_pending || me == s_worker )
        return;
    if( me != s_owner )
    {
        wait_from_other_thread( why );
        return;
    }
#if !defined(X_RETAIL)
    const unsigned held0 = s_total_held;
#endif
    const SceInt64 t0 = sceKernelGetProcessTimeWide();
    finish();
    const unsigned us = (unsigned)(sceKernelGetProcessTimeWide() - t0);
    for( int i = 0; i < MAX_EARLY; i++ )
        if( s_early[i].why == why || !s_early[i].why )
        {
            s_early[i].why = why;
            s_early[i].n++;
            s_early[i].us += us;
            if( us > s_early[i].max_us ) s_early[i].max_us = us;
            break;
        }
#if !defined(X_RETAIL)
    const unsigned held = s_total_held - held0;
    s_frame.early_us      += us;
    s_frame.early_held_us += held < us ? held : us;
    s_frame.early_n++;
    if( us >= s_frame_early_max )
    {
        s_frame_early_max = us;
        s_frame.early_why = why;
    }
#endif
}

unsigned vita_queue_mark( void ) { return s_pushed; }

void vita_queue_reach( unsigned mark )
{
    if( !vita_queue_pending || sceKernelGetThreadId() != s_owner )
        return;
    if( !s_threaded )                       // recorded, but nobody runs it before the flip
    {
        vita_queue_run( "a mark, no render thread" );
        return;
    }
    if( (int)(s_done - mark) < 0 )
    {
        const SceInt64 t0 = sceKernelGetProcessTimeWide();
        while( (int)(s_done - mark) < 0 )
            sceKernelDelayThread( 50 );
        const unsigned us = (unsigned)(sceKernelGetProcessTimeWide() - t0);
        s_reach_n++;
        s_reach_us += us;
        if( us > s_reach_max ) s_reach_max = us;
    }
    __sync_synchronize();                   // all those jobs wrote is there
}

void vita_queue_end_frame( void )
{
    // On any thread: whoever flips has the GXM context. The flip job is on the render thread.
    if( vita_queue_pending && sceKernelGetThreadId() != s_worker )
        finish();
}

//------------------------------------------------------------------------------
//  RenderOverlap
//------------------------------------------------------------------------------

void vita_queue_set_overlap( int mode )
{
    s_overlap_mode = mode;
    vita_log( VB_INFO, "render queue: RenderOverlap = %d (0 wait at the flip, 1 the next frame's logic overlaps "
              "the drawing, 2 A/B per timing report)", mode );
}

bool vita_queue_overlaps  ( void ) { return s_overlap && !s_apart; }
void vita_queue_keep_apart( void ) { s_apart = true; }

bool vita_queue_flip( vita_job job, const void* data, unsigned bytes )
{
    // A switch between the modes needs a flip that waits: the queue is empty after it.
    if( !s_overlap || s_apart || !want_overlap() || vita_queue_flip_pending || sceKernelGetThreadId() != s_owner )
        return false;
    vita_queue_push( job, data, bytes );
    vita_queue_flip_pending = 1;
    s_apart = false;
    s_flips++;
    return true;
}

void vita_queue_blocked( unsigned us )
{
    s_blocked     = us;
    s_blocked_new = true;
    s_blocked_us += us;
    s_us         -= us;                 // not work
#if !defined(X_RETAIL)
    s_total_held += us;
    s_total_work -= us;
#endif
}

// While the display holds the frames back, logic that starts early only reads the controls
// earlier than it needs to. So the game thread waits a little here, as it did before the
// overlap, until the render thread is held for about PACE_MARGIN only. Under load nothing is
// held and the wait goes to 0.
void vita_queue_pace( void )
{
    if( !vita_queue_flip_pending )
        return;
    // The previous flip job is long done (vita_queue_wait), this one's result may be there already.
    __sync_synchronize();
    if( s_blocked_new )
    {
        const int err = (int)s_blocked - PACE_MARGIN;
        s_blocked_new = false;
        s_pace += err > 0 ? err / 4 : err;
        if( s_pace < 0 )        s_pace = 0;
        if( s_pace > PACE_MAX ) s_pace = PACE_MAX;
    }
    const SceInt64 t0 = sceKernelGetProcessTimeWide();
    int waited = 0;
    while( waited < s_pace && s_done != s_pushed )
    {
        SceUInt left = (SceUInt)(s_pace - waited);
        s_waiting = 1;
        __sync_synchronize();
        if( s_done != s_pushed )
            sceKernelWaitSema( s_idle, 1, &left );
        s_waiting = 0;
        waited = (int)(sceKernelGetProcessTimeWide() - t0);
    }
    if( s_done == s_pushed && waited < s_pace )
        s_pace = waited;                // longer than the frame needs is no use
    s_pace_us += waited;
#if !defined(X_RETAIL)
    s_frame.pace_us += waited;
#endif
}

bool vita_queue_overlapping( void ) { return vita_queue_flip_pending && sceKernelGetThreadId() == s_owner; }

void vita_queue_wait( void )
{
    if( vita_queue_flip_pending && sceKernelGetThreadId() == s_owner )
    {
#if !defined(X_RETAIL)
        const SceInt64 t0 = sceKernelGetProcessTimeWide();
        wait_idle();
        s_frame.final_us += (unsigned)(sceKernelGetProcessTimeWide() - t0);
#else
        wait_idle();
#endif
    }
}

// No room for a job of this many bytes (header included). True: there is room now, record
// it. False: this job is dropped and counted in the log.
// Draws what is recorded: the picture stays right, for a wait the log counts. Only a job
// larger than the whole buffer is dropped.
static bool make_room( unsigned bytes )
{
    if( bytes > sizeof(s_buf) )
        return false;
    vita_queue_run( "the queue is full" );
    return s_used + bytes <= sizeof(s_buf);
}

void vita_queue_push( vita_job job, const void* data, unsigned bytes )
{
    const SceUID me = s_on && !s_running ? sceKernelGetThreadId() : -1;
    if( me != s_owner )
    {
        if( me != -1 )
            vita_queue_sync( "another thread draws" );  // nothing to wait for inside a job
        job( data );
        return;
    }
    const unsigned size = sizeof(job_header) + ALIGN16( bytes );
    if( s_used + size > sizeof(s_buf) && !make_room( size ) )
    {
        s_dropped++;
        return;
    }
    job_header* h = (job_header*)(s_buf + s_used);
    h->job   = job;
    h->bytes = size;
    memcpy( h + 1, data, bytes );
    s_used += size;
    vita_queue_pending++;
    s_jobs++;
    s_bytes += size;
    if( s_threaded )
    {
        __sync_synchronize();               // the job before its count
        s_pushed = s_pushed + 1;
        __sync_synchronize();
        if( s_sleeping )
            sceKernelSignalSema( s_wake, 1 );
    }
}

void vita_queue_log( unsigned frames )
{
    if( s_mode && frames )
    {
        const float n = 1000.0f * (float)frames;
        vita_log( VB_INFO, "render queue %s: per frame %u jobs, %u KB, %.2f ms to run them (core %d), game thread (core %d) "
                  "waited %.2f ms; %u jobs dropped", !s_on ? "OFF" : s_threaded ? "ON" : "ON, no thread", s_jobs / frames,
                  s_bytes / frames / 1024, (float)s_us / n, s_core, sceKernelGetCpuId(), (float)s_wait_us / n, s_dropped );
        if( s_overlap_mode )
            vita_log( VB_INFO, "render overlap %s: %u of %u flips; per frame the display held the render thread %.2f ms, "
                      "the game thread held back %.2f ms", s_overlap ? "ON" : "OFF", s_flips, frames,
                      (float)s_blocked_us / n, (float)s_pace_us / n );
        for( int i = 0; i < MAX_EARLY; i++ )
            if( s_early[i].n )
                vita_log( VB_INFO, "render queue: run early %.2f times per frame (avg %.1f, max %.1f ms) for: %s", (float)s_early[i].n / (float)frames,
                          s_early[i].us / 1000.0f / s_early[i].n, s_early[i].max_us / 1000.0f, s_early[i].why );
    }
    if( s_mode && s_reach_n )
        vita_log( VB_INFO, "render queue: %u waits for a mark in %u frames, avg %.2f ms, max %.2f ms", s_reach_n, frames,
                  s_reach_us / 1000.0f / s_reach_n, s_reach_max / 1000.0f );
    s_reach_n = s_reach_us = s_reach_max = 0;
    s_jobs = s_bytes = s_dropped = 0;
    s_us   = s_wait_us = s_blocked_us = s_pace_us = 0;
    s_flips = 0;
    memset( s_early, 0, sizeof(s_early) );
}
