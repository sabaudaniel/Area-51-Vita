//==============================================================================
//  vita_vram.cpp -- textures (e_VRAM.hpp) on GXM. Renderer stage R2.
//
//  As on the Xbox, a bitmap is uploaded when it is loaded (xbitmap::Load calls
//  vita_vram_Preregister) and freed when it is killed; vram_Register is for
//  bitmaps the game builds itself. The RAM copy stays, so CPU reads
//  (GetPixelColor) still work.
//
//  Texture memory is CDRAM, taken from the kernel in 8 MiB chunks and split by
//  a first-fit allocator. The Xbox data is linear (vita/docs/RENDERER_PLAN.md):
//    - DXT1/3/5 must be swizzled for GXM. The GPU's transfer unit does it
//      (sceGxmTransferCopy, linear to swizzled, one 4x4 block per RAW64/RAW128
//      element), from a GPU-mapped staging buffer, as vitaGL does.
//    - Everything else stays linear; rows are padded to 8 pixels, GXM's
//      linear stride unit, and mip levels follow each other.
//  A freed texture's memory is reused only after the GPU has finished every
//  frame that could still sample it.
//==============================================================================

#include "x_files.hpp"
#include "Entropy.hpp"
#include "vita_vram.hpp"
#include "vita_gxm.hpp"
#include "vita_queue.hpp"
#include "vita_log.hpp"

#include <psp2/gxm.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <stdlib.h>
#include <string.h>

#define MAX_TEXTURES    4096
#define CHUNK_BYTES     (8 * 1024 * 1024)
#define STAGING_BYTES   (2 * 1024 * 1024)
#define POOL_ALIGN      64                  // SCE_GXM_PALETTE_ALIGNMENT; textures need 16
#define MAX_PENDING     1024

//------------------------------------------------------------------------------
//  CDRAM pool: chunks split into a doubly linked list of blocks in address order
//------------------------------------------------------------------------------

struct pool_block
{
    u8*         pBase;
    u32         Bytes;
    xbool       bFree;
    pool_block* pPrev;
    pool_block* pNext;
};

static pool_block*  s_pChunks[64];          // first block of each chunk
static s32          s_nChunks;
static u32          s_PoolBytes;            // CDRAM taken from the kernel
static u32          s_UsedBytes;            // in live blocks

static pool_block* pool_Alloc( u32 Bytes )
{
    Bytes = (Bytes + POOL_ALIGN - 1) & ~(POOL_ALIGN - 1);
    for( s32 pass = 0; pass < 2; pass++ )
    {
        for( s32 c = 0; c < s_nChunks; c++ )
        {
            for( pool_block* b = s_pChunks[c]; b; b = b->pNext )
            {
                if( !b->bFree || b->Bytes < Bytes )
                    continue;
                if( b->Bytes > Bytes )
                {
                    pool_block* r = (pool_block*)malloc( sizeof(pool_block) );
                    r->pBase = b->pBase + Bytes;
                    r->Bytes = b->Bytes - Bytes;
                    r->bFree = TRUE;
                    r->pPrev = b;
                    r->pNext = b->pNext;
                    if( b->pNext ) b->pNext->pPrev = r;
                    b->pNext = r;
                    b->Bytes = Bytes;
                }
                b->bFree     = FALSE;
                s_UsedBytes += b->Bytes;
                return b;
            }
        }
        // No room: take another chunk (a big texture gets a chunk of its own size).
        if( pass == 0 )
        {
            u32 ChunkBytes = Bytes > CHUNK_BYTES ? Bytes : CHUNK_BYTES;
            if( s_nChunks == (s32)(sizeof(s_pChunks) / sizeof(s_pChunks[0])) )
                break;
            u8* pMem = (u8*)vita_gxm_alloc_cdram( ChunkBytes, "texture_pool" );
            if( !pMem )
                break;                          // logged [VMEM-bound] by the allocator
            ChunkBytes = (ChunkBytes + 256 * 1024 - 1) & ~(256 * 1024 - 1);
            pool_block* b = (pool_block*)malloc( sizeof(pool_block) );
            b->pBase = pMem;  b->Bytes = ChunkBytes;  b->bFree = TRUE;  b->pPrev = b->pNext = NULL;
            s_pChunks[s_nChunks++] = b;
            s_PoolBytes += ChunkBytes;
            vita_log( VB_INFO, "textures: pool grown to %u MiB CDRAM (%u KiB in use)",
                      s_PoolBytes >> 20, s_UsedBytes >> 10 );
        }
    }
    vita_log( VB_VMEM, "textures: %u KiB not allocated: pool %u MiB, %u KiB in use, CDRAM exhausted or fragmented",
              Bytes >> 10, s_PoolBytes >> 20, s_UsedBytes >> 10 );
    return NULL;
}

