// vita_work.cpp -- see vita_work.hpp.
#include "vita_work.hpp"
#include "vita_log.hpp"
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>

enum { IDLE = 0, QUEUED = 1, RUNNING = 2 };
enum { RING = 1024 };                   // a power of two

// What both threads touch goes through these. Sequentially consistent: the worker says it
// sleeps and then looks for work, the game thread adds work and then looks for a sleeper.
template<class T> static T    get( const T* p )    { return __atomic_load_n( p, __ATOMIC_SEQ_CST ); }
template<class T> static void put( T* p, T v )     { __atomic_store_n( p, v, __ATOMIC_SEQ_CST ); }

static vita_work* s_ring[RING];         // an entry is there before s_write counts it
static unsigned   s_write, s_read;      // written by the game thread / by the worker
static int        s_sleeping;
static SceUID     s_wake  = -1;
static SceUID     s_owner = -1;         // the game thread: the only one that pushes

// For the log. The worker's are only ever added to by it; the report takes differences.
static unsigned   s_done_n, s_done_us;
static int        s_core = -1;
static unsigned   s_pushed_n, s_here_n, s_here_us, s_wait_n, s_wait_us, s_wait_max;

static unsigned now_us( void ) { return (unsigned)sceKernelGetProcessTimeWide(); }

// Whoever changes QUEUED to RUNNING runs it.
static bool claim( vita_work* w )
{
    int expected = QUEUED;
    return __atomic_compare_exchange_n( &w->state, &expected, (int)RUNNING, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST );
}

static void run( vita_work* w )
{
    w->fn( w->data );
    put( &w->state, (int)IDLE );        // all it wrote is there before the state says so
}

void vita_work_init( void )
{
    s_wake  = sceKernelCreateSema( "vita_work", 0, 0, 0x7FFF, NULL );
    s_owner = s_wake >= 0 ? sceKernelGetThreadId() : -1;
    if( s_wake < 0 )
        vita_log( VB_INFO, "logic worker: no semaphore (0x%08X): its work stays on the game thread", s_wake );
}

void vita_work_thread( void )
{
    if( s_wake < 0 )
        return;
    for( ;; )
    {
        while( s_read == get( &s_write ) )
        {
            put( &s_sleeping, 1 );
            if( s_read == get( &s_write ) )
                sceKernelWaitSema( s_wake, 1, NULL );
            put( &s_sleeping, 0 );
        }
        vita_work* w = s_ring[s_read % RING];
        if( claim( w ) )
        {
            const unsigned t0 = now_us();
            run( w );
            put( &s_done_us, s_done_us + (now_us() - t0) );
            put( &s_done_n, s_done_n + 1 );
            put( &s_core, sceKernelGetCpuId() );
        }
        put( &s_read, s_read + 1 );     // w is not touched after this: vita_work_drain
    }
}

bool vita_work_push( vita_work* w )
{
    if( s_owner < 0 || sceKernelGetThreadId() != s_owner || s_write - get( &s_read ) >= RING )
        return false;
    s_ring[s_write % RING] = w;
    s_pushed_n++;
    put( &w->state, (int)QUEUED );
    put( &s_write, s_write + 1 );
    if( get( &s_sleeping ) )
    {
        put( &s_sleeping, 0 );          // one signal per sleep
        sceKernelSignalSema( s_wake, 1 );
    }
    return true;
}

bool vita_work_busy( const vita_work* w )
{
    return get( &w->state ) != IDLE;
}

void vita_work_finish( vita_work* w )
{
    if( !vita_work_busy( w ) )
        return;
    const unsigned t0 = now_us();
    if( claim( w ) )
    {
        run( w );
        s_here_n++;
        s_here_us += now_us() - t0;
        return;
    }
    // The worker is in the middle of it. If it lost its core, only sleeping lets it go on.
    while( vita_work_busy( w ) )
        if( now_us() - t0 > 50 )
            sceKernelDelayThread( 50 );
    const unsigned us = now_us() - t0;
    s_wait_n++;
    s_wait_us += us;
    if( us > s_wait_max )
        s_wait_max = us;
}

void vita_work_drain( void )
{
    const unsigned end = get( &s_write );
    for( unsigned i = get( &s_read ); (int)(end - i) > 0; i++ )
        vita_work_finish( s_ring[i % RING] );
    while( (int)(end - get( &s_read )) > 0 )
        sceKernelDelayThread( 50 );
}

void vita_work_log( unsigned frames )
{
    static unsigned s_last_n, s_last_us;
    const unsigned n = get( &s_done_n ), us = get( &s_done_us );
    if( frames && s_pushed_n )
    {
        const float f = (float)frames, ms = 1000.0f * f;
        vita_log( VB_INFO, "logic worker: per frame %.1f pieces pushed; it ran %.1f in %.2f ms (core %d), the game thread %.1f in %.2f ms "
                  "and waited %.2f times, %.3f ms (max %.2f)", s_pushed_n / f, (n - s_last_n) / f, (us - s_last_us) / ms, get( &s_core ),
                  s_here_n / f, s_here_us / ms, s_wait_n / f, s_wait_us / ms, s_wait_max / 1000.0f );
    }
    s_last_n = n;
    s_last_us = us;
    s_pushed_n = s_here_n = s_here_us = s_wait_n = s_wait_us = s_wait_max = 0;
}
