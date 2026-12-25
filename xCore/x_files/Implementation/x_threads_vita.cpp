//==============================================================================
//
//  x_threads_vita.cpp -- sys_thread_* backend for the PS Vita (Vita port).
//
//  Modelled on x_threads_xbox.cpp: the engine builds its semaphores, mutexes
//  and message queues on these calls, so this file only maps them to Vita
//  kernel objects:
//      thread            -> sceKernelCreateThread / StartThread
//      Suspend / Resume  -> one kernel semaphore per thread (wait / signal)
//      Lock / Unlock     -> one recursive lightweight mutex (like a Windows
//                           CRITICAL_SECTION, which is also recursive)
//
//==============================================================================

#include "../x_types.hpp"

#if !defined(TARGET_VITA)
#error "This is only for the Vita target platform. Please check build exclusion rules"
#endif

#include "../x_threads.hpp"
#include "x_threads_private.hpp"

#include <psp2/kernel/threadmgr.h>

//==============================================================================
//  Priorities
//==============================================================================
//
// Engine: 0 = idle, THREAD_BASE_PRIORITY (64) = normal, 127 = highest.
// Vita user threads: 64 = highest .. 191 = lowest (lower number runs first).
// Linear map: engine 0 -> 191, 64 -> 127, 127 -> 64.

static int VitaPriority( s32 EnginePriority )
{
    s32 p = 191 - EnginePriority;
    if( p < 64  ) p = 64;
    if( p > 191 ) p = 191;
    return p;
}

// The engine sized its thread stacks for the PS2, where they hold no OS
// frames. Vita kernel calls need more; never go below this.
#define VITA_MIN_STACK  (64 * 1024)

//==============================================================================

static SceKernelLwMutexWork s_Lock;
static xbool                s_LockInitialized = FALSE;

#ifdef X_DEBUG
static s32 s_LockHolder = 0;
static s32 s_LockCount  = 0;
#endif

//==============================================================================

void sys_thread_Delay( s32 Milliseconds )
{
    sceKernelDelayThread( (SceUInt)Milliseconds * 1000 );
}

//==============================================================================

xthread_private sys_thread_GetId( void )
{
    xthread_private Id;
    Id.ThreadId       = sceKernelGetThreadId();
    // A real handle, so sys_thread_SetPriority( sys_thread_GetId(), ... ) works on
    // the calling thread. (The Xbox passes (HANDLE)-1, the Win32 *process*
    // pseudo-handle, so its x_IdleLoop never lowered its own priority either.)
    Id.Handle         = Id.ThreadId;
    Id.SuspendSema    = -1;
    Id.SemaphoreCount = 0;
    Id.pEntry         = NULL;
    Id.pParam         = NULL;
    return Id;
}

//==============================================================================

void sys_thread_SetPriority( xthread_private& Private, s32 AbsolutePriority )
{
    sceKernelChangeThreadPriority( Private.Handle, VitaPriority( AbsolutePriority ) );
}

//==============================================================================

void sys_thread_Suspend( xthread_private& Private, s32 Flags )
{
    (void)Flags;
    ASSERTS( (Flags & X_TH_INTERRUPT) == 0, "Cannot sleep in an interrupt context" );
    ASSERTS( sceKernelGetThreadId() == Private.ThreadId, "Thread can only suspend itself" );
    Private.SemaphoreCount--;
    VERIFY( sceKernelWaitSema( Private.SuspendSema, 1, NULL ) >= 0 );
}

//==============================================================================

void sys_thread_Resume( xthread_private& Private, s32 Flags )
{
    (void)Flags;
    ASSERTS( sceKernelGetThreadId() != Private.ThreadId, "A thread cannot resume itself" );
    Private.SemaphoreCount++;
    int Result = sceKernelSignalSema( Private.SuspendSema, 1 );
    if( Result < 0 )
        x_DebugMsg( "sceKernelSignalSema failed: 0x%08X\n", Result );
    VERIFY( Result >= 0 );
}

//==============================================================================
// Vita thread entry points take (args size, args copy). sys_thread_Start
// passes a copy of this struct, so the engine's entry and parameter arrive
// intact even after the caller's stack frame is gone.

