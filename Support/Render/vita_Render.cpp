//==============================================================================
//  vita_Render.cpp -- Vita implementation of the platform_* render functions
//  (platform_Render.hpp), included by Render.cpp like ps2_Render.cpp/pc_Render.cpp.
//
//  R0: every function is a stub that logs its first call and returns a zero
//  value; the log shows which parts of the renderer the game reaches. Stubs are
//  replaced stage by stage (R1 eng, R2 textures/draw, R3 shaders, R4 rigid,
//  R5 skinned, R6 shadows/fog, R7 post effects: vita/docs/RENDERER_PLAN.md).
//  Generated once from platform_Render.hpp; edit by hand from here on.
//==============================================================================

// Render feature switches (Xbox: xbox_render.hpp). Only these are read outside
// the Xbox renderer files.
#define SWITCH_PER_PIXEL_LIGHTING   0   // TODO(vita R6): light map pass; off until shadows/lighting land

// Render globals the shared code reads (Xbox: geom_mgr.inl, Xbox_draw.cpp).
xbool g_bShowBackFaces  = FALSE;        // debug menu
xbool g_bFrameScaling   = FALSE;        // debug menu; Xbox dynamic resolution
xbool g_bPipelineIn3D   = FALSE;        // set by obj_mgr around the 3D pass
xbool m_SatCompensation = FALSE;        // Xbox halves vertex colours when TRUE (cloth)

#define VITA_RENDER_STUB( pName )                                                  \
    do { static xbool s_Logged = FALSE;                                             \
         if( !s_Logged ) { s_Logged = TRUE;                                         \
             x_DebugMsg( "render stub: %s (not on the Vita yet)\n", pName ); } } while( 0 )

//==============================================================================
//  Geometry registration (Xbox: geom_mgr.inl). Called from the rigid_geom and
//  skin_geom load constructors, before fileio frees the "dynamic" block that
//  holds the vertices: copy each display list's vertices into a vert_factory
//  buffer and point pVert at the copy, as the Xbox does. Collision reads
//  pVert directly (RigidGeomCollision.cpp), so this is needed before any
//  drawing exists. The NV2A push buffers are Xbox GPU commands: R4/R5 replace
//  them with GXM draws, so they are left alone here.
//==============================================================================

#include "Entropy/Vita/vita_private.hpp"
#include "vita_queue.hpp"             // the frame's GPU work as jobs (RenderThread)
#include <psp2/kernel/processmgr.h>     // sceKernelGetProcessTimeWide (R8d)

// The Xbox data lays these out as MSVC does: derived fields start after the
// base's full (padded) size. Compile-time checks (C++98: negative array size).
typedef char vita_check_geom_no_tail_padding[ (offsetof( geom, m_VitaTailPad ) + sizeof(s32) == sizeof(geom)) ? 1 : -1 ];
typedef char vita_check_skin_geom_layout    [ (offsetof( skin_geom,  m_nDList    ) == sizeof(geom)) ? 1 : -1 ];
typedef char vita_check_rigid_geom_layout   [ (offsetof( rigid_geom, m_Collision ) == sizeof(geom)) ? 1 : -1 ];

template< class T >
static void vita_RegisterVerts( const char* pResourceName, T& DList )
{
    ASSERT( DList.pVert && (DList.nVerts > 0) );
    vert_factory::handle hVert = g_VertFactory.Create( pResourceName,
                                                       DList.nVerts * sizeof( DList.pVert[0] ),
                                                       DList.pVert );
    DList.hVert = hVert;
    DList.pVert = (__typeof__(DList.pVert))hVert->m_Ptr;   // -std=c++98: __typeof__, not typeof
}

template< class T >
static void vita_UnregisterVerts( T& DList )
{
    if( DList.hVert )
    {
        delete (vert_factory::handle)DList.hVert;
        DList.hVert = NULL;
        DList.pVert = NULL;
    }
}

//------------------------------------------------------------------------------
//  R4: each rigid display list also gets a GPU copy (vita_d3d.hpp), in CDRAM,
//  which the CPU writes uncached: user code on the Vita cannot write back the
//  data cache, so the GPU must not read the game heap (decided 2026-12-21,
//  option B). The heap copy stays for collision. The record hangs off
//  hPushBuffer, which only the Xbox's NV2A push buffers used.
//------------------------------------------------------------------------------

#include "vita_d3d.hpp"
#include "vita_shader_mgr.hpp"
#include "Entropy/Vita/vita_vram.hpp"
#include "vita_log.hpp"
#include "vita_gxm.hpp"                 // R7: render targets (vita_pipeline.inl)

static u32 s_GpuGeomBytes;          // rigid geometry copied to CDRAM, live
static u32 s_GpuGeomFailed;         // display lists left without a copy

// The Xbox's NORMPACKED3: signed 11:11:10 bits for x:y:z (GeomCompiler.cpp
// packs x*1023, y*1023, z*511). To S8N, which reads back as n/127.
static void UnpackNormal( u32 P, s8* pOut )
{
    const s32 X = (s32)(P << 21) >> 21;
    const s32 Y = (s32)(P << 10) >> 21;
    const s32 Z = (s32)P >> 22;
    const f32 v[3] = { X / 1023.0f, Y / 1023.0f, Z / 511.0f };
    for( s32 i = 0; i < 3; i++ )
    {
        s32 n = (s32)(v[i] * 127.0f + (v[i] < 0.0f ? -0.5f : 0.5f));
        pOut[i] = (s8)MAX( -127, MIN( 127, n ) );
    }
    pOut[3] = 127;                  // w = 1, as Direct3D gives a NORMPACKED3
}

enum { SEAM_LIFT = 10 };       // units a patched seam edge is raised (vita_SeamLift)

static void vita_MakeGpuCopy( const char* pResourceName, rigid_geom::dlist_xbox& DList, f32 LiftAboveY = F32_MAX )
{
    DList.hPushBuffer = NULL;
    if( DList.nVerts <= 0 || DList.nIndices < 3 || !DList.pIndices )
        return;
    vita_gpu_dlist* pG = new vita_gpu_dlist;
    x_memset( pG, 0, sizeof(*pG) );
    const u32 VBytes = (u32)DList.nVerts * sizeof(vita_rigid_vert);
    const u32 IBytes = (u32)DList.nIndices * sizeof(u16);
    pG->pVert  = (vita_rigid_vert*)vita_gpumem_Alloc( VBytes, &pG->hVert );
    pG->pIndex = pG->pVert ? (u16*)vita_gpumem_Alloc( IBytes, &pG->hIndex ) : NULL;
    if( !pG->pIndex )
    {
        vita_gpumem_Free( pG->hVert );
        delete pG;
        if( !s_GpuGeomFailed++ )
            vita_log( VB_VMEM, "geometry: %s: %u KiB of CDRAM not available: this mesh will not draw "
                      "(%u KiB of geometry in CDRAM so far)", pResourceName, (VBytes + IBytes) >> 10, s_GpuGeomBytes >> 10 );
        return;
    }
    // Built on the stack in batches, then written out: CDRAM is uncached for
    // the CPU, so writes should be whole and sequential.
    vita_rigid_vert Tmp[64];
    for( s32 i = 0; i < DList.nVerts; i += 64 )
    {
        const s32 n = MIN( 64, DList.nVerts - i );
        for( s32 k = 0; k < n; k++ )
        {
            const rigid_geom::vertex_xbox& S = DList.pVert[i + k];
            vita_rigid_vert& D = Tmp[k];
            D.Pos[0] = S.Pos.X;  D.Pos[1] = S.Pos.Y;  D.Pos[2] = S.Pos.Z;
            if( S.Pos.Y >= LiftAboveY )
                D.Pos[1] += SEAM_LIFT;              // see vita_SeamLift
            UnpackNormal( S.PackedNormal, D.Normal );
            D.UV[0] = S.UV.X;    D.UV[1] = S.UV.Y;
        }
        x_memcpy( pG->pVert + i, Tmp, n * sizeof(vita_rigid_vert) );
    }
    x_memcpy( pG->pIndex, DList.pIndices, IBytes );
    pG->nVerts   = DList.nVerts;
    pG->nIndices = DList.nIndices;
    DList.hPushBuffer = pG;
    s_GpuGeomBytes += VBytes + IBytes;
}

static void vita_FreeGpuCopy( rigid_geom::dlist_xbox& DList )
{
    vita_gpu_dlist* pG = (vita_gpu_dlist*)DList.hPushBuffer;
    if( !pG )
        return;
    s_GpuGeomBytes -= (u32)pG->nVerts * sizeof(vita_rigid_vert) + (u32)pG->nIndices * sizeof(u16);
    vita_gpumem_Free( pG->hVert );
    vita_gpumem_Free( pG->hIndex );
    delete pG;
    DList.hPushBuffer = NULL;
}

// Seam patch (decided 2026-12-21). The hangar's door frames (meshes named
// AH_DuckDoor_*) sit about 6 units behind the wall above them, and no face
// closes that step: seen from below, a sliver of whatever is behind the wall
// (the bright roof dome) shows along the seam and flickers as the view moves
// (measured: wall bottom edge y 400.000 at z -7524.4, frame top edge y 399.995
// at z -7530.6). The original level has the gap too. The GPU copy raises each
// such frame's top edge (vertices within 0.5 of its mesh's top) by SEAM_LIFT,
// tucking it behind the wall; collision and the source data are unchanged.
// Returns the Y above which this display list's vertices are lifted.
static f32 vita_SeamLift( const char* pResourceName, rigid_geom* pGeom, s32 iDList )
{
    for( s32 m = 0; m < pGeom->m_nMeshes; m++ )
    {
        const char* pName = pGeom->GetMeshName( m );
        if( !pName || x_strncmp( pName, "AH_DuckDoor_", 12 ) )
            continue;
        const geom::mesh& M = pGeom->m_pMesh[m];
        for( s32 s = M.iSubMesh; s < M.iSubMesh + M.nSubMeshes; s++ )
        {
            if( pGeom->m_pSubMesh[s].iDList != iDList )
                continue;
            const f32 Top = M.BBox.Max.GetY();
            vita_log( VB_INFO, "geometry: %s: seam patch: mesh '%s' display list %d: top edge (local y >= %.2f) raised %d units "
                      "behind the wall above it", pResourceName, pName, (int)iDList, Top - 0.5f, (int)SEAM_LIFT );
            return Top - 0.5f;
        }
    }
    return F32_MAX;
}

void xbox_PreRegister( const char* pResourceName, rigid_geom* pGeom )
{
    for( s32 i = 0; i < pGeom->m_nDList; i++ )
    {
        vita_RegisterVerts( pResourceName, pGeom->m_System.pXbox[i] );
        vita_MakeGpuCopy  ( pResourceName, pGeom->m_System.pXbox[i], vita_SeamLift( pResourceName, pGeom, i ) );
    }
}

//------------------------------------------------------------------------------
//  R5: skinned display lists. Each XBOX_CMD_DRAW_SECTION is an NV2A push
//  buffer that GeomCompiler built with XGCompileDrawIndexedVertices
//  (GeomCompiler.cpp, STRIPE_GEOMS 1: triangle strips). At load each push
//  buffer is decoded into triangle-list indices in one GPU index buffer, and
//  its command becomes "draw this range". Command words as xemu decodes them
//  (hw/xbox/nv2a/pfifo.c, pfifo_run_pusher): (word & 0xe0030003) == 0 is an
//  increasing method, == 0x40000000 non-increasing; method = word & 0x1ffc,
//  count = (word >> 18) & 0x7ff; anything else (jump, call, return) is not
//  expected in a compiled draw and stops the decode. Methods (xemu
//  nv2a_regs.h): NV097_SET_BEGIN_END 0x17FC (5 triangles, 6 strip, 0 end),
//  NV097_ARRAY_ELEMENT16 0x1800 (two indices a word), NV097_ARRAY_ELEMENT32
//  0x1808 (one). Which half of an ARRAY_ELEMENT16 word comes first is not in
//  those sources: both are tried, and the result is checked at load against
//  the display list's own triangle list (pIndex, the compiler's input).
//------------------------------------------------------------------------------

// Triangle strip -> triangle list. pStrip holds n indices; writes up to
// (n - 2) * 3 indices to pOut and returns how many it wrote.
static s32 vita_StripToTriangles( const u16* pStrip, s32 n, u16* pOut )
{
    // Triangle i is (i-2, i-1, i); odd ones have the opposite winding, so
    // their first two are swapped. Degenerates (strip joins) are skipped but
    // still count for the alternation.
    s32 nOut = 0;
    for( s32 i = 2; i < n; i++ )
    {
        const u16 a = pStrip[i - 2], b = pStrip[i - 1], c = pStrip[i];
        if( a == b || b == c || a == c )
            continue;
        const xbool bOdd = (i & 1);
        pOut[nOut++] = bOdd ? b : a;
        pOut[nOut++] = bOdd ? a : b;
        pOut[nOut++] = c;
    }
    return nOut;
}