static void pool_Free( pool_block* b )
{
    s_UsedBytes -= b->Bytes;
    b->bFree = TRUE;
    pool_block* n = b->pNext;
    if( n && n->bFree )
    {
        b->Bytes += n->Bytes;
        b->pNext  = n->pNext;
        if( n->pNext ) n->pNext->pPrev = b;
        free( n );
    }
    pool_block* p = b->pPrev;
    if( p && p->bFree )
    {
        p->Bytes += b->Bytes;
        p->pNext  = b->pNext;
        if( b->pNext ) b->pNext->pPrev = p;
        free( b );
    }
}

//------------------------------------------------------------------------------
//  Texture table. ID 0 means "not registered" to the game, so slot 0 is unused.
//------------------------------------------------------------------------------

struct vita_tex
{
    SceGxmTexture   Tex;
    pool_block*     pData;
    pool_block*     pClut;
    s16             W, H;
    xbool           bUsed;
    xbool           bCube;
    vita_gxm_target* pTarget;       // R7: the game renders into this one (never released)
};

struct pending_free
{
    pool_block* pBlock;
    u32         Frame;      // free once the GPU has finished this frame
};

static vita_tex         s_Tex[MAX_TEXTURES];
static s32              s_nTex;
static pending_free     s_Pending[MAX_PENDING];
static s32              s_nPending;
static s32              s_LastActive;
static SceKernelLwMutexWork s_Lock;
static xbool            s_bInit;
static u8*              s_pStaging;         // GPU-mapped LPDDR, source of the swizzle transfers

static void vram_LazyInit( void )
{
    if( s_bInit )
        return;
    s_bInit = TRUE;
    sceKernelCreateLwMutex( &s_Lock, "vram", 0, 0, NULL );
}

static void ReleasePending( xbool bAll )
{
    u32 Done = vita_gxm_frames_done();
    for( s32 i = 0; i < s_nPending; )
    {
        if( bAll || Done >= s_Pending[i].Frame )
        {
            pool_Free( s_Pending[i].pBlock );
            s_Pending[i] = s_Pending[--s_nPending];
        }
        else
            i++;
    }
}

static void DeferFree( pool_block* b )
{
    if( !b )
        return;
    if( s_nPending == MAX_PENDING )
    {
        // The GPU is far behind: wait for it rather than lose track.
        vita_gxm_wait_frame_done( vita_gxm_frame_number() - 1 );
        ReleasePending( TRUE );
    }
    s_Pending[s_nPending].pBlock = b;
    s_Pending[s_nPending].Frame  = vita_gxm_frame_number();
    s_nPending++;
}

//------------------------------------------------------------------------------
//  Formats
//------------------------------------------------------------------------------

static xbool IsDXT( xbitmap::format F )
{
    return F == xbitmap::FMT_DXT1 || F == xbitmap::FMT_DXT2 || F == xbitmap::FMT_DXT3 ||
           F == xbitmap::FMT_DXT4 || F == xbitmap::FMT_DXT5;
}

