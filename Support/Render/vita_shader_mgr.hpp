//==============================================================================
//
//  vita_shader_mgr.hpp -- the Xbox material shaders on the Vita
//
//  Every Xbox material shader is a combination of assembly fragments chosen
//  by a flag mask (ps::desc, vs::desc in Material.hpp). The Vita stitches the
//  same fragments for the same mask, translates the result to Cg
//  (vita_xsh_cg.cpp) and compiles it on the console, cached on the card
//  (vita/src/vita_shader.cpp).
//
//  At boot, every combination the Xbox shipped (its prebuilt shader lists,
//  SHADERS.VSL and SHADERS.PSL in BOOT.DFS) is compiled on first launch or
//  read from the cache. A mask the game asks for later that is not in those
//  lists is compiled on first use and logged. (Decided 2026-12-21: option C.)
//
//==============================================================================
#ifndef VITA_SHADER_MGR_HPP
#define VITA_SHADER_MGR_HPP

#include "x_types.hpp"
#include <psp2/gxm.h>

// Vertex program for a vs::desc mask. NULL if it cannot be built (logged).
// bPointLights: the form that goes with PS_POINT_LIGHTS (same mask otherwise).
const SceGxmProgram* vita_shader_GetVS( u32 Mask, xbool bPointLights = FALSE );

// Fragment program for a ps::desc mask and a variant: the Direct3D state the
// Xbox applies outside the pixel shader that Cg has to build in. NULL if it
// cannot be built (logged).
//   bits 0-3  texture stage n holds a cube map (the Xbox picks the sampler
//             type from the bound texture; Cg fixes it in the program)
//   bits 4-7  D3DTSS_ALPHAKILL on stage n
//   bit  8    alpha test (ALPHAFUNC GREATER, ALPHAREF 4)
//   bit  9    constant-alpha blend: output alpha = uniform xBlendConst.w
//   bit  10   point lights per pixel (vita_xsh_cg.hpp point_lights). Never built
//             at boot; NULL while it compiles, or while others do: the caller
//             lights per vertex meanwhile.
//   bit  11   with bit 10: works out the first light only (cheaper); for pieces
//             with one light. Without it: three.
#define PS_VARIANT_CUBE( v )    ((v) & 0xFu)
#define PS_VARIANT_KILL( v )    (((v) >> 4) & 0xFu)
#define PS_ALPHA_TEST           0x100u
#define PS_CONST_ALPHA          0x200u
#define PS_POINT_LIGHTS         0x400u
#define PS_POINT_ONE            0x800u
const SceGxmProgram* vita_shader_GetPS( u64 Mask, u32 Variant );
// TRUE for the environment materials, whose stage 1 can hold a cube map
xbool                vita_shader_MayUseCube( u64 Mask );
// Dev A/B (config.ini ShaderLookup): TRUE = the old linear search instead of the hash index
void                 vita_shader_SetLinearLookup( xbool bLinear );
int                  vita_shader_pending( void );   // vita/src/vita_shader.cpp: background compiles not yet collected

// Boot, once BOOT.DFS is mounted: compile or load every shipped combination,
// drawing a progress bar while it works. Logs the count and the time.
void vita_shader_Prepare( void );

#endif
