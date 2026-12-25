// vita_sys.hpp -- memory budget, clocks and CPU cores.
#pragma once
#include <stddef.h>

// Memory targets (vita/docs/HARDWARE.md): 256 MiB main (the standard budget), 112 MiB CDRAM.
#define VITA_MAIN_BUDGET_MIB    256
#define VITA_CDRAM_TARGET_MIB   112

struct vita_sys_info
{
    int  main_budget_mib;   // the standard 256
    int  main_free_mib;     // free in the game's main partition after startup
    int  cdram_free_mib;    // free CDRAM (VMEM) after startup
    int  phycont_free_mib;  // free physically contiguous memory
    int  arm_mhz, gpu_mhz, bus_mhz, xbar_mhz;
    int  cores;             // 3, or 4 when CapUnlocker lets us use the system core
};

// Call first, before any large allocation, so the free sizes it logs are the start values.
void vita_sys_init   ( vita_sys_info& out );

// Read and log the clocks. Call after vita_gxm_init (the GPU clock reads 0 before).
void vita_sys_log_clocks( vita_sys_info& out );

// Raise the clocks to the most a user-mode app can set: CPU 444, GPU 222,
// bus 222, GPU crossbar 166 MHz. Never lowers one, so a higher setting from
// PSVshell (CPU 500 needs its kernel patch) stays. Call after GXM starts.
// Logs the clocks before and after.
void vita_sys_raise_clocks( void );

// The CPU's real clock in MHz, from timing a loop of known length (about 0.6 ms).
// scePowerGetArmClockFrequency can say 444 while PSVshellPlus runs the CPU at
// 500: it sets the hardware without updating the figure games read.
int vita_sys_measure_cpu_mhz( void );

// Free bytes now, for peak tracking and the [RAM-bound]/[VMEM-bound] checks.
size_t vita_free_main  ( void );
size_t vita_free_cdram ( void );

// CPU affinity masks for the four cores. Core 3 is the system core; it is only
// usable when vita_sys_info.cores == 4.
unsigned vita_core_mask( int core );