// The GXM format a bitmap's texels are sampled as. Returns FALSE for a format
// the Vita has no direct equivalent of (the caller logs it).
static xbool GxmFormat( xbitmap::format F, SceGxmTextureFormat& Out )
{
    // xbitmap's ARGB names are D3D's (A8R8G8B8: B in the lowest byte); GXM
    // names components from the high end, so the same names match.
    switch( F )
    {
        case xbitmap::FMT_32_ARGB_8888: Out = SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ARGB; return TRUE;
        case xbitmap::FMT_32_URGB_8888: Out = SCE_GXM_TEXTURE_FORMAT_X8U8U8U8_1RGB; return TRUE;
        case xbitmap::FMT_16_ARGB_1555: Out = SCE_GXM_TEXTURE_FORMAT_U1U5U5U5_ARGB; return TRUE;
        case xbitmap::FMT_16_URGB_1555: Out = SCE_GXM_TEXTURE_FORMAT_X1U5U5U5_1RGB; return TRUE;
        case xbitmap::FMT_16_ARGB_4444: Out = SCE_GXM_TEXTURE_FORMAT_U4U4U4U4_ARGB; return TRUE;
        case xbitmap::FMT_16_RGB_565:   Out = SCE_GXM_TEXTURE_FORMAT_U5U6U5_RGB;    return TRUE;
        // DXT2/4 are the premultiplied forms of 3/5: same blocks, same decode.
        case xbitmap::FMT_DXT1:         Out = SCE_GXM_TEXTURE_FORMAT_UBC1_ABGR;     return TRUE;
        case xbitmap::FMT_DXT2:
        case xbitmap::FMT_DXT3:         Out = SCE_GXM_TEXTURE_FORMAT_UBC2_ABGR;     return TRUE;
        case xbitmap::FMT_DXT4:
        case xbitmap::FMT_DXT5:         Out = SCE_GXM_TEXTURE_FORMAT_UBC3_ABGR;     return TRUE;
        // Alpha only: white RGB, so "texture x colour" tints it (text, glows);
        // detail maps are read through .a. GXM names run A,B,G,R: R111 is value in
        // alpha, 1 in RGB (as vitaGL's GL_ALPHA). 111R left alpha at 1 (until 2026-12-24).
        case xbitmap::FMT_A8:           Out = SCE_GXM_TEXTURE_FORMAT_U8_R111;       return TRUE;
        // Paletted: 256 32-bit entries in the bitmap's clut order.
        case xbitmap::FMT_P8_ARGB_8888: Out = SCE_GXM_TEXTURE_FORMAT_P8_ARGB;       return TRUE;
        case xbitmap::FMT_P8_ABGR_8888: Out = SCE_GXM_TEXTURE_FORMAT_P8_ABGR;       return TRUE;
        case xbitmap::FMT_P8_RGBA_8888: Out = SCE_GXM_TEXTURE_FORMAT_P8_RGBA;       return TRUE;
        case xbitmap::FMT_P8_BGRA_8888: Out = SCE_GXM_TEXTURE_FORMAT_P8_BGRA;       return TRUE;
        default:                        return FALSE;
    }
}

static u32 LevelBytes( xbool bDXT, s32 BlockBytes, s32 BPP, s32 W, s32 H )
{
    if( bDXT )
        return (u32)(MAX( 1, (W + 3) / 4 ) * MAX( 1, (H + 3) / 4 ) * BlockBytes);
    return (u32)(((W + 7) & ~7) * H * BPP / 8);
}

static xbool IsPow2( s32 v ) { return v > 0 && (v & (v - 1)) == 0; }

//------------------------------------------------------------------------------
//  Upload
//------------------------------------------------------------------------------

