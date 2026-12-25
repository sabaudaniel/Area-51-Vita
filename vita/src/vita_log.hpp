// vita_log.hpp -- logging for the Vita port.
//
// Every performance or error line carries a bottleneck label and a named cause,
// so a log can be read as "what is bound, and why":
//
//   [  12.345] [CPU-bound]  main thread 41.2 ms > 33.3 ms budget: one core doing all the work
//   [   0.120] [RAM-bound]  engine heap: a 4 MiB allocation failed, 1 MiB is the largest free block
//   [   0.050] [info]       GXM up: 3 x 960x544 display buffers, 6.0 MiB CDRAM
//
// Lines go to the debug console (sceClibPrintf, visible with a log
// plugin) and to ux0:data/area51/log.txt.
#pragma once
#include <stdarg.h>

enum vita_bound
{
    VB_INFO,        // not a performance line
    VB_CPU,         // [CPU-bound]
    VB_GPU,         // [GPU-bound]
    VB_VMEM,        // [VMEM-bound]
    VB_RAM,         // [RAM-bound]
    VB_BANDWIDTH,   // [bandwidth-bound]
    VB_NOT_BOUND,   // [not-bound]: measured, within budget
};

void vita_log_init  ( void );
// A writer thread (vita_log.cpp) writes and commits log.txt about once a second,
// off the caller's thread. These two do it now, in the caller's thread:
void vita_log_flush ( void );   // write what is buffered (before a likely crash)
// Write, then commit the file to the card (sceIoSyncByFd). A plain write stays in
// the kernel's cache: if the console reboots before the process exits, the card
// has no log.txt at all, not even an empty one (seen 2026-12-20). For a
// deliberate exit; costs 6-10 ms.
void vita_log_sync  ( void );
void vita_log       ( vita_bound bound, const char* fmt, ... ) __attribute__((format(printf, 2, 3)));

// The game's events, always on in dev builds (config.ini Events = 0 turns them off): one line
// tagged "event:" when something CHANGES, never one per frame. New things worth knowing in
// every log go here. At most 60 lines a second; the rest is counted and reported.
#if defined(X_RETAIL)
#define vita_event( ... )   ((void)0)
#else
void vita_event     ( const char* fmt, ... ) __attribute__((format(printf, 1, 2)));
#endif

// Text from the engine's debug output (x_DebugMsg, assert reports), called from
// x_debug.cpp. Split into lines tagged "engine:"; lines with assert banners ("***") are
// flushed at once, because a trap follows them.
extern "C" void vita_log_engine_text( const char* text );

// vita_engine.cpp: dev report of which threads ran while the game thread was
// paused (pName NULL: the kernel name and priority)
void vita_thread_Register( int Uid, const char* pName );

// Seconds since vita_log_init, for timestamps and frame timing.
double vita_time_s  ( void );