// Decodes one push buffer, appending triangle-list indices to pOut (room for
// MaxOut). Returns the number written, or -1 if the buffer holds something
// other than indexed triangle strips/lists.
static const char* s_pDecodeWhy;     // why the last decode failed
static u32         s_DecodeAt;       // at which word

static s32 vita_DecodePush( const u8* pPush, u32 Len, xbool bLowFirst, u16* pStrip, s32 MaxStrip, u16* pOut, s32 MaxOut )
{
    const u32* W = (const u32*)pPush;
    const u32  nW = Len / 4;
    s32 nOut = 0, nStrip = 0;
    u32 Prim = 0;
    s_pDecodeWhy = NULL;  s_DecodeAt = 0;
    for( u32 i = 0; i < nW; )
    {
        const u32 w = W[i++];
        const u32 Kind = w & 0xe0030003;
        if( Kind != 0 && Kind != 0x40000000 && Prim == 0 )
            break;      // after the primitive's END: leftover bytes past the commands (seen: one stray word), not read by the GPU
        if( Kind != 0 && Kind != 0x40000000 )
        { s_pDecodeWhy = "a jump, call, return or reserved command word"; s_DecodeAt = i - 1; return -1; }
        const xbool bNonInc = (Kind == 0x40000000);
        const u32   Method  = w & 0x1ffc;
        const u32   Count   = (w >> 18) & 0x7ff;
        for( u32 k = 0; k < Count && i < nW; k++ )
        {
            const u32 m = bNonInc ? Method : Method + 4 * k;
            const u32 P = W[i++];
            if( m == 0x17FC )                               // NV097_SET_BEGIN_END
            {
                if( P == 0 )
                {
                    if( Prim == 6 )
                    {
                        if( nOut + (nStrip - 2) * 3 > MaxOut ) { s_pDecodeWhy = "output full"; s_DecodeAt = i - 1; return -1; }
                        if( nStrip >= 3 ) nOut += vita_StripToTriangles( pStrip, nStrip, pOut + nOut );
                    }
                    else if( Prim == 5 )
                    {
                        if( nOut + nStrip > MaxOut ) { s_pDecodeWhy = "output full"; s_DecodeAt = i - 1; return -1; }
                        x_memcpy( pOut + nOut, pStrip, (nStrip - nStrip % 3) * sizeof(u16) );
                        nOut += nStrip - nStrip % 3;
                    }
                    else if( Prim != 0 )
                    { s_pDecodeWhy = "a primitive other than triangles or a strip"; s_DecodeAt = i - 1; return -1; }
                    Prim = 0;  nStrip = 0;
                }
                else
                {
                    Prim = P;  nStrip = 0;
                }
            }
            else if( m == 0x1800 )                          // NV097_ARRAY_ELEMENT16
            {
                if( nStrip + 2 > MaxStrip ) { s_pDecodeWhy = "strip buffer full"; s_DecodeAt = i - 1; return -1; }
                const u16 Lo = (u16)(P & 0xFFFF), Hi = (u16)(P >> 16);
                pStrip[nStrip++] = bLowFirst ? Lo : Hi;
                pStrip[nStrip++] = bLowFirst ? Hi : Lo;
            }
            else if( m == 0x1808 )                          // NV097_ARRAY_ELEMENT32
            {
                if( nStrip + 1 > MaxStrip ) { s_pDecodeWhy = "strip buffer full"; s_DecodeAt = i - 1; return -1; }
                pStrip[nStrip++] = (u16)P;
            }
        }
    }
    // Some sections stop before the closing SET_BEGIN_END(0) (seen: a
    // 1260-byte strip whose last command is its index list): finish it.
    if( Prim == 6 && nStrip >= 3 )
    {
        if( nOut + (nStrip - 2) * 3 > MaxOut ) return -1;
        nOut += vita_StripToTriangles( pStrip, nStrip, pOut + nOut );
    }
    else if( Prim == 5 && nStrip >= 3 )
    {
        if( nOut + nStrip > MaxOut ) return -1;
        x_memcpy( pOut + nOut, pStrip, (nStrip - nStrip % 3) * sizeof(u16) );
        nOut += nStrip - nStrip % 3;
    }
    return nOut;
}

// Checking key for a triangle: its three indices sorted (48 bits), shifted
// up one, with bit 0 = 1 if the original order is an odd permutation of the
// sorted one (the opposite winding).
static u64 vita_TriKey( u16 a, u16 b, u16 c )
{
    u32 Swaps = 0;
    if( a > b ) { u16 t = a; a = b; b = t; Swaps++; }
    if( b > c ) { u16 t = b; b = c; c = t; Swaps++; }
    if( a > b ) { u16 t = a; a = b; b = t; Swaps++; }
    return ((((u64)a << 32) | ((u64)b << 16) | c) << 1) | (Swaps & 1);
}

static s32 vita_CompareKey( const void* pA, const void* pB )
{
    const u64 A = *(const u64*)pA >> 1, B = *(const u64*)pB >> 1;
    return (A < B) ? -1 : (A > B) ? 1 : 0;
}

struct vita_skin_check { s32 nTris, nFound, nSameWinding, nBothInRef, nRewound; };

// Decodes every draw section of a display list with one index-half order.
// Fills pCmd/pTris and returns the index count, or -1 if a section failed.
static s32 vita_DecodeSkin( const skin_geom::dlist_xbox& DList, xbool bLowFirst, u16* pStrip, s32 MaxStrip,
                            u16* pTris, s32 MaxTris, vita_skin_cmd* pCmd )
{
    s32 nTris = 0;
    for( s32 k = 0; k < DList.nCommands; k++ )
    {
        const skin_geom::command_xbox& C = DList.pCmd[k];
        vita_skin_cmd& D = pCmd[k];
        x_memset( &D, 0, sizeof(D) );
        if( C.Cmd == skin_geom::XBOX_CMD_UPLOAD_MATRIX )
        {
            // Arg1 = bone ID, Arg2 = cache slot (GeomCompiler.cpp)
            D.Type = vita_skin_cmd::UPLOAD;  D.Bone = (u16)C.Arg1;  D.Slot = C.Arg2;
        }
        else if( C.Cmd == skin_geom::XBOX_CMD_DRAW_SECTION )
        {
            // Arg1 = bytes, Arg2 = offset into pPushBuffer (GeomCompiler.cpp)
            if( C.Arg2 + C.Arg1 > DList.nPushSize )
                return -1;
            const s32 n = vita_DecodePush( DList.pPushBuffer + C.Arg2, C.Arg1, bLowFirst, pStrip, MaxStrip,
                                           pTris + nTris, MaxTris - nTris );
            if( n < 0 )
                return -1;
            D.Type = vita_skin_cmd::DRAW;  D.First = (u32)nTris;  D.Count = (u32)n;
            nTris += n;
        }
    }
    return nTris;
}

// Compares decoded triangles with the display list's own triangle list.
// With bRewind, a triangle wound against its match is given the list's winding.
static vita_skin_check vita_CheckSkin( const skin_geom::dlist_xbox& DList, u16* pTris, s32 nIdx, u64* pKeys, xbool bRewind = FALSE )
{
    vita_skin_check R = { nIdx / 3, 0, 0, 0, 0 };
    const s32 nRef = DList.nIndices / 3;
    for( s32 t = 0; t < nRef; t++ )
        pKeys[t] = vita_TriKey( DList.pIndex[t * 3], DList.pIndex[t * 3 + 1], DList.pIndex[t * 3 + 2] );
    x_qsort( pKeys, nRef, sizeof(u64), vita_CompareKey );
    for( s32 t = 0; t < R.nTris; t++ )
    {
        const u64 K = vita_TriKey( pTris[t * 3], pTris[t * 3 + 1], pTris[t * 3 + 2] );
        const u64* pHit = (const u64*)x_bsearch( &K, pKeys, nRef, sizeof(u64), vita_CompareKey );
        if( !pHit )
            continue;
        R.nFound++;
        if( (*pHit & 1) == (K & 1) )
            R.nSameWinding++;
        else
        {
            // the same three vertices may be in the list twice, once each way
            // (a double-sided face): then this triangle matches the other one
            const u64* pFirst = pHit; const u64* pLast = pHit;
            while( pFirst > pKeys && (pFirst[-1] >> 1) == (K >> 1) ) pFirst--;
            while( pLast < pKeys + nRef - 1 && (pLast[1] >> 1) == (K >> 1) ) pLast++;
            xbool bMatched = FALSE;
            for( const u64* q = pFirst; q <= pLast; q++ )
                if( (*q & 1) == (K & 1) ) { R.nSameWinding++; R.nBothInRef++; bMatched = TRUE; break; }
            if( !bMatched && bRewind )
            {
                u16 x = pTris[t * 3 + 1]; pTris[t * 3 + 1] = pTris[t * 3 + 2]; pTris[t * 3 + 2] = x;
                R.nRewound++;
            }
        }
    }
    return R;
}

static u32 s_SkinLists, s_SkinFailed, s_SkinBytes;