void vita_thread_Register( int Uid, const char* pName );   // vita_engine.cpp (dev thread-time report)

struct vita_boot
{
    x_thread_boot_fn*   pEntry;
    void*               pParam;
};

static int VitaThreadBoot( SceSize Args, void* pArgp )
{
    (void)Args;
    vita_boot Boot = *(vita_boot*)pArgp;
    Boot.pEntry( Boot.pParam );
    return 0;
}

//==============================================================================

xthread_private sys_thread_Create( x_thread_boot_fn* pEntry, void* pParam, void* pStack,
                                   s32 StackSize, s32 InitialPriority )
{
    (void)pStack;   // the kernel allocates the real stack
    xthread_private Private;

    Private.SuspendSema    = sceKernelCreateSema( "x_suspend", 0, 0, 16, NULL );
    Private.SemaphoreCount = 0;
    Private.pEntry         = pEntry;
    Private.pParam         = pParam;
    ASSERT( Private.SuspendSema >= 0 );

    if( pEntry )
    {
        if( StackSize < VITA_MIN_STACK )
            StackSize = VITA_MIN_STACK;
        // Affinity 0 = any user core. Pinning comes later, from measurements.
        Private.Handle   = sceKernelCreateThread( "x_thread", VitaThreadBoot, VitaPriority( InitialPriority ),
                                                  StackSize, 0, 0, NULL );
        Private.ThreadId = Private.Handle;
    }
    else
    {
        // No entry point: adopt the calling thread (the main thread).
        Private.Handle   = sceKernelGetThreadId();
        Private.ThreadId = Private.Handle;
        sceKernelChangeThreadPriority( Private.Handle, VitaPriority( InitialPriority ) );
    }
    ASSERT( Private.Handle >= 0 );
    return Private;
}

//==============================================================================

void sys_thread_Start( xthread_private& Private, void* pArg )
{
    (void)pArg;
    vita_boot Boot = { Private.pEntry, Private.pParam };
    sceKernelStartThread( Private.Handle, sizeof(Boot), &Boot );
    // dev thread-time report (vita_engine.cpp); pParam is the xthread (xthread::Init)
    vita_thread_Register( Private.Handle, Private.pParam ? ((xthread*)Private.pParam)->GetName() : NULL );
    sceKernelDelayThread( 0 );  // give the new thread a chance to run, as the Xbox's Sleep(0)
}

//==============================================================================

void sys_thread_Destroy( xthread_private& Private )
{
    // Only threads we created are deleted; an adopted main thread is not ours.
    if( Private.pEntry && Private.Handle >= 0 && Private.Handle != sceKernelGetThreadId() )
        sceKernelDeleteThread( Private.Handle );
    if( Private.SuspendSema >= 0 )
        sceKernelDeleteSema( Private.SuspendSema );
}

//==============================================================================

void sys_thread_Lock( void )
{
    if( !s_LockInitialized )
    {
        // Attribute 2 = recursive, as SCE_KERNEL_MUTEX_ATTR_RECURSIVE.
        sceKernelCreateLwMutex( &s_Lock, "x_files_lock", 2, 0, NULL );
        s_LockInitialized = TRUE;
    }
    sceKernelLockLwMutex( &s_Lock, 1, NULL );
#ifdef X_DEBUG
    ASSERT( (s_LockHolder == sceKernelGetThreadId()) || (s_LockHolder == 0) );
    s_LockHolder = sceKernelGetThreadId();
    s_LockCount++;
#endif
}

//==============================================================================

void sys_thread_Unlock( void )
{
    ASSERT( s_LockInitialized );
#ifdef X_DEBUG
    ASSERT( s_LockHolder == sceKernelGetThreadId() );
    if( --s_LockCount == 0 )
        s_LockHolder = 0;
#endif
    sceKernelUnlockLwMutex( &s_Lock, 1 );
}

//==============================================================================

void sys_thread_Exit( s32 ReturnCode )
{
    sceKernelExitThread( ReturnCode );
}
