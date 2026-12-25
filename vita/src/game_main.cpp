// game_main.cpp -- entry for the full game (target area51_game).
//
// The Xbox starts x_files from a constructor in x_files.cpp placed with
// `#pragma init_seg(lib)`, so x_Init (heap, threads, I/O) runs BEFORE every
// global constructor of the game; those constructors allocate, log and take
// mutexes. main() then runs x_StartMain( AppMain ) and x_Kill.
//
// The Vita does the same with a priority-101 constructor (GCC runs lower
// numbers first; ordinary globals are 65535): platform start-up, then x_Init.
// Graphics and input start inside the game, from eng_Init.
#include "vita_log.hpp"
#include "vita_sys.hpp"

#include "x_files.hpp"
#include "x_threads.hpp"

#include <psp2/kernel/processmgr.h>

extern "C" { unsigned int _newlib_heap_size_user = 32 * 1024 * 1024; }   // see main.cpp

void AppMain( s32 argc, char* argv[] );                                     // Apps/GameApp/main.cpp

// Linked with --wrap=abort --wrap=exit (CMakeLists.txt). abort() becomes a
// logged fault, so the core dump shows who called it (LR in this frame). exit()
// is logged and synced, then runs as normal.
extern "C" void __real_exit( int code ) __attribute__(( noreturn ));

extern "C" void __wrap_abort( void )
{
    vita_log( VB_INFO, "abort() called from %p (failed new or a newlib/libstdc++ check?): faulting for a core dump",
              __builtin_return_address( 0 ) );
    vita_log_sync();
    *(volatile u32*)4 = 0xAB0;      // address 4: tells this fault apart from the watchdog's (address 0)
    for( ;; ) { }
}

extern "C" void __wrap_exit( int code )
{
    vita_log( VB_INFO, "exit(%d) called from %p", code, __builtin_return_address( 0 ) );
    vita_log_sync();
    __real_exit( code );
}

__attribute__(( constructor( 101 ) ))
static void game_early_startup( void )
{
    vita_log_init();                // first, so a crash in a constructor still leaves a log
    vita_sys_info sys;
    vita_sys_init( sys );           // measures memory before x_Init takes the engine heap block
    x_Init( 0, NULL );              // as the Xbox's init_seg(lib) ForceStartup
    vita_log( VB_INFO, "game: x_Init done, running global constructors" );
    vita_log_flush();
}

int main( int, char** )
{
    vita_log( VB_INFO, "game: global constructors done, starting AppMain" );
    vita_log_flush();
    x_StartMain( AppMain, 0, NULL );
    x_Kill();

    vita_log( VB_INFO, "game: AppMain returned" );
    vita_log_flush();
    sceKernelExitProcess( 0 );
    return 0;
}