static void vita_MakeSkinCopy( const char* pResourceName, skin_geom::dlist_xbox& DList )
{
    DList.hPushBuffer = NULL;
    if( DList.nVerts <= 0 || DList.nCommands <= 0 || !DList.pPushBuffer )
        return;
    const s32 MaxStrip = (s32)DList.nPushSize / 2 + 8;
    const s32 MaxTris  = (s32)DList.nPushSize * 2 + 16;
    u16* pStrip = (u16*)x_malloc( MaxStrip * sizeof(u16) );
    u16* pTris  = (u16*)x_malloc( MaxTris  * sizeof(u16) );
    u64* pKeys  = (u64*)x_malloc( (DList.nIndices / 3 + 1) * sizeof(u64) );
    vita_skin_cmd* pCmd = (vita_skin_cmd*)x_malloc( DList.nCommands * sizeof(vita_skin_cmd) );
    vita_gpu_skin* pS = NULL;
    if( !pStrip || !pTris || !pKeys || !pCmd )
    {
        vita_log( VB_RAM, "geometry: %s: no RAM to convert a skinned display list: it will not draw", pResourceName );
        goto done;
    }
    {
        // Decode with the low half first, check against pIndex, else the high half.
        xbool bLow = TRUE;
        s32 nIdx = vita_DecodeSkin( DList, TRUE, pStrip, MaxStrip, pTris, MaxTris, pCmd );
        vita_skin_check R = { 0, 0, 0, 0, 0 };
        if( nIdx >= 0 && DList.nIndices >= 3 && DList.pIndex )
            R = vita_CheckSkin( DList, pTris, nIdx, pKeys );
        if( nIdx < 0 || R.nFound < R.nTris || R.nTris * 3 != DList.nIndices )
        {
            const s32 nIdx2 = vita_DecodeSkin( DList, FALSE, pStrip, MaxStrip, pTris, MaxTris, pCmd );
            vita_skin_check R2 = { 0, 0, 0, 0, 0 };
            if( nIdx2 >= 0 && DList.nIndices >= 3 && DList.pIndex )
                R2 = vita_CheckSkin( DList, pTris, nIdx2, pKeys );
            if( nIdx2 >= 0 && (nIdx < 0 || R2.nFound > R.nFound) )
            {
                nIdx = nIdx2;  R = R2;  bLow = FALSE;
            }
            else
                nIdx = vita_DecodeSkin( DList, TRUE, pStrip, MaxStrip, pTris, MaxTris, pCmd );
        }
        if( nIdx < 3 )
        {
            if( s_SkinFailed++ < 4 )
            {
                vita_log( VB_INFO, "geometry: %s: a skinned display list's push buffer did not decode (%u bytes, %d commands, "
                          "%d triangles in its list): %s at word %u: it will not draw", pResourceName, (unsigned)DList.nPushSize,
                          (int)DList.nCommands, (int)(DList.nIndices / 3), s_pDecodeWhy ? s_pDecodeWhy : "no triangles",
                          (unsigned)s_DecodeAt );
                if( DList.nPushSize >= 4 )
                {
                    const u32* W = (const u32*)DList.pPushBuffer;
                    const u32 nW = DList.nPushSize / 4;
                    const u32 From = (s_DecodeAt >= 4) ? s_DecodeAt - 4 : 0;
                    char Line[256]; s32 n = 0;
                    for( u32 k = From; k < MIN( nW, From + 12 ); k++ )
                        n += x_sprintf( Line + n, " %08X", W[k] );
                    vita_log( VB_INFO, "geometry:   words %u-%u:%s (of %u)", (unsigned)From, (unsigned)MIN( nW, From + 12 ) - 1, Line, (unsigned)nW );
                }
                for( s32 k = 0; k < DList.nCommands; k++ )
                {
                    const skin_geom::command_xbox& C = DList.pCmd[k];
                    const u32* W = (C.Cmd == skin_geom::XBOX_CMD_DRAW_SECTION && C.Arg2 + 32 <= DList.nPushSize)
                                 ? (const u32*)(DList.pPushBuffer + C.Arg2) : NULL;
                    if( W )
                        vita_log( VB_INFO, "geometry:   command %d: draw %u bytes at %u: %08X %08X %08X %08X %08X %08X %08X %08X",
                                  (int)k, (unsigned)C.Arg1, (unsigned)C.Arg2, W[0], W[1], W[2], W[3], W[4], W[5], W[6], W[7] );
                    else
                        vita_log( VB_INFO, "geometry:   command %d: type %u args %u %u", (int)k, (unsigned)C.Cmd,
                                  (unsigned)C.Arg1, (unsigned)C.Arg2 );
                }
            }
            goto done;
        }
        // Winding: the triangle list's own order is the reference. Mostly the
        // other way round means the strip rule is reversed: flip them all.
        xbool bFlipped = FALSE;
        if( R.nFound && R.nSameWinding * 2 < R.nFound )
        {
            for( s32 t = 0; t + 2 < nIdx; t += 3 ) { u16 x = pTris[t + 1]; pTris[t + 1] = pTris[t + 2]; pTris[t + 2] = x; }
            bFlipped = TRUE;
        }
        // The few triangles still wound against the list (seen: 4-10 in a
        // thousand, strips joined with the other parity) take the list's
        // winding, so culling keeps exactly the faces the Xbox kept.
        s32 nRewound = 0;
        if( R.nFound && DList.pIndex )
            nRewound = vita_CheckSkin( DList, pTris, nIdx, pKeys, TRUE ).nRewound;
        const xbool bExact = (R.nFound == R.nTris) && (R.nTris * 3 == DList.nIndices);
        if( s_SkinLists == 0 || !bExact )
            vita_log( VB_INFO, "geometry: %s: skinned display list: %d triangles decoded (%s half first), %d of them in its "
                      "triangle list of %d, %d with its winding (%d of those double-sided)%s%s", pResourceName, R.nTris,
                      bLow ? "low" : "high", R.nFound, DList.nIndices / 3,
                      bFlipped ? R.nFound - R.nSameWinding : R.nSameWinding, R.nBothInRef,
                      bFlipped ? " after flipping all" : "", bExact ? ": exact" : ": NOT exact" );
        if( nRewound )
            vita_log( VB_INFO, "geometry: %s:   %d triangles given the triangle list's winding", pResourceName, nRewound );

        // GPU copy: vertices and decoded indices in CDRAM
        pS = new vita_gpu_skin;
        x_memset( pS, 0, sizeof(*pS) );
        const u32 VBytes = (u32)DList.nVerts * sizeof(vita_skin_vert);
        const u32 IBytes = (u32)nIdx * sizeof(u16);
        vita_skin_vert* pV = (vita_skin_vert*)vita_gpumem_Alloc( VBytes, &pS->DList.hVert );
        u16* pI = pV ? (u16*)vita_gpumem_Alloc( IBytes, &pS->DList.hIndex ) : NULL;
        if( !pI )
        {
            vita_gpumem_Free( pS->DList.hVert );
            delete pS;  pS = NULL;
            if( !s_GpuGeomFailed++ )
                vita_log( VB_VMEM, "geometry: %s: %u KiB of CDRAM not available: this mesh will not draw",
                          pResourceName, (VBytes + IBytes) >> 10 );
            goto done;
        }
        vita_skin_vert Tmp[64];
        for( s32 i = 0; i < DList.nVerts; i += 64 )
        {
            const s32 n = MIN( 64, DList.nVerts - i );
            for( s32 k = 0; k < n; k++ )
            {
                const skin_geom::vertex_xbox& S = DList.pVert[i + k];
                vita_skin_vert& D = Tmp[k];
                D.Pos[0] = S.Pos.X;  D.Pos[1] = S.Pos.Y;  D.Pos[2] = S.Pos.Z;
                UnpackNormal( S.PackedNormal, D.Normal );
                D.UVW[0] = S.UV.X;  D.UVW[1] = S.UV.Y;  D.UVW[2] = S.Weights.X;  D.UVW[3] = S.Weights.Y;
                D.Bones[0] = S.Bones.X;  D.Bones[1] = S.Bones.Y;
            }
            x_memcpy( pV + i, Tmp, n * sizeof(vita_skin_vert) );
        }
        x_memcpy( pI, pTris, IBytes );
        pS->DList.pVert    = (vita_rigid_vert*)pV;
        pS->DList.pIndex   = pI;
        pS->DList.nVerts   = DList.nVerts;
        pS->DList.nIndices = nIdx;
        pS->DList.bSkin    = 1;
        pS->nCmds = DList.nCommands;
        pS->pCmd  = pCmd;  pCmd = NULL;
        DList.hPushBuffer = pS;
        s_SkinLists++;
        s_SkinBytes    += VBytes + IBytes;
        s_GpuGeomBytes += VBytes + IBytes;
    }
done:
    x_free( pStrip );  x_free( pTris );  x_free( pKeys );  x_free( pCmd );
}

static void vita_FreeSkinCopy( skin_geom::dlist_xbox& DList )
{
    vita_gpu_skin* pS = (vita_gpu_skin*)DList.hPushBuffer;
    if( !pS )
        return;
    const u32 Bytes = (u32)pS->DList.nVerts * sizeof(vita_skin_vert) + (u32)pS->DList.nIndices * sizeof(u16);
    s_SkinBytes -= Bytes;  s_GpuGeomBytes -= Bytes;  s_SkinLists--;
    vita_gpumem_Free( pS->DList.hVert );
    vita_gpumem_Free( pS->DList.hIndex );
    x_free( pS->pCmd );
    delete pS;
    DList.hPushBuffer = NULL;
}

void xbox_PreRegister( const char* pResourceName, skin_geom* pGeom )
{
    for( s32 i = 0; i < pGeom->m_nDList; i++ )
    {
        vita_RegisterVerts( pResourceName, pGeom->m_System.pXbox[i] );
        vita_MakeSkinCopy ( pResourceName, pGeom->m_System.pXbox[i] );
    }
}

void xbox_Unregister( rigid_geom* pGeom )
{
    for( s32 i = 0; i < pGeom->m_nDList; i++ )
    {
        vita_UnregisterVerts( pGeom->m_System.pXbox[i] );
        vita_FreeGpuCopy    ( pGeom->m_System.pXbox[i] );
    }
}

void xbox_Unregister( skin_geom* pGeom )
{
    for( s32 i = 0; i < pGeom->m_nDList; i++ )
    {
        vita_UnregisterVerts( pGeom->m_System.pXbox[i] );
        vita_FreeSkinCopy   ( pGeom->m_System.pXbox[i] );
    }
}

//==============================================================================

void platform_Init( void )
{
    VITA_RENDER_STUB( "platform_Init" );
}

void platform_Kill( void )
{
    VITA_RENDER_STUB( "platform_Kill" );
}

void platform_BeginSession( u32 nPlayers )
{
    VITA_RENDER_STUB( "platform_BeginSession" ); (void)nPlayers;
}

void platform_EndSession( void )
{
    VITA_RENDER_STUB( "platform_EndSession" );
}

void platform_RegisterMaterial( material& Mat )
{
    VITA_RENDER_STUB( "platform_RegisterMaterial" ); (void)Mat;
}

void platform_RegisterSkinGeom( skin_geom& Geom )
{
    VITA_RENDER_STUB( "platform_RegisterSkinGeom" ); (void)Geom;
}

void platform_RegisterRigidGeom( rigid_geom& Geom )
{
    VITA_RENDER_STUB( "platform_RegisterRigidGeom" ); (void)Geom;
}

void platform_UnregisterSkinGeom( skin_geom& Geom )
{
    VITA_RENDER_STUB( "platform_UnregisterSkinGeom" ); (void)Geom;
}

void platform_UnregisterRigidGeom( rigid_geom& Geom )
{
    VITA_RENDER_STUB( "platform_UnregisterRigidGeom" ); (void)Geom;
}

void platform_RegisterRigidInstance( rigid_geom& Geom, render::hgeom_inst hInst )
{
    VITA_RENDER_STUB( "platform_RegisterRigidInstance" ); (void)Geom; (void)hInst;
}

void platform_RegisterSkinInstance( skin_geom& Geom, render::hgeom_inst hInst )
{
    VITA_RENDER_STUB( "platform_RegisterSkinInstance" ); (void)Geom; (void)hInst;
}

void platform_UnregisterRigidInstance( render::hgeom_inst hInst )
{
    VITA_RENDER_STUB( "platform_UnregisterRigidInstance" ); (void)hInst;
}

void platform_UnregisterSkinInstance( render::hgeom_inst hInst )
{
    VITA_RENDER_STUB( "platform_UnregisterSkinInstance" ); (void)hInst;
}

//==============================================================================
//  R8a raw-data mode (Xbox: xbox_platform.inl 1057-1560): decals (raw strips),
//  particle sprites and velocity sprites. As on the Xbox the vertices are built
//  on the CPU and go through draw_ (vita_draw.cpp's vertex ring); the material
//  picks the blend and the pixel rule:
//    rgba = tex * vertex   (Xbox ps bRgbaByTex0, and bAlpha of the subtractive and glow sprites:
//                           PS0008.psh is "mul r0,t0,v0" too, also in the retail default.xbe.
//                           xbox_platform.inl's comment "mov r0.a,t0.a" is wrong: sprites fade.)
//  Sprites go as quads (4 vertices, shared index list) instead of 6 vertices.
//==============================================================================

static const f32        s_RawItoF       = 1.0f / 4096.0f;  // Xbox ItoFScale (s16 UVs)
static const u32        RAW_SKIP_FLAG   = 0x8000;          // decal_vert::FLAG_SKIP_TRIANGLE, sprite "inactive"
static const xbitmap*   s_pRawBitmap    = NULL;
static s32              s_RawBlend      = 0;
// R8d: last frame that wrote the glow mask (0: none yet). Two, as they have two writers: the
// recorded passes (known only once they ran, vita_queue.hpp) and the raw sprites, when recorded.
static u32              s_GlowFrame     = 0;
static u32              s_RawGlowFrame  = 0;
static u32              s_RawFlags      = 0;
static xbool            s_bRawGlow      = FALSE;

#if !defined(X_RETAIL)
// Dev: the sprites' area per texture (numbers as in the "raw mode: texture" lines; 0: the ones past the
// table) and how much of it cutting the texture's empty corners off would save.
#define RAW_TEX_MAX 96
struct raw_tex { s32 W, H, Blend; u32 SeenFrame; f32 Empty, Cut; };     // Cut: < 0 not measured yet
static raw_tex      s_RawTex[RAW_TEX_MAX + 1];
enum { VITA_PROBE_BEAMS = 1, VITA_PROBE_GLOW = 2, VITA_PROBE_BLUR = 4, VITA_PROBE_RAW = 8 };   // VolumetricLight.cpp has the 1 too
static s32          s_iRawTex;                              // the current one
static volatile u32 s_RawTexArea[2][RAW_TEX_MAX + 1];       // 1/1000 screens, never reset; [0] by the jobs, [1] by the game thread
static u32          s_RawTexSeen[RAW_TEX_MAX + 1];

// Nothing to see in a 4x4 block of a DXT texture: alpha under 4 of 255, or black when added.
static xbool RawBlockEmpty( const u8* p, u32 Base, s32 Blend )
{
    const u8* pC = p;
    if( Base == SCE_GXM_TEXTURE_BASE_FORMAT_UBC3 )
    {
        u32 A = MAX( p[0], p[1] );
        if( p[0] <= p[1] )              // code 7 is 255 here
        {
            u64 Bits = 0;
            for( s32 i = 0; i < 6; i++ ) Bits |= (u64)p[2 + i] << (8 * i);
            for( s32 i = 0; i < 16; i++ ) if( ((Bits >> (3 * i)) & 7) == 7 ) A = 255;
        }
        if( A < 4 )
            return TRUE;
        pC = p + 8;
    }
    else if( Base == SCE_GXM_TEXTURE_BASE_FORMAT_UBC2 )
    {
        u32 A = 0;
        for( s32 i = 0; i < 8; i++ ) A |= p[i];
        if( !A )
            return TRUE;
        pC = p + 8;
    }
    return Blend == render::BLEND_MODE_ADDITIVE && !(pC[0] | pC[1] | pC[2] | pC[3]);
}