static s32 CreateTexture( const xbitmap& B )
{
    vita_queue_sync( "a texture is uploaded" );     // the transfer unit and the draws, one at a time
    vram_LazyInit();
    xbitmap::format F = (xbitmap::format)B.GetFormat();
    SceGxmTextureFormat Gxm;
    if( !GxmFormat( F, Gxm ) )
    {
        vita_log( VB_INFO, "textures: format %d (%dx%d) has no GXM mapping, not uploaded", (int)F, B.GetWidth(), B.GetHeight() );
        return 0;
    }
    const xbool bDXT       = IsDXT( F );
    const s32   BlockBytes = (F == xbitmap::FMT_DXT1) ? 8 : 16;
    const s32   BPP        = B.GetBPP();
    const s32   W          = B.GetWidth();
    const s32   H          = B.GetHeight();
    const s32   nLevels    = B.GetNMips() + 1;
    if( bDXT && (!IsPow2( W ) || !IsPow2( H )) )
    {
        vita_log( VB_INFO, "textures: %dx%d DXT is not a power of two; GXM swizzles only those. Not uploaded", W, H );
        return 0;
    }

    u32 Total = 0;
    for( s32 m = 0; m < nLevels; m++ )
        Total += LevelBytes( bDXT, BlockBytes, BPP, MAX( 1, W >> m ), MAX( 1, H >> m ) );

    sceKernelLockLwMutex( &s_Lock, 1, NULL );
    ReleasePending( FALSE );

    s32 ID = 0;
    for( s32 i = 1; i < MAX_TEXTURES; i++ )
        if( !s_Tex[i].bUsed ) { ID = i; break; }
    if( !ID )
    {
        sceKernelUnlockLwMutex( &s_Lock, 1 );
        vita_log( VB_RAM, "textures: all %d table slots in use (MAX_TEXTURES)", MAX_TEXTURES - 1 );
        return 0;
    }
    pool_block* pData = pool_Alloc( Total );
    if( !pData )
    {
        sceKernelUnlockLwMutex( &s_Lock, 1 );
        return 0;
    }

    // Copy (or swizzle) each level into place.
    u32 Offset = 0;
    if( bDXT )
    {
        if( !s_pStaging )
            s_pStaging = (u8*)vita_gxm_alloc_lpddr( STAGING_BYTES, "texture_staging" );
        if( !s_pStaging || Total > STAGING_BYTES )
        {
            pool_Free( pData );
            sceKernelUnlockLwMutex( &s_Lock, 1 );
            vita_log( VB_RAM, "textures: %dx%d DXT chain of %u KiB does not fit the %u KiB staging buffer, not uploaded",
                      W, H, Total >> 10, STAGING_BYTES >> 10 );
            return 0;
        }
    }
    for( s32 m = 0; m < nLevels; m++ )
    {
        const s32   w      = MAX( 1, W >> m );
        const s32   h      = MAX( 1, H >> m );
        const u32   Bytes  = LevelBytes( bDXT, BlockBytes, BPP, w, h );
        const u8*   pSrc   = B.GetPixelData( m );
        // What the file holds for this level: up to the next level, or the end.
        const u8*   pEnd   = (m < nLevels - 1) ? B.GetPixelData( m + 1 ) : (const u8*)B.GetPixelData( -1 ) + B.GetDataSize();
        const u32   SrcLen = (pEnd > pSrc) ? (u32)(pEnd - pSrc) : 0;
        if( bDXT )
        {
            const s32 bw = MAX( 1, w / 4 ), bh = MAX( 1, h / 4 );
            u8* pStage = s_pStaging + Offset;
            memset( pStage, 0, Bytes );
            memcpy( pStage, pSrc, MIN( SrcLen, Bytes ) );
            const SceGxmTransferFormat TF = (BlockBytes == 8) ? SCE_GXM_TRANSFER_FORMAT_RAW64 : SCE_GXM_TRANSFER_FORMAT_RAW128;
            sceGxmTransferCopy( bw, bh, 0, 0, SCE_GXM_TRANSFER_COLORKEY_NONE,
                                TF, SCE_GXM_TRANSFER_LINEAR,   pStage,               0, 0, bw * BlockBytes,
                                TF, SCE_GXM_TRANSFER_SWIZZLED, pData->pBase + Offset, 0, 0, bw * BlockBytes,
                                NULL, 0, NULL );
        }
        else
        {
            const u32 SrcRow = (u32)(w * BPP / 8);
            const u32 DstRow = (u32)(((w + 7) & ~7) * BPP / 8);
            u8* pDst = pData->pBase + Offset;
            for( s32 y = 0; y < h; y++ )
            {
                u32 Have = (SrcLen > y * SrcRow) ? MIN( SrcRow, SrcLen - y * SrcRow ) : 0;
                memcpy( pDst + y * DstRow, pSrc + y * SrcRow, Have );
                memset( pDst + y * DstRow + Have, 0, DstRow - Have );
            }
        }
        Offset += Bytes;
    }
    if( bDXT )
        sceGxmTransferFinish();         // the staging buffer is reused by the next upload

    vita_tex& T = s_Tex[ID];
    memset( &T, 0, sizeof(T) );
    const u32 MipCount = (nLevels > 1) ? (u32)nLevels : 0;
    int r = bDXT ? sceGxmTextureInitSwizzled( &T.Tex, pData->pBase, Gxm, W, H, MipCount )
                 : sceGxmTextureInitLinear  ( &T.Tex, pData->pBase, Gxm, W, H, MipCount );
    if( r < 0 )
    {
        pool_Free( pData );
        sceKernelUnlockLwMutex( &s_Lock, 1 );
        vita_log( VB_INFO, "textures: sceGxmTextureInit%s(%dx%d, format %d, %u mips) failed (0x%08X)",
                  bDXT ? "Swizzled" : "Linear", W, H, (int)F, MipCount, (unsigned)r );
        return 0;
    }

    // Palette: 256 entries of 32 bits, 64-byte aligned.
    if( B.GetClutData() && B.GetClutSize() > 0 )
    {
        T.pClut = pool_Alloc( 1024 );
        if( T.pClut )
        {
            memset( T.pClut->pBase, 0, 1024 );
            memcpy( T.pClut->pBase, B.GetClutData(), MIN( B.GetClutSize(), 1024 ) );
            sceGxmTextureSetPalette( &T.Tex, T.pClut->pBase );
        }
    }

    // Diagnostics: the first uploads, to check formats and sizes on device.
    static s32 s_nLogged;
    if( s_nLogged < 40 )
    {
        s_nLogged++;
        vita_log( VB_INFO, "textures: #%d %dx%d format %d, %d level(s), %u KiB, %s", ID, W, H, (int)F, nLevels,
                  Total >> 10, bDXT ? "swizzled" : "linear" );
    }
    T.pData = pData;
    T.W     = (s16)W;
    T.H     = (s16)H;
    T.bUsed = TRUE;
    s_nTex++;
    sceKernelUnlockLwMutex( &s_Lock, 1 );
    return ID;
}

