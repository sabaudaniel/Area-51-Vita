// vita_sys.cpp -- see vita_sys.hpp. Sources for every number: vita/docs/HARDWARE.md.
#include "vita_sys.hpp"
#include "vita_log.hpp"

#include <psp2/kernel/cpu.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>

#define MIB (1024u * 1024u)

size_t vita_free_main( void )
{
    SceKernelFreeMemorySizeInfo info;
    info.size = sizeof(info);
    sceKernelGetFreeMemorySize( &info );
    return (size_t)info.size_user;
}

size_t vita_free_cdram( void )
{
    SceKernelFreeMemorySizeInfo info;
    info.size = sizeof(info);
    sceKernelGetFreeMemorySize( &info );
    return (size_t)info.size_cdram;
}

unsigned vita_core_mask( int core )
{
    static const unsigned masks[4] = { SCE_KERNEL_CPU_MASK_USER_0, SCE_KERNEL_CPU_MASK_USER_1,
                                       SCE_KERNEL_CPU_MASK_USER_2, SCE_KERNEL_CPU_MASK_SYSTEM };
    return masks[core & 3];
}

static int probe_thread( SceSize, void* ) { return 0; }

// The system core (mask 0x80000) is refused to game apps unless CapUnlocker is
// loaded. Creating, starting and joining a trivial thread pinned there is a
// direct test: no assumptions about which plugins are installed.
static int probe_system_core( void )
{
    SceUID t = sceKernelCreateThread( "core3_probe", probe_thread, 0x10000100, 0x1000, 0,
                                      SCE_KERNEL_CPU_MASK_SYSTEM, NULL );
    if( t < 0 )
        return t;
    int ret = sceKernelStartThread( t, 0, NULL );
    if( ret >= 0 )
        sceKernelWaitThreadEnd( t, NULL, NULL );
    sceKernelDeleteThread( t );
    return ret;
}

void vita_sys_init( vita_sys_info& out )
{
    // 1. Memory: the standard budget, measured before anything big is allocated.
    out.main_budget_mib = VITA_MAIN_BUDGET_MIB;
    SceKernelFreeMemorySizeInfo mem;
    mem.size = sizeof(mem);
    sceKernelGetFreeMemorySize( &mem );
    out.main_free_mib    = mem.size_user / MIB;
    out.cdram_free_mib   = mem.size_cdram / MIB;
    out.phycont_free_mib = mem.size_phycont / MIB;
    vita_log( VB_INFO, "memory: main budget %d MiB, free main %d MiB, free CDRAM %d MiB "
              "(target %d), free phycont %d MiB",
              out.main_budget_mib, out.main_free_mib, out.cdram_free_mib, VITA_CDRAM_TARGET_MIB,
              out.phycont_free_mib );

    // 2. Cores. (Clocks are read by vita_sys_log_clocks once GXM is up.)
    int probe = probe_system_core();
    out.cores = (probe >= 0) ? 4 : 3;
    vita_log( out.cores == 4 ? VB_INFO : VB_CPU, "cores: %d usable%s", out.cores,
              out.cores == 4 ? " (CapUnlocker active)"
                             : ", system core refused: CapUnlocker not loaded, worker threads lose a core" );
}

