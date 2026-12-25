// vita_shader.hpp -- Cg shaders compiled on the console, cached on the card.
//
// The compiler is the console's own libshacccg.suprx (SceShaccCg, from the PSM
// runtime), loaded at run time; nothing compiled with Sony's SDK compiler is in
// the repo (vita/docs/RENDERER_PLAN.md, Shaders). Interface: psp2/shacccg.h.
//
// A program is compiled the first time its source is seen and kept in one pack
// file, ux0:data/area51/shadercache/pack.bin, read whole on the next launch.
// The key hashes the name, the source and the profile, so an edited shader
// recompiles.
#pragma once
#include <psp2/gxm.h>

// Prepare the cache folder. The compiler module itself is loaded on the first
// cache miss; if libshacccg.suprx is missing that is logged, and the cache still
// serves programs compiled on an earlier launch.
bool vita_shader_init( void );

// Program for this Cg source (entry point "main"): from the cache, or compiled
// now. The returned program stays valid for the life of the process. NULL on
// failure, with the compiler's diagnostics in the log.
//
// compiled (optional): set to true when this call ran the compiler, false when
// the program came from the cache, so callers can report the two costs apart.
const SceGxmProgram* vita_shader_get( const char* name, const char* source, bool fragment, bool* compiled = 0 );

// Batch: while on, new programs are written to the pack every 20 s instead of
// after each one (the pack is rewritten whole); turning it off writes the rest.
void vita_shader_batch( bool on );

// Background compile for misses during play. Returns 0 with *out set when the
// program is ready (cached) or could only be made synchronously (NULL = failed);
// otherwise a ticket: poll it until it returns 0, drawing a fallback meanwhile.
int  vita_shader_request( const char* name, const char* source, bool fragment, const SceGxmProgram** out );
int  vita_shader_poll   ( int ticket, const SceGxmProgram** out );   // 1 = still compiling
int  vita_shader_pending( void );                                    // tickets not yet collected