// GXM reads a cube map as six swizzled faces in a row, in Direct3D's face order.
s32 vita_vram_CreateCube( const s32* pFaceID )
{
    s32 Edge = 0;
    for( s32 i = 0; i < 6; i++ )
    {
        const s32 f = pFaceID[i];
        if( f <= 0 || f >= MAX_TEXTURES || !s_Tex[f].bUsed || !s_Tex[f].pData )
        {
            vita_log( VB_INFO, "textures: cube map: face %d has no texture", i );
            return 0;
        }
        const SceGxmTextureFormat F = sceGxmTextureGetFormat( &s_Tex[f].Tex );
        if( i == 0 )
            Edge = s_Tex[f].W;
        if( s_Tex[f].W != Edge || s_Tex[f].H != Edge || Edge < 8 || !IsPow2( Edge ) ||
            F != sceGxmTextureGetFormat( &s_Tex[pFaceID[0]].Tex ) ||
            (F != SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ARGB && F != SCE_GXM_TEXTURE_FORMAT_X8U8U8U8_1RGB) )
        {
            vita_log( VB_INFO, "textures: cube map: face %d is %dx%d, format 0x%08X: not supported", i, s_Tex[f].W, s_Tex[f].H, (unsigned)F );
            return 0;
        }
    }

    vita_queue_sync( "a cube map is built" );
    sceKernelLockLwMutex( &s_Lock, 1, NULL );
    ReleasePending( FALSE );
    s32 ID = 0;
    for( s32 i = 1; i < MAX_TEXTURES; i++ )
        if( !s_Tex[i].bUsed ) { ID = i; break; }
    const u32   FaceBytes = (u32)(Edge * Edge * 4);
    pool_block* pData     = ID ? pool_Alloc( FaceBytes * 6 ) : NULL;
    s32         r         = -1;
    if( pData )
    {
        for( s32 i = 0; i < 6; i++ )
            sceGxmTransferCopy( Edge, Edge, 0, 0, SCE_GXM_TRANSFER_COLORKEY_NONE,
                                SCE_GXM_TRANSFER_FORMAT_U8U8U8U8_ABGR, SCE_GXM_TRANSFER_LINEAR,   s_Tex[pFaceID[i]].pData->pBase, 0, 0, Edge * 4,
                                SCE_GXM_TRANSFER_FORMAT_U8U8U8U8_ABGR, SCE_GXM_TRANSFER_SWIZZLED, pData->pBase + i * FaceBytes,   0, 0, Edge * 4,
                                NULL, 0, NULL );
        sceGxmTransferFinish();         // the caller may free the faces next

        vita_tex& T = s_Tex[ID];
        memset( &T, 0, sizeof(T) );
        r = sceGxmTextureInitCube( &T.Tex, pData->pBase, sceGxmTextureGetFormat( &s_Tex[pFaceID[0]].Tex ), Edge, Edge, 0 );
        if( r < 0 )
            pool_Free( pData );
        else
        {
            T.pData = pData;
            T.W     = (s16)Edge;
            T.H     = (s16)Edge;
            T.bCube = TRUE;
            T.bUsed = TRUE;
            s_nTex++;
        }
    }
    sceKernelUnlockLwMutex( &s_Lock, 1 );
    if( r < 0 )
    {
        vita_log( VB_INFO, "textures: cube map %dx%d not made (slot %d, memory %d, 0x%08X)", Edge, Edge, ID, pData != NULL, (unsigned)r );
        return 0;
    }
    vita_log( VB_INFO, "textures: #%d cube map, 6 faces of %dx%d, %u KiB", ID, Edge, Edge, FaceBytes * 6 >> 10 );
    return ID;
}

