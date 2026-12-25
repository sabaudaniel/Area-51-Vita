// vita_work.hpp -- small independent pieces of game logic on the third CPU core.
//
// The game thread and the render thread keep two of the three cores busy. One worker, below
// both and below every audio thread in priority, runs what is pushed here on what is left.
// Nothing depends on it getting a core: vita_work_finish runs a piece that was not started
// yet on the calling thread, so a busy third core costs the gain and no more.
//
// Rule: from the push until vita_work_finish (or vita_work_busy says false) only the piece
// touches what it writes, and nobody writes what it reads. A piece must not free its own
// vita_work, use GXM, or touch game objects. Before memory with a vita_work in it is freed:
// vita_work_drain.
#pragma once

struct vita_work
{
    void (*fn)( void* data );
    void* data;
    int   state;                        // 0: not pushed or done; set to 0 before first use
};

void vita_work_thread  ( void );        // the worker's body; does not return
bool vita_work_push    ( vita_work* w );// false: no worker, its list is full, or not the game thread (run it yourself)
bool vita_work_busy    ( const vita_work* w );  // pushed and not done yet
void vita_work_finish  ( vita_work* w );// done on return: at once, run here, or waited for
void vita_work_drain   ( void );        // all are done, and the worker holds no pointer to any
void vita_work_init    ( void );        // on the game thread, before the worker starts
void vita_work_log     ( unsigned frames );