void vita_sys_log_clocks( vita_sys_info& out )
{
    // Read only: the 500/222 MHz overclock is the user's to set with PSVshell
    // (500 needs its kernel patch; 444 is the stock limit). Read after
    // sceGxmInitialize: the first run, reading before it, got GPU = 0 MHz,
    // consistent with the GPU being powered down until GXM starts it.
    out.arm_mhz  = scePowerGetArmClockFrequency();
    out.gpu_mhz  = scePowerGetGpuClockFrequency();
    out.bus_mhz  = scePowerGetBusClockFrequency();
    out.xbar_mhz = scePowerGetGpuXbarClockFrequency();
    vita_log( VB_INFO, "clocks: CPU %d MHz, GPU %d MHz, bus %d MHz, xbar %d MHz (target CPU 500, GPU 222)",
              out.arm_mhz, out.gpu_mhz, out.bus_mhz, out.xbar_mhz );
    if( out.gpu_mhz <= 0 )
        vita_log( VB_INFO, "GPU clock unreadable (%d) even with GXM up: needs another read path", out.gpu_mhz );
    if( out.arm_mhz < 500 )
        vita_log( VB_CPU, "CPU at %d MHz, %.0f%% of the 500 MHz target: CPU-side frame work runs %.2fx slower "
                  "until a PSVshell profile is applied", out.arm_mhz, 100.0 * out.arm_mhz / 500, 500.0 / out.arm_mhz );
    if( out.gpu_mhz > 0 && out.gpu_mhz < 222 )
        vita_log( VB_GPU, "GPU at %d MHz, %.0f%% of the 222 MHz target: fill and shader throughput scale with it",
                  out.gpu_mhz, 100.0 * out.gpu_mhz / 222 );
}

// Each add needs the result of the one before it, so the Cortex-A9 runs them one
// per cycle and cannot pair them: a pass is 64 cycles plus about one for the loop.
static __attribute__((noinline)) void run_cycles( unsigned passes )
{
    unsigned x = 0;
    __asm__ volatile(
        ".syntax unified        \n"
        ".balign 8              \n"
        "1:                     \n"
        ".rept 64               \n"
        "add  %0, %0, #1        \n"
        ".endr                  \n"
        "subs %1, %1, #1        \n"
        "bne  1b                \n"
        : "+r"( x ), "+r"( passes ) : : "cc" );
}

int vita_sys_measure_cpu_mhz( void )
{
    const unsigned Passes = 1400;               // about 0.2 ms at 444 MHz
    unsigned Best = 0xFFFFFFFFu;
    for( int i = 0; i < 3; i++ )                // the fastest: interrupts only make it longer
    {
        const SceUInt64 t0 = sceKernelGetProcessTimeWide();
        run_cycles( Passes );
        const unsigned us = (unsigned)(sceKernelGetProcessTimeWide() - t0);
        if( us && us < Best )
            Best = us;
    }
    return (int)( (Passes * 65u + Best / 2) / Best );
}

void vita_sys_raise_clocks( void )
{
    const int measured_before = vita_sys_measure_cpu_mhz();
    struct clock_ctl { const char* name; int (*get)(void); int (*set)(int); int target; };
    static const clock_ctl clocks[] = {
        { "CPU",  scePowerGetArmClockFrequency,     scePowerSetArmClockFrequency,     444 },
        { "GPU",  scePowerGetGpuClockFrequency,     scePowerSetGpuClockFrequency,     222 },
        { "bus",  scePowerGetBusClockFrequency,     scePowerSetBusClockFrequency,     222 },
        { "xbar", scePowerGetGpuXbarClockFrequency, scePowerSetGpuXbarClockFrequency, 166 },
    };
    for( unsigned i = 0; i < sizeof(clocks) / sizeof(clocks[0]); i++ )
    {
        const clock_ctl& k = clocks[i];
        const int before = k.get();
        if( before >= k.target )
        {
            vita_log( VB_INFO, "clocks: %s %d MHz, already at or above %d: left alone", k.name, before, k.target );
            continue;
        }
        const int r = k.set( k.target );
        const int after = k.get();
        vita_log( after >= k.target ? VB_INFO : VB_CPU, "clocks: %s %d -> %d MHz (asked %d%s%08X)",
                  k.name, before, after, k.target, r < 0 ? ", refused 0x" : ", result 0x", (unsigned)r );
    }
    vita_log( VB_INFO, "clocks: CPU measured %d MHz before, %d MHz after (reported now %d)",
              measured_before, vita_sys_measure_cpu_mhz(), scePowerGetArmClockFrequency() );
}
