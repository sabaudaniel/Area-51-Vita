//==============================================================================
//  vita_vram.hpp -- the Vita texture manager's interface to xbitmap and the
//  draw layer (vita_vram.cpp). The game uses e_VRAM.hpp.
//==============================================================================
#ifndef VITA_VRAM_HPP
#define VITA_VRAM_HPP

#include "x_types.hpp"
#include <psp2/gxm.h>

class xbitmap;

// From xbitmap::Load: upload the texels to texture memory and mark the bitmap
// pre-registered, as the Xbox does. On failure (logged) the bitmap is left
// unregistered.
void                 vita_vram_Preregister ( xbitmap& Bitmap );
// From xbitmap::Kill: free the bitmap's texture, if it has one.
void                 vita_vram_Release     ( xbitmap& Bitmap );

// The GXM texture of an ID (NULL if none), and its size in texels.
const SceGxmTexture* vita_vram_GetTexture  ( s32 ID, s32* pW = NULL, s32* pH = NULL );
// A cube map from six registered square 32-bit textures without mips, in Direct3D's
// face order. Returns its ID (free it with vram_Unregister), 0 on failure (logged).
s32                  vita_vram_CreateCube  ( const s32* pFaceID );
xbool                vita_vram_IsCube      ( s32 ID );
// The ID vram_Activate last selected (0: none).
s32                  vita_vram_GetActive   ( void );

// R7: textures the game renders into (vita_gxm render targets).
struct vita_gxm_target;
s32                  vita_vram_CreateTarget( s32 W, s32 H, xbool bDepth, const char* pWhat );
vita_gxm_target*     vita_vram_GetTarget   ( s32 ID );

// GPU-readable memory for data other than textures (R4: geometry), from the
// texture pool's CDRAM. Alloc returns NULL when CDRAM is exhausted (logged
// [VMEM-bound]); *ppHandle is what Free takes. Free waits, as textures do,
// until the GPU has finished every frame that could still read the block.
void*                vita_gpumem_Alloc     ( u32 Bytes, void** ppHandle );
void                 vita_gpumem_Free      ( void* Handle );
u32                  vita_gpumem_PoolBytes ( void );    // CDRAM taken for the pool
u32                  vita_gpumem_UsedBytes ( void );    // in live blocks (textures + geometry)

#endif