// Once per texture, some frames after its upload (the GPU copies it into place).
static void RawTexMeasure( raw_tex& R, const xbitmap& Bitmap )
{
    R.Cut = 0.0f;
    vram_Activate( Bitmap );
    s32 W = 0, H = 0;
    const SceGxmTexture* pT = vita_vram_GetTexture( vita_vram_GetActive(), &W, &H );
    if( !pT || W != H || W < 16 )
        return;
    const u32 Base = (u32)sceGxmTextureGetFormat( pT ) & 0x9F000000u;
    const xbool b32 = Base == SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8;     // linear, alpha in the top byte
    if( !b32 && Base != SCE_GXM_TEXTURE_BASE_FORMAT_UBC1 && Base != SCE_GXM_TEXTURE_BASE_FORMAT_UBC2 && Base != SCE_GXM_TEXTURE_BASE_FORMAT_UBC3 )
        return;
    const u8* pData = (const u8*)sceGxmTextureGetData( pT );
    const s32 N = W / 4, Size = Base == SCE_GXM_TEXTURE_BASE_FORMAT_UBC1 ? 8 : 16;
    u32 Sum = 0;
    s32 nEmpty = 0, Near[4] = { N, N, N, N };       // blocks along an edge that can go, per corner
    for( s32 i = 0; i < N * N; i++ )
    {
        xbool bEmpty = TRUE;
        if( b32 )
        {
            const u32* pRow = (const u32*)pData + (i / N) * 4 * W + (i % N) * 4;
            for( s32 k = 0; k < 16; k++ )
            {
                const u32 C = pRow[(k >> 2) * W + (k & 3)], A = C >> 24;
                const u32 Max = MAX( C & 0xff, MAX( (C >> 8) & 0xff, (C >> 16) & 0xff ) );
                Sum += Max * A;
                if( R.Blend == render::BLEND_MODE_ADDITIVE ? Max * A >= 255 : A >= 4 )
                    bEmpty = FALSE;
            }
        }
        else
        {
            u8 Block[16];
            x_memcpy( Block, pData + i * Size, Size );
            bEmpty = RawBlockEmpty( Block, Base, R.Blend );
        }
        if( bEmpty )
        {
            nEmpty++;
            continue;
        }
        s32 x = 0, y = 0;                           // which is which does not matter for the sum
        for( s32 b = 0; (1 << b) < N; b++ )
        {
            y |= ((i >> (2 * b))     & 1) << b;
            x |= ((i >> (2 * b + 1)) & 1) << b;
        }
        if( b32 )
        {
            x = i % N;
            y = i / N;
        }
        const s32 fx = N - 1 - x, fy = N - 1 - y;
        Near[0] = MIN( Near[0], x  + y  );
        Near[1] = MIN( Near[1], fx + y  );
        Near[2] = MIN( Near[2], x  + fy );
        Near[3] = MIN( Near[3], fx + fy );
    }
    R.Empty = (f32)nEmpty / (f32)(N * N);
    for( s32 k = 0; k < 4; k++ )
    {
        const f32 c = MIN( (f32)Near[k] / (f32)N, 0.5f );
        R.Cut += c * c * 0.5f;
    }
    if( b32 )
        vita_log( VB_INFO, "raw mode: texture %d: 32 bpp, blend %d, empty %.0f %%, corners %.0f %%, mean brightness x alpha %.1f of 255",
                  (int)(&R - s_RawTex), (int)R.Blend, R.Empty * 100.0f, R.Cut * 100.0f, (f32)Sum / 255.0f / (f32)(W * H) );
}

static void RawTexStats( u32 Frames )
{
    f32 Area[RAW_TEX_MAX + 1], Sum = 0.0f, Saved = 0.0f;
    for( s32 k = 0; k <= RAW_TEX_MAX; k++ )
    {
        const u32 Now = s_RawTexArea[0][k] + s_RawTexArea[1][k];
        Area[k] = (f32)(Now - s_RawTexSeen[k]) / 1000.0f / (f32)Frames;
        s_RawTexSeen[k] = Now;
        Sum   += Area[k];
        Saved += Area[k] * MAX( s_RawTex[k].Cut, 0.0f );
    }
    if( Sum < 0.5f )
        return;
    char Line[400];
    s32 Len = 0;
    Line[0] = 0;
    for( s32 n = 0; n < 6; n++ )
    {
        s32 Best = 0;
        for( s32 k = 1; k <= RAW_TEX_MAX; k++ )
            if( Area[k] > Area[Best] ) Best = k;
        if( Area[Best] < 0.05f )
            break;
        const raw_tex& R = s_RawTex[Best];
        Len += x_sprintf( Line + Len, "%s%d %dx%d blend %d: %.2f (empty %.0f %%, corners %.0f %%)", Len ? ", " : "", (int)Best,
                          (int)R.W, (int)R.H, (int)R.Blend, Area[Best], R.Empty * 100.0f, R.Cut * 100.0f );
        Area[Best] = 0.0f;
    }
    vita_log( VB_INFO, "sprite area: %.2f screens per frame, cutting empty corners would save %.2f; by texture: %s", Sum, Saved, Line );
}
#endif

// Diagnostics: what raw mode drew, every 300 frames.
static u32 s_RawStats[5];       // strip triangles, sprites, velocity sprites, env-map materials, glow materials
static u32 s_RawStatsFrame;
static volatile u32 s_RawJobTris;       // RawJobs: strip triangles so far, counted by the jobs, never reset
static u32 s_RawJobTrisSeen;
static void RawStats( void )
{
    const u32 Frame = vita_gxm_frame_number();
    if( Frame - s_RawStatsFrame < 300 )
        return;
    const u32 JobTris = s_RawJobTris;
    s_RawStats[0]   += JobTris - s_RawJobTrisSeen;
    s_RawJobTrisSeen = JobTris;
    if( s_RawStats[0] | s_RawStats[1] | s_RawStats[2] )
        vita_log( VB_INFO, "raw mode: last %u frames: %u decal triangles, %u sprites, %u velocity sprites; "
                  "materials env-map %u, glow %u", Frame - s_RawStatsFrame,
                  s_RawStats[0], s_RawStats[1], s_RawStats[2], s_RawStats[3], s_RawStats[4] );
#if !defined(X_RETAIL)
    RawTexStats( Frame - s_RawStatsFrame );
#endif
    s_RawStatsFrame = Frame;
    memset( s_RawStats, 0, sizeof(s_RawStats) );
}

static u32 RawDrawFlags( void )
{
    u32 Flags = s_RawFlags;
    if( s_bRawGlow )
        Flags |= DRAW_XBOX_WRITE_A;     // Xbox: COLORWRITEENABLE_ALL, the glow mask in destination alpha (R8d)
    return Flags;
}

// The Xbox's u32 colours swap red and blue (xbox_platform.inl RenderRawStrips).
static inline xcolor RawStripColor( u32 C )
{
    return xcolor( (C & 0xff00ff00) + ((C & 0x00ff0000) >> 16) + ((C & 0x000000ff) << 16) );
}

// Sprite colours: R in the low byte (Render3dSprites).
static inline xcolor RawSpriteColor( u32 C )
{
    return xcolor( (u8)(C & 0xff), (u8)((C >> 8) & 0xff), (u8)((C >> 16) & 0xff), (u8)(C >> 24) );
}

// config.ini RawMode: 1 = draw (default), 0 = skip raw-mode draws, 2 = A/B,
// off for 600 frames then on for 600 (each state covers a full 300-frame
// frame-timing window). Dev switch for measuring R8a's cost in one spot.
s32 vita_config_Int( const char* pKey, s32 Default );    // vita_engine.cpp
static xbool s_bRawOff = FALSE;

#if !defined(X_RETAIL)
// config.ini GpuProbe = 1 (default 0): takes parts of the picture away, one kind per timing report with
// a normal report before each, to see what they cost the GPU. For a player who stands still.
u32 vita_GpuProbe( void )               // VITA_PROBE_*: what is off now; any thread
{
    static const u8 s_Off[10] = { 0, VITA_PROBE_BEAMS, 0, VITA_PROBE_GLOW, 0, VITA_PROBE_GLOW | VITA_PROBE_BLUR,
                                  0, VITA_PROBE_RAW, 0, VITA_PROBE_RAW | VITA_PROBE_GLOW | VITA_PROBE_BLUR };
    static s32 s_Mode = -1;
    if( s_Mode < 0 )
        s_Mode = vita_config_Int( "GpuProbe", 0 );
    return s_Mode ? s_Off[vita_gxm_gpu_log_count() % 10] : 0;
}
#endif

// R8a: one vertex straight into the draw batch (vita_draw_Reserve): the same
// transform, colour and UV rules as draw_Color / draw_UV / draw_Vertex.
static inline void RawPut( vita_draw_vert& v, const vita_draw_span& S,
                           f32 X, f32 Y, f32 Z, f32 U, f32 V, const xcolor& C )
{
    const f32* M = S.pM;
    v.X = X*M[0] + Y*M[4] + Z*M[8]  + M[12];
    v.Y = X*M[1] + Y*M[5] + Z*M[9]  + M[13];
    v.Z = X*M[2] + Y*M[6] + Z*M[10] + M[14];
    v.W = X*M[3] + Y*M[7] + Z*M[11] + M[15];
    v.R = S.bSat ? (u8)(C.R >> 1) : C.R;
    v.G = S.bSat ? (u8)(C.G >> 1) : C.G;
    v.B = S.bSat ? (u8)(C.B >> 1) : C.B;
    v.A = C.A;
    v.U = U * S.UScale;
    v.V = V * S.VScale;
}

//------------------------------------------------------------------------------
//  RawJobs: the vertices are built by a job on the render thread. The job gets the
//  source data (copied where the next frame's logic may change it) and the state.
//------------------------------------------------------------------------------

xbool g_bVitaRawStatic = FALSE;         // the strips drawn now never change (static decals): not copied

// Copies for this frame's jobs. One buffer is enough: the game thread waits for a frame's
// jobs before it records the next frame. NULL when full: the batch is built at once.
static const void* RawCopy( const void* pData, s32 Bytes )
{
    static byte s_Buf[256 * 1024] __attribute__((aligned( 16 )));
    static u32  s_Frame;
    static s32  s_Used;
    const u32 Frame = vita_gxm_frame_number();
    if( s_Frame != Frame )
    {
        s_Frame = Frame;
        s_Used  = 0;
    }
    Bytes = ALIGN_16( Bytes );
    if( s_Used + Bytes > (s32)sizeof(s_Buf) )
        return NULL;
    byte* p = s_Buf + s_Used;
    s_Used += Bytes;
    x_memcpy( p, pData, Bytes );
    return p;
}

// Which clip planes a vertex is outside of. A batch with all vertices outside one plane is not drawn.
static inline u32 RawOutside( const vita_draw_vert& v )
{
    return (v.X < -v.W ? 1u : 0u) | (v.X > v.W ? 2u : 0u) | (v.Y < -v.W ? 4u : 0u) | (v.Y > v.W ? 8u : 0u)
         | (v.Z < 0.0f ? 16u : 0u) | (v.Z > v.W ? 32u : 0u);
}

// Area on the screen (1 = all of it) of a triangle or a sprite, about: what sticks out over an edge
// counts by its bounding box. Nothing for what crosses the camera plane or is behind it.
static f32 RawCover( const vita_draw_vert* v, s32 n )
{
    f32 x[4], y[4], x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
    for( s32 i = 0; i < n; i++ )
    {
        if( v[i].W < 1.0f || v[i].Z < 0.0f )
            return 0.0f;
        const f32 r = 1.0f / v[i].W;
        x[i] = v[i].X * r;
        y[i] = v[i].Y * r;
        x0 = MIN( x0, x[i] ); x1 = MAX( x1, x[i] );
        y0 = MIN( y0, y[i] ); y1 = MAX( y1, y[i] );
    }
    const f32 cw = MIN( x1, 1.0f ) - MAX( x0, -1.0f ), ch = MIN( y1, 1.0f ) - MAX( y0, -1.0f );
    const f32 Box = (x1 - x0) * (y1 - y0);
    if( cw <= 0.0f || ch <= 0.0f || Box <= 0.0f )
        return 0.0f;
    f32 A = (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]);
    if( A < 0.0f ) A = -A;
    if( n == 3 )   A *= 0.5f;
    return A * (cw * ch / Box) * 0.25f;     // the screen is 2 x 2
}

static inline void RawSpan( const vita_draw_deferred& D, vita_draw_span& S )
{
    S.pVerts = D.pVerts;
    S.pM     = D.M;
    S.UScale = D.UScale;
    S.VScale = D.VScale;
    S.bSat   = D.bSat;
}

struct raw_strip_job
{
    vita_draw_deferred  D;
    s32                 nVerts;
    const vector4*      pPos;
    const s16*          pUV;
    const u32*          pColor;
    xbool               bWhite;         // intensity decals
};

