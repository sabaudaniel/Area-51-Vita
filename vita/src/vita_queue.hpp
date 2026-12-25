// vita_queue.hpp -- the frame's GPU work as an ordered list of jobs (second CPU core).
//
// With config.ini RenderThread on (the default), the geometry pass and everything drawn after it is
// recorded instead of drawn. The render thread runs the jobs in the same order, starting
// while the game thread still records; the game thread waits for it at the flip.
//
// Rule: code that touches the GXM context, the render pipeline or data a job reads is
// either pushed as a job or calls vita_queue_sync first. vita_gxm.cpp's functions and
// vita_gxm_context() do the latter, so a caller nobody thought of still draws in order.
// What a job WRITES is only read in a later job, or after a sync.
#pragma once

typedef void (*vita_job)( const void* data );

// 0: jobs run at once, as before; 1: on the render thread; 2: A/B of the two per timing
// report; 3: recorded, then run on the game thread at the flip (to tell a wrong order or
// state from a race between the threads). True: start a thread that runs vita_queue_worker.
bool vita_queue_set_mode   ( int mode );
void vita_queue_worker     ( void );        // the render thread's body; does not return
void vita_queue_begin_frame( void );        // by the thread that draws the frame; the queue is empty
void vita_queue_end_frame  ( void );        // runs what is left
void vita_queue_log        ( unsigned frames );

// Copies bytes of data (16-byte aligned for the job). Runs the job at once when recording
// is off, on another thread than the frame's, or inside a job.
void vita_queue_push       ( vita_job job, const void* data, unsigned bytes );

bool vita_queue_recording  ( void );        // this frame's jobs are recorded, not run at once

// RenderOverlap (config.ini, on by default; needs the render thread). The flip is a job too, and the game
// thread goes on to the next frame's logic while this frame is still being drawn. It waits
// at the start of the next render phase instead of at the flip.
// What logic changes and a job reads is therefore copied per frame, or guarded by a sync.
void vita_queue_set_overlap( int mode );    // 0: wait at the flip; 1: overlap; 2: A/B per timing report
bool vita_queue_overlaps   ( void );        // this frame may still be drawn during the next one's logic
void vita_queue_keep_apart ( void );        // ... but not this one: something a job reads was not copied
bool vita_queue_flip       ( vita_job job, const void* data, unsigned bytes );  // false: flip as usual
void vita_queue_pace       ( void );        // after vita_queue_flip: hold the game thread back (input delay)
bool vita_queue_overlapping( void );        // right now, on the game thread: the last frame's jobs may still run
void vita_queue_wait       ( void );        // the wait for an overlapping frame; none: returns at once
void vita_queue_blocked    ( unsigned us ); // by the flip job: how long the display held it
#if !defined(X_RETAIL)
// Dev, for the slow-frame line (vita_engine.cpp): what happened since the last call. Game thread.
struct vita_queue_frame
{
    unsigned    work_us, held_us;           // render thread: running jobs / held by the display in the flip job
    unsigned    early_us, early_n;          // game thread waited in a sync (vita_queue_run), how often
    unsigned    early_held_us;              // ... of that while the display held the render thread
    unsigned    final_us, pace_us;          // ... in vita_queue_wait / held back by vita_queue_pace
    const char* early_why;                  // the longest sync
};
void vita_queue_take_frame ( vita_queue_frame* out );
#endif
extern int vita_queue_flip_pending;         // a flip job was pushed and not waited for yet

// A lighter wait than a sync: only until the jobs pushed before the mark are done. For a job that
// reads what the game thread changes soon after (SurfJob, Render.cpp). Game thread.
unsigned vita_queue_mark   ( void );        // right after the push
void vita_queue_reach      ( unsigned mark );

// Finish what is recorded before going on. why: a string literal, for the log (each one
// makes the game thread wait). Nothing to do inside a job.
extern int vita_queue_pending;
void vita_queue_run        ( const char* why );
inline void vita_queue_sync( const char* why ) { if( vita_queue_pending ) vita_queue_run( why ); }