xbool vita_vram_IsCube( s32 ID )
{
    return ID > 0 && ID < MAX_TEXTURES && s_Tex[ID].bUsed && s_Tex[ID].bCube;
}

static void ReleaseTexture( s32 ID )
{
    vita_queue_sync( "a texture is freed" );    // recorded draws may look it up
    if( ID <= 0 || ID >= MAX_TEXTURES || !s_Tex[ID].bUsed || s_Tex[ID].pTarget )
        return;
    sceKernelLockLwMutex( &s_Lock, 1, NULL );
    DeferFree( s_Tex[ID].pData );
    DeferFree( s_Tex[ID].pClut );
    s_Tex[ID].bUsed = FALSE;
    s_nTex--;
    if( s_LastActive == ID )
        s_LastActive = 0;
    sceKernelUnlockLwMutex( &s_Lock, 1 );
}

//------------------------------------------------------------------------------
//  Hooks from xbitmap (x_bitmap_io.cpp, x_bitmap.cpp)
//------------------------------------------------------------------------------

void vita_vram_Preregister( xbitmap& Bitmap )
{
    s32 ID = CreateTexture( Bitmap );
    if( ID > 0 )
    {
        Bitmap.SetVRAMID( ID );
        Bitmap.Preregistered();
    }
}

void vita_vram_Release( xbitmap& Bitmap )
{
    if( Bitmap.GetVRAMID() > 0 )
        ReleaseTexture( Bitmap.GetVRAMID() );
    Bitmap.SetVRAMID( 0 );
}