// Every strip vertex once, and three indices per triangle that is not skipped.
static void RawStripJob( const void* pData )
{
    const raw_strip_job& J = *(const raw_strip_job*)pData;
    const xcolor White( 255, 255, 255, 255 );
    vita_draw_span S;
    RawSpan( J.D, S );
    u32 Outside = ~0u, nIndex = 0;
    u16* pIndex = J.D.pIndex;
#if !defined(X_RETAIL)
    vita_draw_vert Tri[3];
    f32 Cover = 0.0f;
    memset( Tri, 0, sizeof(Tri) );
#endif
    for( s32 i = 0; i < J.nVerts; i++ )
    {
        vita_draw_vert v;
        RawPut( v, S, J.pPos[i].GetX(), J.pPos[i].GetY(), J.pPos[i].GetZ(),
                J.pUV[i*2] * s_RawItoF, J.pUV[i*2+1] * s_RawItoF, J.bWhite ? White : RawStripColor( J.pColor[i] ) );
        Outside &= RawOutside( v );
        J.D.pVerts[i] = v;              // uncached memory: written in one go, never read
#if !defined(X_RETAIL)
        Tri[i % 3] = v;
        if( i >= 2 && !(J.pPos[i].GetIW() & RAW_SKIP_FLAG) )
            Cover += RawCover( Tri, 3 );
#endif
        if( i >= 2 && !(J.pPos[i].GetIW() & RAW_SKIP_FLAG) )
        {
            pIndex[nIndex]     = (u16)(i - 2);
            pIndex[nIndex + 1] = (u16)(i - 1);
            pIndex[nIndex + 2] = (u16)i;
            nIndex += 3;
        }
    }
    s_RawJobTris = s_RawJobTris + nIndex / 3;
#if !defined(X_RETAIL)
    vita_gxm_cover( VITA_COVER_DECAL, (u32)(Cover * 1000.0f + 0.5f), 0 );
#endif
    if( nIndex && !Outside )
        vita_draw_RunDeferred( J.D, nIndex );
}

// After draw_Begin. FALSE: not taken, build it here.
static xbool RawPushStrips( s32 nVerts, const vector4* pPos, const s16* pUV, const u32* pColor, xbool bWhite )
{
    raw_strip_job J;
    if( !vita_RawJobsOn() )
        return FALSE;
    if( !g_bVitaRawStatic && vita_queue_overlaps() )
    {
        pPos   = (const vector4*)RawCopy( pPos,   nVerts * (s32)sizeof(vector4) );
        pUV    = (const s16*)    RawCopy( pUV,    nVerts * 2 * (s32)sizeof(s16) );
        pColor = (const u32*)    RawCopy( pColor, nVerts * (s32)sizeof(u32) );
        if( !pPos || !pUV || !pColor )
            return FALSE;
    }
    if( !vita_draw_Defer( nVerts, (nVerts - 2) * 3, J.D ) )
        return FALSE;
    J.nVerts = nVerts;
    J.pPos   = pPos;
    J.pUV    = pUV;
    J.pColor = pColor;
    J.bWhite = bWhite;
    vita_queue_push( RawStripJob, &J, sizeof(J) );
    return TRUE;
}

struct raw_sprite_job
{
    vita_draw_deferred  D;
    matrix4             S2V;            // sprites: source to view
    s32                 nSprites;
    f32                 UniScale;
    const vector4*      pPositions;
    const vector2*      pRotScales;
    const u32*          pColors;
    xbool               bSkipFaint;
    xbool               bLow;           // may go to the low resolution layer
    s32                 Blend;
#if !defined(X_RETAIL)
    s32                 iTex;           // s_RawTex
#endif
};

// SkipFaint (config.ini; 1 = default, 0 = as before, 2 = A/B, two timing reports each, so that it
// can run together with PainReuse = 2): sprites with alpha under 4 of 255 are not drawn. Smoke that
// has faded out still covers a lot of the screen, and every pixel of it costs GPU time.
#define RAW_FAINT_ALPHA 4
static xbool RawSkipFaint( void )
{
    static s32 s_Mode = -1, s_Was = -1;
    if( s_Mode < 0 )
    {
        s_Mode = vita_config_Int( "SkipFaint", 1 );
        vita_log( VB_INFO, "raw mode: SkipFaint = %d (1 no sprites with alpha under %d, 0 all, 2 A/B, two timing reports each)",
                  (int)s_Mode, RAW_FAINT_ALPHA );
    }
    if( s_Mode != 2 )
        return s_Mode != 0;
    const s32 bOn = ((vita_gxm_gpu_log_count() >> 1) & 1) ? 1 : 0;
    if( s_Was != bOn )
        vita_log( VB_INFO, "SkipFaint A/B: %s from frame %u", bOn ? "ON" : "OFF", vita_gxm_frame_number() );
    s_Was = bOn;
    return bOn;
}

// SpriteLowRes (config.ini; 1 = default, 0 = as before, 2 = A/B per timing report): while big smoke and
// fire sprites cover the screen many times, they are drawn into a half size layer that goes over the
// frame once (vita_gxm_lowres_begin): a quarter of the pixels. The layer has a fixed cost, so it is used
// only above SpriteLowMin screens (default 10) of such sprites in the last frame, until under 3/4 of that.
// The layer is drawn when raw mode ends, so its sprites come after all others of that pass.
// Subtractive and glow sprites, decals, velocity sprites and small sprites stay on the screen.
// Measured (dr_cray, 2026-12-25), depth buffer in video memory: 0.8 ms less at 8 to 12 screens, 1.1 ms at 12 to 16.
// SpriteLowRes 3 = test: 16 frames without the layer, 16 with it.
#define RAW_LOW_BATCHES 96
#define RAW_LOW_SPRITE  (1.0f / 32.0f)      // of the screen: a batch's mean sprite from which it counts as big
struct raw_low { vita_draw_deferred D; u32 nIndices; };
static raw_low  s_RawLow[RAW_LOW_BATCHES];  // this frame's batches for the layer. All below: jobs only
static s32      s_nRawLow;
static u32      s_RawLowFrame;
static f32      s_RawLowArea;               // big sprites' area so far in s_RawLowFrame, layer or not
static xbool    s_bRawLowHeavy;
static u32      s_RawLowDone;               // last frame with a layer: one per frame
static f32      s_RawLowMin = 10.0f;
static s32      s_RawLowMode = -1;          // game thread
static xbool    s_bRawLowUsed;              // game thread: a batch of this raw mode may be in s_RawLow

static xbool RawLowOn( void )
{
    static s32 s_Was = -1;
    if( s_RawLowMode < 0 )
    {
        s_RawLowMode = vita_config_Int( "SpriteLowRes", 1 );
        s_RawLowMin  = (f32)vita_config_Int( "SpriteLowMin", 10 );
        vita_log( VB_INFO, "raw mode: SpriteLowRes = %d (1 big sprites at half resolution above SpriteLowMin = %d screens, 0 full, 2 A/B "
                  "per timing report, 3 test: 16 frames each)", (int)s_RawLowMode, (int)s_RawLowMin );
    }
    const s32 bOn = s_RawLowMode == 2 ? (s32)(vita_gxm_gpu_log_count() & 1) : (s_RawLowMode != 0);
    if( s_Was != bOn )
        vita_log( VB_INFO, "SpriteLowRes: %s from frame %u", bOn ? "ON" : "OFF", vita_gxm_frame_number() );
    s_Was = bOn;
    return bOn;
}

// In the sprites' job. TRUE: the batch is kept for the layer.
static xbool RawLowTake( const vita_draw_deferred& D, u32 nQuads, f32 Area )
{
    const u32 Frame = vita_gxm_frame_number();
    if( Frame != s_RawLowFrame )
    {
        const f32 Last = (Frame == s_RawLowFrame + 1) ? s_RawLowArea : 0.0f;
        s_bRawLowHeavy = Last > (s_bRawLowHeavy ? s_RawLowMin * 0.75f : s_RawLowMin);
        s_RawLowFrame  = Frame;
        s_RawLowArea   = 0.0f;
        s_nRawLow      = 0;
    }
    if( Area < (f32)nQuads * RAW_LOW_SPRITE )
        return FALSE;
    s_RawLowArea += Area;
    if( s_RawLowMode == 3 && !(Frame & 16) )
        return FALSE;                       // test: 16 frames without the layer, 16 with it
    if( s_bRawLowHeavy || s_RawLowArea > s_RawLowMin )
        vita_gxm_keep_depth_request();      // the layer needs the frame's depth: stored from the next frame on
    if( !s_bRawLowHeavy || s_RawLowDone == Frame || !vita_gxm_keep_depth_active() || s_nRawLow == RAW_LOW_BATCHES )
        return FALSE;
    static xbool s_bInit;
    if( !s_bInit )
    {
        s_bInit = TRUE;
        void* hMem = NULL;
        vita_gxm_lowres_init( vita_gpumem_Alloc( VITA_LOWRES_W * VITA_LOWRES_H * 4, &hMem ) );
    }
    if( !vita_gxm_lowres_ready() || !vita_draw_LowReady() )
        return FALSE;
    s_RawLow[s_nRawLow].D        = D;
    s_RawLow[s_nRawLow].nIndices = nQuads * 6;
    s_nRawLow++;
    return TRUE;
}

// Raw mode ends: the layer.
static void RawLowJob( const void* )
{
    const s32 n = s_nRawLow;
    s_nRawLow = 0;
    if( !n || s_RawLowFrame != vita_gxm_frame_number() )
        return;
    const xbool bLayer = vita_gxm_lowres_begin();
    for( s32 i = 0; i < n; i++ )
    {
        if( bLayer ) vita_draw_RunLow     ( s_RawLow[i].D, s_RawLow[i].nIndices );
        else         vita_draw_RunDeferred( s_RawLow[i].D, s_RawLow[i].nIndices );
    }
    if( bLayer )
    {
        vita_gxm_lowres_end();
        s_RawLowDone = s_RawLowFrame;
    }
#if !defined(X_RETAIL)
    static u32 s_LogFrame, s_nFrames, s_nBatches;
    static f32 s_Area;
    s_nFrames  += bLayer ? 1 : 0;
    s_nBatches += n;
    s_Area     += s_RawLowArea;
    if( s_RawLowFrame - s_LogFrame >= 300 )
    {
        vita_log( VB_GPU, "low resolution sprites: %u of the last %u frames, %u batches, big sprites %.1f screens per such frame",
                  s_nFrames, s_RawLowFrame - s_LogFrame, s_nBatches, s_nFrames ? s_Area / (f32)s_nFrames : 0.0f );
        s_LogFrame = s_RawLowFrame;
        s_nFrames  = s_nBatches = 0;
        s_Area     = 0.0f;
    }
#endif
}

// As platform_Render3dSprites below, one sprite at a time.
static void RawSpriteJob( const void* pData )
{
    const raw_sprite_job& J = *(const raw_sprite_job*)pData;
    vita_draw_span Span;
    RawSpan( J.D, Span );
    u32 Outside = ~0u;
    vita_draw_vert* pOut = J.D.pVerts;
    f32 LowArea = 0.0f;
#if !defined(X_RETAIL)
    f32 Cover = 0.0f, Faint = 0.0f, Big = 0.0f;
#endif
    for( s32 i = 0; i < J.nSprites; i++ )
    {
        if( (J.pPositions[i].GetIW() & RAW_SKIP_FLAG) == RAW_SKIP_FLAG )
            continue;
        const vector3 Center = J.S2V * vector3( J.pPositions[i].GetX(), J.pPositions[i].GetY(), J.pPositions[i].GetZ() );
        f32 Sine, Cosine;
        x_sincos( -J.pRotScales[i].X, Sine, Cosine );
        const f32 S = J.pRotScales[i].Y * J.UniScale;
        const f32 v0x = (Cosine - Sine) * S, v0y = (Sine + Cosine) * S;
        const f32 v1x = (Cosine + Sine) * S, v1y = (Sine - Cosine) * S;
        const f32 cx = Center.GetX(), cy = Center.GetY(), cz = Center.GetZ();
        const xcolor C = RawSpriteColor( J.pColors[i] );
        const xbool bSkip = J.bSkipFaint && C.A < RAW_FAINT_ALPHA;
#if defined(X_RETAIL)
        if( bSkip )
            continue;
#endif
        vita_draw_vert v[4];
        RawPut( v[0], Span, cx + v0x, cy + v0y, cz, 0.0f, 0.0f, C );
        RawPut( v[1], Span, cx - v1x, cy - v1y, cz, 1.0f, 0.0f, C );
        RawPut( v[2], Span, cx - v0x, cy - v0y, cz, 1.0f, 1.0f, C );
        RawPut( v[3], Span, cx + v1x, cy + v1y, cz, 0.0f, 1.0f, C );
#if !defined(X_RETAIL)
        const f32 A = RawCover( v, 4 );
        if( C.A < RAW_FAINT_ALPHA )
            Faint += A;
        if( bSkip )
            continue;
        Cover += A;
        if( A > 0.125f )
            Big += A;
#endif
        if( J.bLow )
            LowArea += RawCover( v, 4 );
        for( s32 k = 0; k < 4; k++ )
        {
            Outside &= RawOutside( v[k] );
            pOut[k]  = v[k];
        }
        pOut += 4;
    }
    const u32 nQuads = (u32)(pOut - J.D.pVerts) / 4;
#if !defined(X_RETAIL)
    vita_gxm_cover( J.Blend == render::BLEND_MODE_ADDITIVE ? VITA_COVER_ADD : J.Blend == render::BLEND_MODE_SUBTRACTIVE ? VITA_COVER_SUB
                    : VITA_COVER_NORMAL, (u32)(Cover * 1000.0f + 0.5f), nQuads );
    s_RawTexArea[0][J.iTex] = s_RawTexArea[0][J.iTex] + (u32)(Cover * 1000.0f + 0.5f);
    vita_gxm_cover( VITA_COVER_FAINT, (u32)(Faint * 1000.0f + 0.5f), 0 );
    vita_gxm_cover( VITA_COVER_BIG,   (u32)(Big   * 1000.0f + 0.5f), 0 );
#endif
    if( nQuads && !Outside && !(J.bLow && RawLowTake( J.D, nQuads, LowArea )) )
        vita_draw_RunDeferred( J.D, nQuads * 6 );
}

// After draw_Begin. The callers' arrays may be reused at once: always copied.
static xbool RawPushSprites( s32 nSprites, f32 UniScale, const matrix4& S2V, const vector4* pPositions,
                             const vector2* pRotScales, const u32* pColors )
{
    raw_sprite_job J;
    if( !vita_RawJobsOn() || !vita_queue_recording() )
        return FALSE;
    J.pPositions = (const vector4*)RawCopy( pPositions, nSprites * (s32)sizeof(vector4) );
    J.pRotScales = (const vector2*)RawCopy( pRotScales, nSprites * (s32)sizeof(vector2) );
    J.pColors    = (const u32*)    RawCopy( pColors,    nSprites * (s32)sizeof(u32) );
    if( !J.pPositions || !J.pRotScales || !J.pColors || !vita_draw_Defer( nSprites * 4, 0, J.D ) )
        return FALSE;
    J.S2V       = S2V;
    J.nSprites  = nSprites;
    J.UniScale  = UniScale;
    J.Blend     = s_RawBlend;
    J.bSkipFaint = RawSkipFaint();
    J.bLow      = !s_bRawGlow && (s_RawBlend == render::BLEND_MODE_NORMAL || s_RawBlend == render::BLEND_MODE_ADDITIVE) && RawLowOn();
    s_bRawLowUsed |= J.bLow;
#if !defined(X_RETAIL)
    J.iTex       = s_iRawTex;
#endif
    vita_queue_push( RawSpriteJob, &J, sizeof(J) );
    return TRUE;
}

void platform_StartRawDataMode( void )
{
    RawStats();
    static s32 s_Mode = -1;
    if( s_Mode < 0 )
    {
        s_Mode = vita_config_Int( "RawMode", 1 );
        vita_log( VB_INFO, "raw mode: RawMode = %d (1 draw, 0 off, 2 A/B every 600 frames)", (int)s_Mode );
    }
    xbool bOff = (s_Mode == 0) || (s_Mode == 2 && ((vita_gxm_frame_number() / 600) & 1) == 0);
#if !defined(X_RETAIL)
    static u32 s_ProbeWas;
    const u32 Probe = vita_GpuProbe();
    if( Probe != s_ProbeWas )
        vita_log( VB_INFO, "GpuProbe: from frame %u off: %s%s%s%s%s", vita_gxm_frame_number(), Probe ? "" : "nothing",
                  (Probe & VITA_PROBE_BEAMS) ? "beams " : "", (Probe & VITA_PROBE_RAW) ? "sprites+decals " : "",
                  (Probe & VITA_PROBE_GLOW) ? "glow " : "", (Probe & VITA_PROBE_BLUR) ? "blur " : "" );
    s_ProbeWas = Probe;
    if( Probe & VITA_PROBE_RAW )
        bOff = TRUE;
#endif
    if( s_Mode == 2 && bOff != s_bRawOff )
        vita_log( VB_INFO, "raw mode A/B: draws %s from frame %u", bOff ? "OFF" : "ON", vita_gxm_frame_number() );
    s_bRawOff = bOff;
}

void platform_EndRawDataMode( void )
{
    if( !s_bRawLowUsed )
        return;
    s_bRawLowUsed = FALSE;
    vita_queue_push( RawLowJob, &s_bRawLowUsed, sizeof(s_bRawLowUsed) );
}

void platform_RenderRawStrips( s32 nVerts, const matrix4& L2W, const vector4* pPos, const s16* pUV, const u32* pColor )
{
    if( !s_pRawBitmap || nVerts < 3 || s_bRawOff )
        return;
    const xbool bIntensity = (s_RawBlend == render::BLEND_MODE_INTENSITY);
    u32 Flags = RawDrawFlags() | DRAW_NO_ZWRITE;
    switch( s_RawBlend )
    {
        case render::BLEND_MODE_ADDITIVE:    Flags |= DRAW_BLEND_ADD;  break;
        case render::BLEND_MODE_SUBTRACTIVE: Flags |= DRAW_BLEND_SUB;  break;
        case render::BLEND_MODE_NORMAL:      Flags |= DRAW_USE_ALPHA;  break;
        case render::BLEND_MODE_INTENSITY:   Flags &= ~(DRAW_USE_ALPHA | DRAW_BLEND_ADD | DRAW_BLEND_SUB); break;
    }
    // Raw strips always take rgba = tex * vertex on the Xbox (it resets bRgbaByTex0 per blend).
    vita_draw_SetNextRawState( bIntensity );
    draw_SetL2W( L2W );
    draw_SetTexture( *s_pRawBitmap );
    draw_Begin( DRAW_TRIANGLES, Flags );
    if( RawPushStrips( nVerts, pPos, pUV, pColor, bIntensity ) )
    {
        draw_End();
        draw_ClearL2W();
        return;
    }
    const xcolor White( 255, 255, 255, 255 );
    struct uv { s16 U, V; };
    const uv* pUv = (const uv*)pUV;
    u32 nTris = 0;
    s32 i = 2;                          // the Xbox starts at 0 and relies on the skip flag; same triangles
    while( i < nVerts )
    {
        vita_draw_span S;
        const s32 Cap = vita_draw_Reserve( (nVerts - i) * 3, 3, S ) / 3;
        if( !Cap )
            break;
        vita_draw_vert* p = S.pVerts;
        s32 Used = 0;
        for( ; i < nVerts && Used < Cap; i++ )
        {
            if( pPos[i].GetIW() & RAW_SKIP_FLAG )
                continue;
            for( s32 k = 2; k >= 0; k-- )
            {
                const s32 j = i - k;
                RawPut( *p++, S, pPos[j].GetX(), pPos[j].GetY(), pPos[j].GetZ(),
                        pUv[j].U * s_RawItoF, pUv[j].V * s_RawItoF,
                        bIntensity ? White : RawStripColor( pColor[j] ) );
            }
            Used++;
        }
        vita_draw_Unreserve( (Cap - Used) * 3 );
        nTris += (u32)Used;
    }
    draw_End();
    draw_ClearL2W();
    s_RawStats[0] += nTris;
}

// Sprites: corners in view space, drawn with L2W = V2W (the Xbox sets D3DTS_WORLD = V2W).
void platform_Render3dSprites( s32 nSprites, f32 UniScale, const matrix4* pL2W, const vector4* pPositions, const vector2* pRotScales, const u32* pColors )
{
    if( !s_pRawBitmap || nSprites <= 0 || s_bRawOff )
        return;
    const view*    pView = eng_GetView();
    const matrix4& W2V   = pView->GetW2V();
    matrix4 S2V = pL2W ? (W2V * (*pL2W)) : W2V;

    vita_draw_SetNextRawState( FALSE );
    draw_SetL2W( pView->GetV2W() );
    draw_SetTexture( *s_pRawBitmap );
    draw_Begin( DRAW_QUADS, RawDrawFlags() | DRAW_CULL_NONE );
    if( RawPushSprites( nSprites, UniScale, S2V, pPositions, pRotScales, pColors ) )
    {
        draw_End();
        draw_ClearL2W();
        s_RawStats[1] += nSprites;      // inactive ones included
        return;
    }
    const xbool bSkipFaint = RawSkipFaint();
    u32 nDrawn = 0;
    s32 i = 0;
    while( i < nSprites )
    {
        vita_draw_span Span;
        const s32 Cap = vita_draw_Reserve( (nSprites - i) * 4, 4, Span ) / 4;
        if( !Cap )
            break;
        vita_draw_vert* p = Span.pVerts;
        s32 Used = 0;
        for( ; i < nSprites && Used < Cap; i++ )
        {
            if( (pPositions[i].GetIW() & RAW_SKIP_FLAG) == RAW_SKIP_FLAG )
                continue;
            const xcolor C = RawSpriteColor( pColors[i] );
            if( bSkipFaint && C.A < RAW_FAINT_ALPHA )
                continue;
            const vector3 Center = S2V * vector3( pPositions[i].GetX(), pPositions[i].GetY(), pPositions[i].GetZ() );
            f32 Sine, Cosine;
            x_sincos( -pRotScales[i].X, Sine, Cosine );
            const f32 S = pRotScales[i].Y * UniScale;
            const f32 v0x = (Cosine - Sine) * S, v0y = (Sine + Cosine) * S;
            const f32 v1x = (Cosine + Sine) * S, v1y = (Sine - Cosine) * S;
            const f32 cx = Center.GetX(), cy = Center.GetY(), cz = Center.GetZ();
            // Xbox corners: 0 = v0 (0,0), 3 = -v1 (1,0), 2 = -v0 (1,1), 1 = v1 (0,1); quad 0,3,2,1.
            RawPut( p[0], Span, cx + v0x, cy + v0y, cz, 0.0f, 0.0f, C );
            RawPut( p[1], Span, cx - v1x, cy - v1y, cz, 1.0f, 0.0f, C );
            RawPut( p[2], Span, cx - v0x, cy - v0y, cz, 1.0f, 1.0f, C );
            RawPut( p[3], Span, cx + v1x, cy + v1y, cz, 0.0f, 1.0f, C );
            p += 4;
            Used++;
        }
        vita_draw_Unreserve( (Cap - Used) * 4 );
        nDrawn += (u32)Used;
    }
    draw_End();
    draw_ClearL2W();
    s_RawStats[1] += nDrawn;
}

void platform_RenderVelocitySprites( s32 nSprites, f32 UniScale, const matrix4* pL2W, const matrix4* pVelMatrix, const vector4* pPositions, const vector4* pVelocities, const u32* pColors )
{
    if( !s_pRawBitmap || nSprites <= 0 || s_bRawOff )
        return;
    matrix4 L2W;
    if( pL2W ) L2W = *pL2W; else L2W.Identity();
    matrix4 L2WNoTranslate = L2W;
    L2WNoTranslate.ClearTranslation();
    const matrix4 VL2W = L2WNoTranslate * (*pVelMatrix);
    const vector3 ViewDir = eng_GetView()->GetViewZ();
    const xbool bSkipFaint = RawSkipFaint();
#if !defined(X_RETAIL)
    f32 Cover = 0.0f;
#endif

    vita_draw_SetNextRawState( FALSE );
    draw_ClearL2W();
    draw_SetTexture( *s_pRawBitmap );
    draw_Begin( DRAW_QUADS, RawDrawFlags() | DRAW_CULL_NONE );
    u32 nDrawn = 0;
    s32 i = 0;
    while( i < nSprites )
    {
        vita_draw_span Span;
        const s32 Cap = vita_draw_Reserve( (nSprites - i) * 4, 4, Span ) / 4;
        if( !Cap )
            break;
        vita_draw_vert* p = Span.pVerts;
        s32 Used = 0;
        for( ; i < nSprites && Used < Cap; i++ )
        {
            if( (pPositions[i].GetIW() & RAW_SKIP_FLAG) == RAW_SKIP_FLAG )
                continue;
            const xcolor C = RawSpriteColor( pColors[i] );
            if( bSkipFaint && C.A < RAW_FAINT_ALPHA )
                continue;
            const vector3 P = L2W * vector3( pPositions[i].GetX(), pPositions[i].GetY(), pPositions[i].GetZ() );
            vector3 Right = VL2W * vector3( pVelocities[i].GetX(), pVelocities[i].GetY(), pVelocities[i].GetZ() );
            Right.Normalize();
            vector3 Up = ViewDir.Cross( Right );
            const f32 W = pVelocities[i].GetW() * UniScale;
            Right *= W;
            Up    *= W;
            const vector3 Fore = P + Right, Aft = P - Right;
            const vector3 A0 = Aft - Up, F0 = Fore - Up, F1 = Fore + Up, A1 = Aft + Up;
            // Xbox: V0 = Fore-Up (1,0), V1 = Aft-Up (0,0), V2 = Aft+Up (0,1), V3 = Fore+Up (1,1); quad 1,0,3,2.
            RawPut( p[0], Span, A0.GetX(), A0.GetY(), A0.GetZ(), 0.0f, 0.0f, C );
            RawPut( p[1], Span, F0.GetX(), F0.GetY(), F0.GetZ(), 1.0f, 0.0f, C );
            RawPut( p[2], Span, F1.GetX(), F1.GetY(), F1.GetZ(), 1.0f, 1.0f, C );
            RawPut( p[3], Span, A1.GetX(), A1.GetY(), A1.GetZ(), 0.0f, 1.0f, C );
#if !defined(X_RETAIL)
            Cover += RawCover( p, 4 );
#endif
            p += 4;
            Used++;
        }
        vita_draw_Unreserve( (Cap - Used) * 4 );
        nDrawn += (u32)Used;
    }
    draw_End();
#if !defined(X_RETAIL)
    s_RawTexArea[1][s_iRawTex] = s_RawTexArea[1][s_iRawTex] + (u32)(Cover * 1000.0f + 0.5f);
#endif
    s_RawStats[2] += nDrawn;
}