//------------------------------------------------------------------------------
//  For the draw layer
//------------------------------------------------------------------------------

const SceGxmTexture* vita_vram_GetTexture( s32 ID, s32* pW, s32* pH )
{
    if( ID <= 0 || ID >= MAX_TEXTURES || !s_Tex[ID].bUsed )
        return NULL;
    if( pW ) *pW = s_Tex[ID].W;
    if( pH ) *pH = s_Tex[ID].H;
    return &s_Tex[ID].Tex;
}

s32 vita_vram_GetActive( void ) { return s_LastActive; }

//------------------------------------------------------------------------------
//  e_VRAM.hpp
//------------------------------------------------------------------------------

void vram_Init( void ) { vram_LazyInit(); }
void vram_Kill( void ) { }

s32 vram_Register( const xbitmap& Bitmap )
{
    // As on the Xbox: a loaded bitmap is already in texture memory.
    if( Bitmap.GetFlags() & xbitmap::FLAG_XBOX_PRE_REGISTERED )
        return -1;
    if( Bitmap.GetVRAMID() > 0 )
        ReleaseTexture( Bitmap.GetVRAMID() );
    s32 ID = CreateTexture( Bitmap );
    Bitmap.SetVRAMID( ID );
    return ID;
}

void vram_Unregister( s32 VRAM_ID )
{
    ReleaseTexture( VRAM_ID );
}

void vram_Unregister( const xbitmap& Bitmap )
{
    // Loaded bitmaps keep their texture until they are killed, as on the Xbox.
    if( Bitmap.GetFlags() & xbitmap::FLAG_XBOX_PRE_REGISTERED )
        return;
    ReleaseTexture( Bitmap.GetVRAMID() );
    Bitmap.SetVRAMID( 0 );
}

void vram_Activate( s32 VRAM_ID )
{
    s_LastActive = (VRAM_ID > 0 && VRAM_ID < MAX_TEXTURES && s_Tex[VRAM_ID].bUsed) ? VRAM_ID : 0;
}

void vram_Activate( const xbitmap& Bitmap )
{
    // A bitmap the game built and never registered: the Xbox asserts here.
    // Upload it now rather than draw untextured, and say so once.
    if( Bitmap.GetVRAMID() <= 0 )
    {
        static xbool s_Logged = FALSE;
        if( !s_Logged )
        {
            s_Logged = TRUE;
            vita_log( VB_INFO, "textures: %dx%d bitmap drawn without vram_Register; uploaded on first use",
                      Bitmap.GetWidth(), Bitmap.GetHeight() );
        }
        Bitmap.SetVRAMID( CreateTexture( Bitmap ) );
    }
    vram_Activate( Bitmap.GetVRAMID() );
}

void vram_Activate( void ) { s_LastActive = 0; }

xbool vram_IsActive( const xbitmap& Bitmap )
{
    return s_LastActive && s_LastActive == Bitmap.GetVRAMID();
}

void vram_Flush( void ) { }

s32 vram_GetNRegistered( void ) { return s_nTex; }

s32 vram_GetRegistered( s32 ID )
{
    s32 n = 0;
    for( s32 i = 1; i < MAX_TEXTURES; i++ )
        if( s_Tex[i].bUsed && ++n == ID )
            return i;
    return -1;
}

void vram_PrintStats( void )
{
    x_printfxy( 0, 6, "Tex VMEM: %d/%d KiB", s_UsedBytes >> 10, s_PoolBytes >> 10 );
    x_printfxy( 0, 7, "NTextures: %d", s_nTex );
}

void vram_SanityCheck( void ) { }