// Not ported (R8b): nothing in the game calls render::RenderHeatHazeSprites (Xbox too).
void platform_RenderHeatHazeSprites( s32 nSprites, f32 UniScale, const matrix4* pL2W, const vector4* pPositions, const vector2* pRotScales, const u32* pColors )
{
    VITA_RENDER_STUB( "platform_RenderHeatHazeSprites" ); (void)nSprites; (void)UniScale; (void)pL2W; (void)pPositions; (void)pRotScales; (void)pColors;
}

void platform_SetDiffuseMaterial( const xbitmap& Bitmap, s32 BlendMode, xbool ZTestEnabled )
{
    s_pRawBitmap   = &Bitmap;
    s_RawBlend     = BlendMode;
    {   // option B: what the effects sample, once per bitmap (first 96)
        static const xbitmap* s_Seen[96];
        static s32 s_nSeen;
        s32 k = 0;
        while( k < s_nSeen && s_Seen[k] != &Bitmap ) k++;
        if( k == s_nSeen && s_nSeen < 96 )
        {
            s_Seen[s_nSeen++] = &Bitmap;
            vram_Activate( Bitmap );
            s32 W = 0, H = 0;
            const SceGxmTexture* pT = vita_vram_GetTexture( vita_vram_GetActive(), &W, &H );
            vita_log( VB_INFO, "raw mode: texture %d: %dx%d, xbitmap format %d, %d mip(s), %d bpp, GXM format 0x%08X, blend %d",
                      (int)s_nSeen, (int)W, (int)H, (int)Bitmap.GetFormat(), (int)Bitmap.GetNMips() + 1,
                      (int)Bitmap.GetBPP(), pT ? (unsigned)sceGxmTextureGetFormat( pT ) : 0u, (int)BlendMode );
#if !defined(X_RETAIL)
            raw_tex& R  = s_RawTex[k + 1];
            R.W         = W;
            R.H         = H;
            R.Blend     = BlendMode;
            R.SeenFrame = vita_gxm_frame_number();
            R.Cut       = -1.0f;
#endif
        }
#if !defined(X_RETAIL)
        s_iRawTex = k < s_nSeen ? k + 1 : 0;
        if( s_iRawTex && s_RawTex[s_iRawTex].Cut < 0.0f && vita_gxm_frame_number() - s_RawTex[s_iRawTex].SeenFrame > 10 )
            RawTexMeasure( s_RawTex[s_iRawTex], Bitmap );
#endif
    }
    s_bRawGlow     = FALSE;
    s_RawFlags     = DRAW_TEXTURED | DRAW_NO_ZWRITE | DRAW_UV_CLAMP | DRAW_CULL_NONE | DRAW_USE_ALPHA;
    if( !ZTestEnabled )
        s_RawFlags |= DRAW_NO_ZBUFFER;
    switch( BlendMode )
    {
        case render::BLEND_MODE_ADDITIVE:
            s_RawFlags |= DRAW_BLEND_ADD;
            break;
        case render::BLEND_MODE_SUBTRACTIVE:
            s_RawFlags |= DRAW_BLEND_SUB;
            break;
        default:
            break;
    }
    draw_EnableBilinear();              // Xbox: stage 0 linear min/mag
}

void platform_SetGlowMaterial( const xbitmap& Bitmap, s32 BlendMode, xbool ZTestEnabled )
{
    platform_SetDiffuseMaterial( Bitmap, BlendMode, ZTestEnabled );
    s_bRawGlow     = TRUE;
    s_RawStats[4]++;
    s_RawGlowFrame = vita_gxm_frame_number();
}

// TARGET_VITA: the Xbox looks a cube map up per pixel (bDiffusePerPixelEnv), but
// raw strips carry no normals; drawn as diffuse and counted (env-mapped decals).
void platform_SetEnvMapMaterial( const xbitmap& Bitmap, s32 BlendMode, xbool ZTestEnabled )
{
    platform_SetDiffuseMaterial( Bitmap, BlendMode, ZTestEnabled );
    s_RawStats[3]++;
}

// Not ported (R8b): nothing in the game calls render::SetDistortionMaterial (Xbox too).
void platform_SetDistortionMaterial( s32 BlendMode, xbool ZTestEnabled )
{
    VITA_RENDER_STUB( "platform_SetDistortionMaterial" ); (void)BlendMode; (void)ZTestEnabled;
}


















void platform_CreateEnvTexture( void )
{
    // Empty on the Xbox too.
}

// platform_BeginDistortion / platform_EndDistortion: vita_pipeline.inl (R8b).

// R6c texture projection (flashlight, level projectors): xbox_platform.inl
// 731-775 and pipeline_mgr::SetProjectiveTexture/SetProjMatrix. Read by
// AddFlashlight in vita_pipeline.inl.
static s32     s_ProjMap;               // VRAM id of the projected texture (0 = none)
static matrix4 s_ProjMatrix;            // world -> projector texture space (VS c-36..-33)
static vector4 s_ProjPos;               // projector position, w = 0.5 (VS c-32)

void platform_SetProjectedTexture( texture::handle Texture )
{
    texture* pTexture = Texture.GetPointer();
    s_ProjMap = pTexture ? vram_GetSurface( pTexture->m_Bitmap ) : 0;
}

static void CalculateProjMatrix( matrix4& Matrix, view& View, const texture_projection& Projection )
{
    f32 ZNear = 1.0f;
    f32 ZFar  = Projection.Length;

    const xbitmap& Bitmap = Projection.Texture.GetPointer()->m_Bitmap;

    View.SetXFOV( Projection.FOV );
    View.SetZLimits( ZNear, ZFar );
    View.SetViewport( 0, 0, Bitmap.GetWidth(), Bitmap.GetHeight() );
    View.SetV2W( Projection.L2W );

    Matrix  = View.GetV2C();
    Matrix(2,2)  = -1.0f /       (ZFar-ZNear);
    Matrix(3,2)  =  1.0f + ZNear/(ZFar-ZNear);
    Matrix *= View.GetW2V();

    Matrix.Scale    ( vector3( 0.5f, -0.5f, 1.0f ) );
    Matrix.Translate( vector3( 0.5f,  0.5f, 0.0f ) );
}

void platform_ComputeProjTextureMatrix( matrix4& Matrix, view& View, const texture_projection& Projection )
{
    CalculateProjMatrix( Matrix, View, Projection );
    s_ProjMatrix = Matrix;
    // Xbox AddFlashlight: V2W translation of s_TextureProjectionView (static in Render.cpp)
    const vector3 Pos = View.GetV2W().GetTranslation();
    s_ProjPos.Set( Pos.GetX(), Pos.GetY(), Pos.GetZ(), 0.5f );
}

void platform_SetTextureProjection( const texture_projection& Projection )
{
    (void)Projection;                   // empty on the Xbox too
}

void platform_SetTextureProjectionMatrix( const matrix4& Matrix )
{
    (void)Matrix;                       // empty on the Xbox too
}

void platform_SetProjectedShadowTexture( s32 Index, texture::handle Texture )
{
    VITA_RENDER_STUB( "platform_SetProjectedShadowTexture" ); (void)Index; (void)Texture;
}

void platform_ComputeProjShadowMatrix( matrix4& Matrix, view& View, const texture_projection& Projection )
{
    VITA_RENDER_STUB( "platform_ComputeProjShadowMatrix" ); (void)Matrix; (void)View; (void)Projection;
}

void platform_SetShadowProjectionMatrix( s32 Index, const matrix4& Matrix )
{
    (void)Index; (void)Matrix;          // empty on the Xbox too
}

void platform_ClearShadowProjectorList( void )
{
    // empty on the Xbox too
}

void platform_AddPointShadowProjection( const matrix4& L2W, radian FOV, f32 NearZ, f32 FarZ )
{
    VITA_RENDER_STUB( "platform_AddPointShadowProjection" ); (void)L2W; (void)FOV; (void)NearZ; (void)FarZ;
}

// Dynamic shadows (platform_*Shadow*): vita_pipeline.inl (R8c). The stubs left here are
// empty on the Xbox too.

void platform_BeginShadowCastRigid( geom* pGeom, s32 iSubMesh )
{
    VITA_RENDER_STUB( "platform_BeginShadowCastRigid" ); (void)pGeom; (void)iSubMesh;
}

void platform_RenderShadowCastRigid( render_instance& Inst )
{
    VITA_RENDER_STUB( "platform_RenderShadowCastRigid" ); (void)Inst;
}

void platform_EndShadowCastRigid( void )
{
    VITA_RENDER_STUB( "platform_EndShadowCastRigid" );
}

void platform_BeginShadowReceiveSkin( geom* pGeom, s32 iSubMesh )
{
    VITA_RENDER_STUB( "platform_BeginShadowReceiveSkin" ); (void)pGeom; (void)iSubMesh;
}

void platform_RenderShadowReceiveSkin( render_instance& Inst )
{
    VITA_RENDER_STUB( "platform_RenderShadowReceiveSkin" ); (void)Inst;
}

void platform_EndShadowReceiveSkin( void )
{
    VITA_RENDER_STUB( "platform_EndShadowReceiveSkin" );
}

//==============================================================================
//  Fog (R6a). Port of the Xbox shader_mgr::SetCustomFogPalette (shader_mgr.inl).
//  The zone's 8x8 fog texture is the PS2 fog table: 64 entries indexed by
//  PS2 screen Z, alpha = fog amount (255 = full fog, ParticleEmiter.cpp). As
//  on the Xbox the palette steps one unit a frame toward the texture unless
//  the switch is immediate, its average colour is the fog colour, and a cubic
//  fitted to the alpha (least squares) is evaluated per vertex by VS0018 into
//  oD1.a. The Xbox blends that in its Z-prime pass through destination alpha;
//  the Vita has no such pass, so oD1.rgb also carries the fog colour and the
//  final combiner PS0011 mixes it in the same pass (vita_pipeline.inl).
//==============================================================================

#include "Xbox/LeastSquares.hpp"

static u8       s_FogPalette[4][8*8*4];     // texel bytes B, G, R, A (Xbox order)
static vector4  s_FogConst  [4];            // a + b*z + c*z^2 + d*z^3
static vector4  s_FogColour [4];            // r, g, b, a in 0..1
static xbool    s_bFogOn    [4];            // the palette has any fog
static s32      s_FogIndex = 0;
static f32      s_FogZNear = -1.0f, s_FogZFar = -1.0f;

static xbool vita_FogActive( void ) { return s_bFogOn[s_FogIndex]; }

// The 8x8 fog texture's texels, linear 32-bit (only DXT is swizzled on the
// Vita, vita_vram.cpp), into 256 bytes in the Xbox byte order.
static xbool vita_ReadFogTexture( const texture::handle& Texture, u8* pOut )
{
    texture* pTex = Texture.GetPointer();
    if( pTex == NULL )
        return FALSE;
    s32 W = 0, H = 0;
    const SceGxmTexture* pGxm = vita_vram_GetTexture( pTex->m_Bitmap.GetVRAMID(), &W, &H );
    if( (pGxm == NULL) || (W != 8) || (H != 8) )
        return FALSE;
    const SceGxmTextureFormat F = sceGxmTextureGetFormat( pGxm );
    if( F != SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ARGB )
    {
        static s32 s_nWarn = 0;
        if( s_nWarn++ < 4 )
            vita_log( VB_INFO, "fog: palette texture format 0x%08X is not 32-bit ARGB, no fog", (u32)F );
        return FALSE;
    }
    x_memcpy( pOut, sceGxmTextureGetData( pGxm ), 8*8*4 );
    return TRUE;
}

void platform_SetCustomFogPalette( const texture::handle& Texture, xbool ImmediateSwitch, s32 PaletteIndex )
{
    if( (PaletteIndex < 0) || (PaletteIndex >= 4) )
        return;
    s_FogIndex = PaletteIndex;

    u8 Src[8*8*4];
    const xbool bTex = vita_ReadFogTexture( Texture, Src );
    if( !bTex )
        x_memset( Src, 0, sizeof(Src) );    // no texture: fade to no fog

    // Step toward the texture (or switch now); nothing to refit if unchanged.
    u8*   pDst     = s_FogPalette[PaletteIndex];
    xbool bChanged = FALSE;
    for( s32 i = 0; i < 8*8*4; i++ )
    {
        u8 New = pDst[i];
        if( ImmediateSwitch )           New = Src[i];
        else if( Src[i] > pDst[i] )     New++;
        else if( Src[i] < pDst[i] )     New--;
        if( New != pDst[i] )
        {
            pDst[i]  = New;
            bChanged = TRUE;
        }
    }

    const view* pView = eng_GetView();
    if( pView == NULL )
        return;
    f32 ZNear, ZFar;
    pView->GetZLimits( ZNear, ZFar );
    {
        static char s_Name[4][64];
        const char* pName = Texture.GetName() ? Texture.GetName() : "";
        if( x_strncmp( s_Name[PaletteIndex], pName, 63 ) || (ZFar != s_FogZFar) )
        {
            vita_event( "fog %d: texture '%s'%s, view depth %.0f-%.0f, %s", (int)PaletteIndex, pName, bTex ? "" : " (not loaded: no fog)",
                        ZNear, ZFar, ImmediateSwitch ? "at once" : "fades over" );
            x_strncpy( s_Name[PaletteIndex], pName, 63 );
        }
    }
    if( !bChanged && (ZNear == s_FogZNear) && (ZFar == s_FogZFar) )
        return;
    s_FogZNear = ZNear;
    s_FogZFar  = ZFar;
    if( (ZFar - ZNear) < 0.001f || ZNear < 0.001f )
        return;

    // Average colour (Xbox: integer average of each byte, BGRA -> RGBA).
    u32   Total[4] = { 0, 0, 0, 0 };
    xbool bAnyFog  = FALSE;
    for( s32 i = 0; i < 8*8*4; i += 4 )
    {
        for( s32 j = 0; j < 4; j++ )
            Total[j] += pDst[i + j];
        if( pDst[i + 3] )
            bAnyFog = TRUE;
    }
    s_FogColour[PaletteIndex].Set( f32(Total[2] / 64) / 255.0f, f32(Total[1] / 64) / 255.0f,
                                   f32(Total[0] / 64) / 255.0f, f32(Total[3] / 64) / 255.0f );

    // Fit the alpha against Xbox clip Z, as the Xbox did (512 samples).
    static const f32 PS2ZConst = 0.5f * (f32)((s32)1 << 19);
    const f32 XboxQ = ZFar / (ZFar - ZNear);
    least_squares Fit;
    Fit.Setup( 3 );
    const f32 StepSize = (ZFar - ZNear) / 512.0f;
    for( f32 ViewZ = ZNear; ViewZ <= ZFar; ViewZ += StepSize )
    {
        f32 PS2ScreenZ = (ViewZ * (ZFar + ZNear) / (ZFar - ZNear)) - ((2.0f * ZFar * ZNear) / (ZFar - ZNear));
        PS2ScreenZ = (PS2ScreenZ / ViewZ) * -PS2ZConst + PS2ZConst;
        const f32 XboxScreenZ = (ViewZ * XboxQ) - (ZNear * XboxQ);

        const f32 S = PS2ScreenZ * 16.0f + 0.5f;
        f32 A = 0.0f;
        if( (S >= 0.0f) && (S <= 65535.0f) )
        {
            const u32 ClutIX = ((u32(S) >> 8) & 0xFF) / 4;
            A = f32( pDst[ClutIX * 4 + 3] ) / 255.0f;
        }
        Fit.AddSample( XboxScreenZ, A );
    }
    if( !Fit.Solve() )
    {
        Fit.SetCoeff( 0, f32(pDst[3]) / 255.0f );
        Fit.SetCoeff( 1, 0.0f );
        Fit.SetCoeff( 2, 0.0f );
        Fit.SetCoeff( 3, 0.0f );
    }
    s_FogConst[PaletteIndex].Set( Fit.GetCoeff(0), Fit.GetCoeff(1), Fit.GetCoeff(2), Fit.GetCoeff(3) );

    if( bAnyFog != s_bFogOn[PaletteIndex] || ImmediateSwitch )
    {
        static s32 s_nLog = 0;
        if( s_nLog++ < 16 )
            vita_log( VB_INFO, "fog: palette %d %s, colour %.2f %.2f %.2f, curve %.4f %.6f %.8f %.10f (z %.1f-%.1f)",
                      PaletteIndex, bAnyFog ? "on" : "off",
                      s_FogColour[PaletteIndex].GetX(), s_FogColour[PaletteIndex].GetY(), s_FogColour[PaletteIndex].GetZ(),
                      Fit.GetCoeff(0), Fit.GetCoeff(1), Fit.GetCoeff(2), Fit.GetCoeff(3), ZNear, ZFar );
    }
    s_bFogOn[PaletteIndex] = bAnyFog;
}

// Xbox xbox_GetFogValue (xbox_Post.inl): the same cubic on the CPU, for
// particles and glass. Evaluated at clip W, as VS0018 does (Xbox: clip Z).
xcolor platform_GetFogValue( const vector3& WorldPos, s32 PaletteIndex )
{
    if( (PaletteIndex < 0) || (PaletteIndex >= 4) || !s_bFogOn[PaletteIndex] || (eng_GetView() == NULL) )
        return xcolor( 255, 255, 255, 0 );
    vector4 ScreenPos( WorldPos );
    ScreenPos.GetW() = 1.0f;
    ScreenPos = eng_GetView()->GetW2C() * ScreenPos;
    const f32      Z = ScreenPos.GetW();
    const vector4& C = s_FogConst[PaletteIndex];
    const f32      F = MINMAX( 0.0f, C.GetX() + Z * (C.GetY() + Z * (C.GetZ() + Z * C.GetW())), 1.0f );
    return xcolor( 255, 255, 255, u8(F * 255.0f) );
}

// The colour that amount mixes in (r, g, b in 0..1), for cloth (Cloth.cpp).
void vita_GetFogColour( s32 PaletteIndex, f32* pRGB )
{
    const vector4& C = s_FogColour[ ((PaletteIndex < 0) || (PaletteIndex >= 4)) ? 0 : PaletteIndex ];
    pRGB[0] = C.GetX();  pRGB[1] = C.GetY();  pRGB[2] = C.GetZ();
}

// R8d post effects (Xbox: xbox_Post.inl). As there, the calls between Begin and
// End only record; platform_EndPostEffects (vita_pipeline.inl) draws. MotionBlur,
// MultScreen, RadialBlur, NoiseFilter and ZFogFilter draw nothing on the Xbox
// either (empty functions; its fog is in the materials, R6a).
struct vita_post
{
    xbool   bGlow;
    f32     GlowMotionBlur;
    s32     GlowCutoff;
    xbool   bMip;               // pain blur (offset > 0) or distance blur
    f32     MipOffset;
    xcolor  MipColor;
    xbool   bFade;
    xcolor  FadeColor;
};
static vita_post s_Post;

void platform_InitPostEffects( void ) { }
void platform_KillPostEffects( void ) { }

void platform_BeginPostEffects( void )
{
    s_Post.bGlow = FALSE;
    s_Post.bMip  = FALSE;
    s_Post.bFade = FALSE;
}

// Not ported (R8b): its only caller is commented out (PostEffectMgr.cpp, "rip out screen warp").
void platform_AddScreenWarp( const vector3& WorldPos, f32 Radius, f32 WarpAmount )
{
    VITA_RENDER_STUB( "platform_AddScreenWarp" ); (void)WorldPos; (void)Radius; (void)WarpAmount;
}

void platform_MotionBlur( f32 Intensity )
{
    (void)Intensity;
}

void platform_ApplySelfIllumGlows( f32 MotionBlurIntensity, s32 GlowCutoff )
{
    s_Post.bGlow          = TRUE;
    s_Post.GlowMotionBlur = MotionBlurIntensity;
    s_Post.GlowCutoff     = GlowCutoff;
}

void platform_MultScreen( xcolor MultColor, render::post_screen_blend FinalBlend )
{
    (void)MultColor; (void)FinalBlend;
}

void platform_RadialBlur( f32 Zoom, radian Angle, f32 AlphaSub, f32 AlphaScale )
{
    (void)Zoom; (void)Angle; (void)AlphaSub; (void)AlphaScale;
}

void platform_ZFogFilter( render::post_falloff_fn Fn, xcolor Color, f32 Param1, f32 Param2 )
{
    (void)Fn; (void)Color; (void)Param1; (void)Param2;
}

void platform_ZFogFilter( render::post_falloff_fn Fn, s32 PaletteIndex )
{
    (void)Fn; (void)PaletteIndex;
}

void platform_MipFilter( s32 nFilters, f32 Offset, render::post_falloff_fn Fn, xcolor Color, f32 Param1, f32 Param2, s32 PaletteIndex )
{
    // As on the Xbox: an offset makes the pain blur, none the distance blur, whose depth
    // ramp is fixed (BlendEffects), so the falloff parameters are not used there either
    s_Post.bMip      = TRUE;
    s_Post.MipOffset = Offset;
    s_Post.MipColor  = Color;
    (void)nFilters; (void)Fn; (void)Param1; (void)Param2; (void)PaletteIndex;
}

void platform_MipFilter( s32 nFilters, f32 Offset, render::post_falloff_fn Fn, const texture::handle& Texture, s32 PaletteIndex )
{
    VITA_RENDER_STUB( "platform_MipFilter" ); (void)nFilters; (void)Offset; (void)Fn; (void)Texture; (void)PaletteIndex;
}

void platform_NoiseFilter( xcolor Color )
{
    (void)Color;
}

void* platform_LockRigidDListVertex( render::hgeom_inst hInst, s32 iSubMesh )
{
    VITA_RENDER_STUB( "platform_LockRigidDListVertex" ); (void)hInst; (void)iSubMesh; return NULL;
}

void platform_UnlockRigidDListVertex( render::hgeom_inst hInst, s32 iSubMesh )
{
    VITA_RENDER_STUB( "platform_UnlockRigidDListVertex" ); (void)hInst; (void)iSubMesh;
}

void* platform_LockRigidDListIndex( render::hgeom_inst hInst, s32 iSubMesh, s32& VertexOffset )
{
    VITA_RENDER_STUB( "platform_LockRigidDListIndex" ); (void)hInst; (void)iSubMesh; (void)VertexOffset; return NULL;
}

void platform_UnlockRigidDListIndex( render::hgeom_inst hInst, s32 iSubMesh )
{
    VITA_RENDER_STUB( "platform_UnlockRigidDListIndex" ); (void)hInst; (void)iSubMesh;
}

//==============================================================================
//  R4: the Xbox shader pipeline's rigid path (pipeline_mgr, shader_mgr, and the
//  rigid platform_* functions), ported in vita_pipeline.inl.
//==============================================================================

#include "vita_pipeline.inl"

//==============================================================================
//  Extras the Xbox render path in Render.cpp calls (Xbox: xbox_platform.inl),
//  beyond platform_Render.hpp: Z prime, light map and lit passes.
//==============================================================================

void platform_BeginNormalRender( void )                     { VITA_RENDER_STUB( "platform_BeginNormalRender" ); }
void platform_EndNormalRender( void )                       { VITA_RENDER_STUB( "platform_EndNormalRender" ); }
void platform_BeginZPrime( void )                           { VITA_RENDER_STUB( "platform_BeginZPrime" ); }
void platform_EndZPrime( void )                             { VITA_RENDER_STUB( "platform_EndZPrime" ); }
void platform_BeginLightMap( void )                         { VITA_RENDER_STUB( "platform_BeginLightMap" ); }
void platform_EndLightMap( void )                           { VITA_RENDER_STUB( "platform_EndLightMap" ); }
void platform_ActivateLitMaterial( const material& Material ){ VITA_RENDER_STUB( "platform_ActivateLitMaterial" ); (void)Material; }
void platform_RenderLitRigidInstance( render_instance& Inst ){ VITA_RENDER_STUB( "platform_RenderLitRigidInstance" ); (void)Inst; }
static void platform_RenderRigidZInstance( render_instance& Inst ) { VITA_RENDER_STUB( "platform_RenderRigidZInstance" ); (void)Inst; }
static void platform_RenderSkinZInstance( render_instance& Inst )  { VITA_RENDER_STUB( "platform_RenderSkinZInstance" ); (void)Inst; }
void platform_ScreenFade( xcolor Color )                    { s_Post.bFade = TRUE; s_Post.FadeColor = Color; }