// R7: a texture the game renders into: a linear A8B8G8R8 texture (bilinear,
// clamped) with a GXM render target over it. W is rounded up to 8 texels, the
// row stride GXM gives a linear texture. 0 on failure (draws untextured).
s32 vita_vram_CreateTarget( s32 W, s32 H, xbool bDepth, const char* pWhat )
{
    vram_LazyInit();
    W = (W + 7) & ~7;
    const u32 Bytes = (u32)(W * H * 4);
    sceKernelLockLwMutex( &s_Lock, 1, NULL );
    ReleasePending( FALSE );
    s32 ID = 0;
    for( s32 i = 1; i < MAX_TEXTURES; i++ )
        if( !s_Tex[i].bUsed ) { ID = i; break; }
    pool_block* pData = ID ? pool_Alloc( Bytes ) : NULL;
    if( pData )
    {
        vita_tex& T = s_Tex[ID];
        x_memset( &T, 0, sizeof(T) );
        T.pData = pData;
        T.W     = (s16)W;
        T.H     = (s16)H;
        T.bUsed = TRUE;
        s_nTex++;
    }
    sceKernelUnlockLwMutex( &s_Lock, 1 );
    if( !pData )
    {
        vita_log( VB_VMEM, "textures: render target %s %dx%d: no %s", pWhat, W, H, ID ? "memory" : "table slot" );
        return 0;
    }
    vita_tex& T = s_Tex[ID];
    x_memset( pData->pBase, 0, Bytes );
    sceGxmTextureInitLinear( &T.Tex, pData->pBase, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, W, H, 0 );
    sceGxmTextureSetMinFilter( &T.Tex, SCE_GXM_TEXTURE_FILTER_LINEAR );
    sceGxmTextureSetMagFilter( &T.Tex, SCE_GXM_TEXTURE_FILTER_LINEAR );
    sceGxmTextureSetUAddrMode( &T.Tex, SCE_GXM_TEXTURE_ADDR_CLAMP );
    sceGxmTextureSetVAddrMode( &T.Tex, SCE_GXM_TEXTURE_ADDR_CLAMP );
    T.pTarget = vita_gxm_target_create( pData->pBase, W, H, bDepth ? true : false, pWhat );
    vita_log( VB_INFO, "textures: #%d render target %s %dx%d, %u KiB%s", ID, pWhat, W, H, Bytes >> 10,
              T.pTarget ? "" : " (no GXM target: stays black)" );
    return ID;
}

vita_gxm_target* vita_vram_GetTarget( s32 ID )
{
    if( ID <= 0 || ID >= MAX_TEXTURES || !s_Tex[ID].bUsed )
        return NULL;
    return s_Tex[ID].pTarget;
}

// A texture the game renders into itself (the SMP scope: NewWeapon.cpp).
// The game's size is in game pixels (640x480 frame); the target is scaled
// to the panel like the screen. 32 bpp only, as the Xbox.
s32 vram_RegisterLocked( s32 Width, s32 Height, s32 BPP )
{
    (void)BPP;
    return vita_vram_CreateTarget( Width, Height, FALSE, "locked" );
}

//------------------------------------------------------------------------------
//  GPU memory for other data (R4: geometry copies), from the same CDRAM pool.
//  The CPU writes CDRAM uncached, so the GPU always sees what was written.
//------------------------------------------------------------------------------

void* vita_gpumem_Alloc( u32 Bytes, void** ppHandle )
{
    vram_LazyInit();
    sceKernelLockLwMutex( &s_Lock, 1, NULL );
    ReleasePending( FALSE );
    pool_block* b = pool_Alloc( Bytes );
    sceKernelUnlockLwMutex( &s_Lock, 1 );
    *ppHandle = b;
    return b ? b->pBase : NULL;
}

void vita_gpumem_Free( void* Handle )
{
    if( !Handle )
        return;
    vita_queue_sync( "geometry is freed" );
    sceKernelLockLwMutex( &s_Lock, 1, NULL );
    DeferFree( (pool_block*)Handle );
    sceKernelUnlockLwMutex( &s_Lock, 1 );
}

u32 vita_gpumem_PoolBytes( void ) { return s_PoolBytes; }
u32 vita_gpumem_UsedBytes( void ) { return s_UsedBytes; }
