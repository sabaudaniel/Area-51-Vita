//==============================================================================
//  vita_draw.cpp -- immediate-mode drawing (e_Draw.hpp) on GXM. Renderer stage R2.
//
//  Follows Entropy/Xbox/Xbox_draw.cpp, which drives the D3D fixed function:
//    - Vertices are transformed to clip space on the CPU and batched into a
//      per-frame vertex ring the GPU reads (3 slots, reused only once the GPU
//      has finished the frame that last used the slot). One vertex shader
//      passes them through; the fragment shader is colour or texture * colour.
//    - 2D: positions are pixels of the 640x480 game frame (D3D XYZRHW), which
//      the full-screen viewport scales to the 960x544 panel. 3D: the D3D
//      transform chain L2W * W2V * V2C (row vectors, the matrices' own memory
//      layout), with the view's viewport.
//    - Blending (none / alpha / add / reverse subtract) and the colour mask are
//      part of a GXM fragment program, so each combination is its own program,
//      made by the shader patcher on first use.
//    - Quads, sprites and points become triangles through a fixed index list;
//      line strips become lines.
//  Textures are vita_vram.cpp. Not yet: alpha kill on DRAW_USE_ALPHA, Z bias,
//  mip filtering (R4).
//==============================================================================

#include "x_files.hpp"
#include "Entropy.hpp"
#include "vita_vram.hpp"
#include "vita_gxm.hpp"
#include "vita_queue.hpp"
#include "vita_log.hpp"
#include "vita_shader.hpp"
#include "vita_private.hpp"         // R8a: vita_draw_vert, vita_draw_Reserve

#include <psp2/gxm.h>
#include <string.h>

extern u32 g_PhysW;
extern u32 g_PhysH;

#define RING_SLOTS      3
#define RING_BYTES      (1024 * 1024)
#define BATCH_VERTS     12288                   // a multiple of 2, 3, 4 and 6
#define QUAD_INDICES    (BATCH_VERTS / 4 * 6)

s32 vita_config_Int( const char* pKey, s32 Default );    // vita_engine.cpp

typedef vita_draw_vert draw_vert;  // clip space, colour, UV (vita_private.hpp, R8a)

//------------------------------------------------------------------------------
//  Shaders
//------------------------------------------------------------------------------

static const char s_draw_v[] =
    "void main( float4 aPosition, float4 aColor, float2 aTexCoord,\n"
    "           out float4 vPosition : POSITION, out float4 vColor : COLOR0, out float2 vTexCoord : TEXCOORD0 )\n"
    "{\n"
    "    vPosition = aPosition;\n"
    "    vColor    = aColor;\n"
    "    vTexCoord = aTexCoord;\n"
    "}\n";
static const char s_draw_fc[] =
    "float4 main( float4 vColor : COLOR0 ) : COLOR\n"
    "{\n"
    "    return vColor;\n"
    "}\n";
static const char s_draw_ft[] =
    "float4 main( float4 vColor : COLOR0, float2 vTexCoord : TEXCOORD0, uniform sampler2D uTexture : TEXUNIT0 ) : COLOR\n"
    "{\n"
    "    return tex2D( uTexture, vTexCoord ) * vColor;\n"
    "}\n";
static const char s_draw_fk[] =         // cloth: vita_draw_SetNextCloth
    "float4 main( float4 vColor : COLOR0, float2 vTexCoord : TEXCOORD0, uniform sampler2D uTexture : TEXUNIT0,\n"
    "             uniform sampler2D uKill : TEXUNIT1, uniform float4 uFog ) : COLOR\n"
    "{\n"
    "    if( tex2D( uKill, vTexCoord ).a <= 0.251 )\n"       // 64 / 255
    "        discard;\n"
    "    float3 c = tex2D( uTexture, vTexCoord ).rgb * vColor.rgb;\n"
    "    return float4( lerp( c, uFog.rgb, vColor.a ), 0.0 );\n"
    "}\n";

static const char s_draw_fh[] =         // draw_ft with the colours in half precision: SpriteHalf
    "half4 main( half4 vColor : COLOR0, float2 vTexCoord : TEXCOORD0, uniform sampler2D uTexture : TEXUNIT0 ) : COLOR\n"
    "{\n"
    "    half4 t = tex2D( uTexture, vTexCoord );\n"
    "    return t * vColor;\n"
    "}\n";

enum blend_mode { BLEND_NONE, BLEND_ALPHA, BLEND_ADD, BLEND_SUB, BLEND_MUL2X, BLEND_COUNT };   // R8a: MUL2X

//------------------------------------------------------------------------------
//  State
//------------------------------------------------------------------------------

static xbool                    s_bInit;
static xbool                    s_bReady;           // GPU objects made; FALSE: draws are dropped
static const SceGxmProgram*     s_pFP[4];           // colour, textured, cloth (ClothProgram), textured half (HalfProgram)
static SceGxmShaderPatcherId    s_FPId[4];
static const SceGxmProgram*     s_pVP;
static SceGxmVertexProgram*     s_pVertexProgram;
static SceGxmFragmentProgram*   s_pFragment[4][BLEND_COUNT][2];   // [program][blend][write alpha]
static xbool                    s_bNextMul2x;       // R8a: vita_draw_SetNextRawState, for the next draw_Begin
static xbool                    s_bMul2x;           // ... and for the open one
static const SceGxmProgramParameter* s_pFogParam;   // draw_fk's uFog
static xbool                    s_bNextCloth;       // vita_draw_SetNextCloth, for the next draw_Begin
static xbool                    s_bCloth;           // ... and for the open one
static s32                      s_KillID;
static f32                      s_ClothFog[3];
static xbool                    s_bScissor;         // vita_draw_SetScissor, in frame s_ScissorFrame
static u32                      s_ScissorFrame;
static s32                      s_Scissor[4];       // left, top, right, bottom
static u16*                     s_pSeqIndex;        // 0, 1, 2, ...
static u16*                     s_pQuadIndex;       // 0,1,2, 0,2,3, 4,5,6, ...
static u8*                      s_pRing[RING_SLOTS];
static u32                      s_RingUsed;
static s32                      s_RingSlot;
static u32                      s_RingFrame;

static xbool                    s_bBegin;
static draw_primitive           s_Prim;
static u32                      s_Flags;
static xbool                    s_b2D;
static xbool                    s_bTextured;
static xbool                    s_bSat;
static xbool                    s_bBilinear = TRUE;
static s32                      s_ZBias;
static matrix4                  s_L2W;
static f32                      s_M[16];            // local to clip (row vectors)

static u8                       s_R = 255, s_G = 255, s_B = 255, s_A = 255;
static f32                      s_U, s_V;

static const vector2*           s_pUVs;     static s32 s_sUVs;
static const xcolor*            s_pColors;  static s32 s_sColors;
static const vector3*           s_pVerts;   static s32 s_sVerts;

static draw_vert*               s_pBatch;           // first vertex of the open batch (in the ring)
static s32                      s_nBatch;

// The active texture's UV rule (see UpdateUVScale).
static f32                      s_UScale = 1.0f, s_VScale = 1.0f;

// Diagnostics, logged every 5 s (DrawStats): what reaches the GPU.
struct draw_stats
{
    u32 Batches, Verts, Textured, NoTexture, Offscreen;
    u32 Prim[8];
};
static draw_stats               s_Stats;
static u32                      s_StatsFrame;

//------------------------------------------------------------------------------
//  Matrices (D3D convention: row vector times matrix, the memory layout of matrix4)
//------------------------------------------------------------------------------

static void Mul( f32* pOut, const f32* A, const f32* B )
{
    f32 T[16];
    for( s32 i = 0; i < 4; i++ )
        for( s32 j = 0; j < 4; j++ )
            T[i*4+j] = A[i*4+0]*B[0*4+j] + A[i*4+1]*B[1*4+j] + A[i*4+2]*B[2*4+j] + A[i*4+3]*B[3*4+j];
    memcpy( pOut, T, sizeof(T) );
}

static void Xform( const f32* M, f32 X, f32 Y, f32 Z, f32* pOut )
{
    pOut[0] = X*M[0] + Y*M[4] + Z*M[ 8] + M[12];
    pOut[1] = X*M[1] + Y*M[5] + Z*M[ 9] + M[13];
    pOut[2] = X*M[2] + Y*M[6] + Z*M[10] + M[14];
    pOut[3] = X*M[3] + Y*M[7] + Z*M[11] + M[15];
}

//------------------------------------------------------------------------------
//  Setup
//------------------------------------------------------------------------------

static xbool MakeFragment( s32 Tex, s32 Blend, s32 WriteA )
{
    SceGxmBlendInfo Info;
    memset( &Info, 0, sizeof(Info) );
    Info.colorMask = WriteA ? SCE_GXM_COLOR_MASK_ALL
                            : (SCE_GXM_COLOR_MASK_R | SCE_GXM_COLOR_MASK_G | SCE_GXM_COLOR_MASK_B);
    Info.colorFunc = Info.alphaFunc = SCE_GXM_BLEND_FUNC_NONE;
    Info.colorSrc  = Info.alphaSrc  = SCE_GXM_BLEND_FACTOR_ONE;
    Info.colorDst  = Info.alphaDst  = SCE_GXM_BLEND_FACTOR_ZERO;
    switch( Blend )
    {
        case BLEND_ALPHA:
            Info.colorFunc = Info.alphaFunc = SCE_GXM_BLEND_FUNC_ADD;
            Info.colorSrc  = Info.alphaSrc  = SCE_GXM_BLEND_FACTOR_SRC_ALPHA;
            Info.colorDst  = Info.alphaDst  = SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            break;
        case BLEND_ADD:
            Info.colorFunc = Info.alphaFunc = SCE_GXM_BLEND_FUNC_ADD;
            Info.colorSrc  = Info.alphaSrc  = SCE_GXM_BLEND_FACTOR_SRC_ALPHA;
            Info.colorDst  = Info.alphaDst  = SCE_GXM_BLEND_FACTOR_ONE;
            break;
        case BLEND_SUB:     // D3DBLENDOP_REVSUBTRACT: destination minus source
            Info.colorFunc = Info.alphaFunc = SCE_GXM_BLEND_FUNC_REVERSE_SUBTRACT;
            Info.colorSrc  = Info.alphaSrc  = SCE_GXM_BLEND_FACTOR_SRC_ALPHA;
            Info.colorDst  = Info.alphaDst  = SCE_GXM_BLEND_FACTOR_ONE;
            break;
        case BLEND_MUL2X:   // R8a intensity decals: D3DBLEND_DESTCOLOR / D3DBLEND_SRCCOLOR = 2 * src * dst
            Info.colorFunc = Info.alphaFunc = SCE_GXM_BLEND_FUNC_ADD;
            Info.colorSrc  = SCE_GXM_BLEND_FACTOR_DST_COLOR;
            Info.colorDst  = SCE_GXM_BLEND_FACTOR_SRC_COLOR;
            Info.alphaSrc  = SCE_GXM_BLEND_FACTOR_DST_ALPHA;
            Info.alphaDst  = SCE_GXM_BLEND_FACTOR_SRC_ALPHA;
            break;
    }
    int r = sceGxmShaderPatcherCreateFragmentProgram( vita_gxm_patcher(), s_FPId[Tex], SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                      vita_gxm_msaa(), (Blend == BLEND_NONE && WriteA) ? NULL : &Info,
                                                      s_pVP, &s_pFragment[Tex][Blend][WriteA] );
    if( r < 0 )
    {
        vita_log( VB_INFO, "draw: fragment program (textured %d, blend %d, alpha write %d) failed (0x%08X)",
                  Tex, Blend, WriteA, (unsigned)r );
        return FALSE;
    }
    return TRUE;
}

// The cloth program. Not made with the others: a new program that compiles at boot once
// rebooted the console (2026-12-22). It compiles in the background when cloth is first
// drawn, then comes from the cache; until it is ready the cloth is left out. Called by the
// batch's job only: the thread that also asks for the scene's programs.
static xbool ClothProgram( void )
{
    static xbool s_bAsked, s_bDone;
    static s32   s_Ticket;
    if( s_bDone )
        return s_pFP[2] != NULL;
    if( !s_bAsked )
    {
        s_bAsked = TRUE;
        s_Ticket = vita_shader_request( "draw_fk", s_draw_fk, true, &s_pFP[2] );
    }
    else if( !vita_shader_poll( s_Ticket, &s_pFP[2] ) )
        s_Ticket = 0;
    if( s_Ticket )
        return FALSE;
    s_bDone = TRUE;
    if( s_pFP[2] )
    {
        s_pFogParam = sceGxmProgramFindParameterByName( s_pFP[2], "uFog" );
        if( !s_pFogParam || sceGxmShaderPatcherRegisterProgram( vita_gxm_patcher(), s_pFP[2], &s_FPId[2] ) < 0 )
            s_pFP[2] = NULL;
    }
    vita_log( VB_INFO, s_pFP[2] ? "draw: cloth program ready" : "draw: no cloth program; flags and curtains are not drawn" );
    return s_pFP[2] != NULL;
}

// SpriteHalf (config.ini; 1 = default, 0 = as before, 2 = A/B per timing report): blended 3D
// batches (sprites, decals) use draw_fh, the same picture with half precision colours. Smoke
// covers the screen many times over, so each instruction per pixel counts. Compiled in the
// background as the cloth program; draw_ft draws until it is there. In the batch's job only.
static xbool HalfProgram( void )
{
    static s32   s_Mode = -1, s_Was = -1, s_Ticket;
    static xbool s_bDone;
    if( s_Mode < 0 )
    {
        s_Mode = vita_config_Int( "SpriteHalf", 1 );
        vita_log( VB_INFO, "draw: SpriteHalf = %d (1 half precision colours for sprites and decals, 0 full, 2 A/B per timing report)",
                  (int)s_Mode );
        if( s_Mode )
            s_Ticket = vita_shader_request( "draw_fh", s_draw_fh, true, &s_pFP[3] );
    }
    if( !s_Mode )
        return FALSE;
    if( !s_bDone )
    {
        if( s_Ticket && vita_shader_poll( s_Ticket, &s_pFP[3] ) )
            return FALSE;
        s_bDone = TRUE;
        if( s_pFP[3] && sceGxmShaderPatcherRegisterProgram( vita_gxm_patcher(), s_pFP[3], &s_FPId[3] ) < 0 )
            s_pFP[3] = NULL;
        if( s_pFP[3] )
            vita_log( VB_INFO, "draw: half precision program ready from frame %u: %u bytes, full precision %u",
                      vita_gxm_frame_number(), (unsigned)sceGxmProgramGetSize( s_pFP[3] ), (unsigned)sceGxmProgramGetSize( s_pFP[1] ) );
        else
            vita_log( VB_INFO, "draw: no half precision program; full precision stays" );
    }
    if( !s_pFP[3] )
        return FALSE;
    if( s_Mode != 2 )
        return TRUE;
    const s32 bOn = (vita_gxm_gpu_log_count() & 1) ? 1 : 0;
    if( s_Was != bOn )
        vita_log( VB_INFO, "SpriteHalf A/B: %s from frame %u", bOn ? "ON" : "OFF", vita_gxm_frame_number() );
    s_Was = bOn;
    return bOn;
}

static void draw_LazyInit( void )
{
    if( s_bInit )
        return;
    s_bInit = TRUE;
    s_L2W.Identity();
    if( !vita_gxm_context() )
    {
        vita_log( VB_INFO, "draw: no GPU path (eng_Init fell back to the CPU clear); draws are dropped" );
        return;
    }

    s_pVP    = vita_shader_get( "draw_v",  s_draw_v,  false );
    s_pFP[0] = vita_shader_get( "draw_fc", s_draw_fc, true );
    s_pFP[1] = vita_shader_get( "draw_ft", s_draw_ft, true );
    if( !s_pVP || !s_pFP[0] || !s_pFP[1] )
        return;

    SceGxmShaderPatcher* pPatcher = vita_gxm_patcher();
    SceGxmShaderPatcherId VId;
    if( sceGxmShaderPatcherRegisterProgram( pPatcher, s_pVP, &VId ) < 0 ||
        sceGxmShaderPatcherRegisterProgram( pPatcher, s_pFP[0], &s_FPId[0] ) < 0 ||
        sceGxmShaderPatcherRegisterProgram( pPatcher, s_pFP[1], &s_FPId[1] ) < 0 )
    {
        vita_log( VB_INFO, "draw: registering the draw shaders with the patcher failed" );
        return;
    }

    const SceGxmProgramParameter* pPos = sceGxmProgramFindParameterByName( s_pVP, "aPosition" );
    const SceGxmProgramParameter* pCol = sceGxmProgramFindParameterByName( s_pVP, "aColor" );
    const SceGxmProgramParameter* pUV  = sceGxmProgramFindParameterByName( s_pVP, "aTexCoord" );
    if( !pPos || !pCol || !pUV )
    {
        vita_log( VB_INFO, "draw: draw_v lacks aPosition / aColor / aTexCoord" );
        return;
    }
    SceGxmVertexAttribute Attr[3];
    Attr[0].streamIndex = 0; Attr[0].offset = 0;  Attr[0].format = SCE_GXM_ATTRIBUTE_FORMAT_F32; Attr[0].componentCount = 4;
    Attr[0].regIndex = (u16)sceGxmProgramParameterGetResourceIndex( pPos );
    Attr[1].streamIndex = 0; Attr[1].offset = 16; Attr[1].format = SCE_GXM_ATTRIBUTE_FORMAT_U8N; Attr[1].componentCount = 4;
    Attr[1].regIndex = (u16)sceGxmProgramParameterGetResourceIndex( pCol );
    Attr[2].streamIndex = 0; Attr[2].offset = 20; Attr[2].format = SCE_GXM_ATTRIBUTE_FORMAT_F32; Attr[2].componentCount = 2;
    Attr[2].regIndex = (u16)sceGxmProgramParameterGetResourceIndex( pUV );
    SceGxmVertexStream Stream;
    Stream.stride      = sizeof(draw_vert);
    Stream.indexSource = SCE_GXM_INDEX_SOURCE_INDEX_16BIT;
    if( sceGxmShaderPatcherCreateVertexProgram( pPatcher, VId, Attr, 3, &Stream, 1, &s_pVertexProgram ) < 0 )
    {
        vita_log( VB_INFO, "draw: vertex program failed" );
        return;
    }

    // Index lists, and the vertex ring.
    u16* pIdx = (u16*)vita_gxm_alloc_lpddr( (BATCH_VERTS + QUAD_INDICES) * sizeof(u16), "draw_indices" );
    for( s32 i = 0; i < RING_SLOTS; i++ )
        s_pRing[i] = (u8*)vita_gxm_alloc_lpddr( RING_BYTES, "draw_vertex_ring" );
    if( !pIdx || !s_pRing[0] || !s_pRing[1] || !s_pRing[2] )
        return;
    s_pSeqIndex  = pIdx;
    s_pQuadIndex = pIdx + BATCH_VERTS;
    for( s32 i = 0; i < BATCH_VERTS; i++ )
        s_pSeqIndex[i] = (u16)i;
    for( s32 q = 0; q < BATCH_VERTS / 4; q++ )
    {
        u16* p = s_pQuadIndex + q * 6;
        u16  v = (u16)(q * 4);
        p[0] = v; p[1] = (u16)(v + 1); p[2] = (u16)(v + 2);
        p[3] = v; p[4] = (u16)(v + 2); p[5] = (u16)(v + 3);
    }
    s_RingFrame = 0;
    s_bReady    = TRUE;
    vita_log( VB_INFO, "draw: GXM draw layer up: %d x %d KiB vertex ring, %d-vertex batches",
              RING_SLOTS, RING_BYTES >> 10, BATCH_VERTS );
}

//------------------------------------------------------------------------------
//  Vertex ring
//------------------------------------------------------------------------------

// Space in this frame's slot of the ring; NULL if the slot is full (logged).
static void* RingAlloc( u32 Bytes )
{
    const u32 Frame = vita_gxm_frame_number();
    if( s_RingFrame != Frame )
    {
        s_RingFrame = Frame;
        s_RingSlot  = (s32)(Frame % RING_SLOTS);
        s_RingUsed  = 0;
        if( Frame > RING_SLOTS )
        {
            u32 Waited = vita_gxm_wait_frame_done( Frame - RING_SLOTS );
            if( Waited > 1000 )
                vita_log( VB_GPU, "draw: waited %u us for the GPU to finish frame %u before reusing its vertex ring slot",
                          Waited, Frame - RING_SLOTS );
        }
    }
    Bytes = (Bytes + 15) & ~15u;
    if( s_RingUsed + Bytes > RING_BYTES )
    {
        static u32 s_LoggedFrame;
        if( Frame - s_LoggedFrame > 300 )
        {
            s_LoggedFrame = Frame;
            vita_log( VB_RAM, "draw: frame %u filled the %u KiB vertex ring slot; the rest of its draws are dropped",
                      Frame, RING_BYTES >> 10 );
        }
        return NULL;
    }
    void* p = s_pRing[s_RingSlot] + s_RingUsed;
    s_RingUsed += Bytes;
    return p;
}

//------------------------------------------------------------------------------
//  Batches
//------------------------------------------------------------------------------

static blend_mode BlendOf( u32 Flags )
{
    if( s_bMul2x ) return BLEND_MUL2X;
    if( Flags & DRAW_BLEND_ADD ) return BLEND_ADD;
    if( Flags & DRAW_BLEND_SUB ) return BLEND_SUB;
    if( Flags & DRAW_USE_ALPHA ) return BLEND_ALPHA;
    return BLEND_NONE;
}

// One batch as a job: all it needs, taken when the game drew it (vita_queue.hpp). The
// vertices and indices are in this frame's ring slot.
struct flush_job
{
    SceGxmTexture       Texture;        // bTexture: with the batch's filter and wrap modes
    SceGxmTexture       Kill;           // bTexture 2 (cloth)
    f32                 Fog[3];         // bTexture 2
    s32                 bTexture, Blend, WriteA;
    s32                 bHalf;          // may use HalfProgram
    SceGxmDepthFunc     DepthFunc;
    SceGxmDepthWriteMode DepthWrite;
    SceGxmCullMode      Cull;
    SceGxmPolygonMode   Polygon;
    f32                 L, R, T, B;     // the viewport, in panel pixels
    s16                 Clip[4];        // the scissor: left, top, right, bottom, in panel pixels
    const draw_vert*    pVerts;
    SceGxmPrimitiveType Prim;
    const u16*          pIndex;
    u32                 nIndex;
};

static void TakeViewport( flush_job& J )
{
    const f32 sx = (f32)VITA_SCREEN_W / (f32)g_PhysW;
    const f32 sy = (f32)VITA_SCREEN_H / (f32)g_PhysH;
    s32 X0 = 0, Y0 = 0, X1 = (s32)g_PhysW, Y1 = (s32)g_PhysH;
    const view* pView = eng_GetView();
    if( !s_b2D && pView )
        pView->GetViewport( X0, Y0, X1, Y1 );
    J.L = X0 * sx;  J.R = X1 * sx;  J.T = Y0 * sy;  J.B = Y1 * sy;
    J.Clip[0] = J.Clip[1] = 0;
    J.Clip[2] = J.Clip[3] = 0x7FFF;
    if( s_bScissor && s_ScissorFrame == vita_gxm_frame_number() )
    {
        J.Clip[0] = (s16)(MINMAX( 0, s_Scissor[0], (s32)g_PhysW ) * sx + 0.5f);
        J.Clip[1] = (s16)(MINMAX( 0, s_Scissor[1], (s32)g_PhysH ) * sy + 0.5f);
        J.Clip[2] = (s16)(MINMAX( 0, s_Scissor[2], (s32)g_PhysW ) * sx + 0.5f);
        J.Clip[3] = (s16)(MINMAX( 0, s_Scissor[3], (s32)g_PhysH ) * sy + 0.5f);
    }
}

static void SetViewport( SceGxmContext* pCtx, const flush_job& J )
{
    const f32 L = J.L, R = J.R, T = J.T, B = J.B;
    // D3D depth range: clip z/w in [0, 1] is the depth, unchanged.
    sceGxmSetViewport( pCtx, (L + R) * 0.5f, (R - L) * 0.5f, (T + B) * 0.5f, -(B - T) * 0.5f, 0.0f, 1.0f );
    const s32 cx0 = MAX( (s32)J.Clip[0], (s32)L ), cy0 = MAX( (s32)J.Clip[1], (s32)T );
    int SurfW, SurfH;                   // R7: the screen or a render target
    vita_gxm_surface_size( &SurfW, &SurfH );
    const s32 cx1 = MIN( MIN( SurfW, (s32)J.Clip[2] ), (s32)(R + 0.5f) ) - 1;
    const s32 cy1 = MIN( MIN( SurfH, (s32)J.Clip[3] ), (s32)(B + 0.5f) ) - 1;
    sceGxmSetRegionClip( pCtx, SCE_GXM_REGION_CLIP_OUTSIDE, cx0, cy0, MAX( cx0, cx1 ), MAX( cy0, cy1 ) );
}

// Programs of the low resolution sprite layer (vita_gxm_lowres_begin). Its colour starts black and
// its alpha at 1: alpha is how much of the frame shows through. A normal sprite takes from it, an
// added one does not, so both kinds go into one layer in their order.
static SceGxmFragmentProgram*   s_pLowFragment[2][2];   // [half precision][add]

static SceGxmFragmentProgram* LowFragment( s32 bHalf, s32 bAdd )
{
    SceGxmFragmentProgram*& pF = s_pLowFragment[bHalf][bAdd];
    static xbool s_bFailed[2][2];
    if( pF || s_bFailed[bHalf][bAdd] )
        return pF;
    SceGxmBlendInfo Info;
    memset( &Info, 0, sizeof(Info) );
    Info.colorMask = SCE_GXM_COLOR_MASK_ALL;
    Info.colorFunc = Info.alphaFunc = SCE_GXM_BLEND_FUNC_ADD;
    Info.colorSrc  = SCE_GXM_BLEND_FACTOR_SRC_ALPHA;
    Info.colorDst  = bAdd ? SCE_GXM_BLEND_FACTOR_ONE : SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    Info.alphaSrc  = SCE_GXM_BLEND_FACTOR_ZERO;
    Info.alphaDst  = Info.colorDst;
    const int r = sceGxmShaderPatcherCreateFragmentProgram( vita_gxm_patcher(), s_FPId[bHalf ? 3 : 1], SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                            SCE_GXM_MULTISAMPLE_4X, &Info, s_pVP, &pF );
    if( r < 0 )
    {
        pF = NULL;
        s_bFailed[bHalf][bAdd] = TRUE;
        vita_log( VB_INFO, "draw: low resolution sprite program (half %d, add %d) failed (0x%08X)", (int)bHalf, (int)bAdd, (unsigned)r );
    }
    return pF;
}

static void FlushJob( const void* pData )
{
    const flush_job& J = *(const flush_job*)pData;
    SceGxmContext* pCtx = vita_gxm_context();
    vita_gxm_state_epoch++;             // vita_d3d.cpp must send its state again
    if( J.Clip[2] <= J.Clip[0] || J.Clip[3] <= J.Clip[1] )
        return;                         // an empty scissor
    if( J.bTexture == 2 && !ClothProgram() )
        return;
    if( J.bTexture )
        sceGxmSetFragmentTexture( pCtx, 0, &J.Texture );
    if( J.bTexture == 2 )
        sceGxmSetFragmentTexture( pCtx, 1, &J.Kill );
    s32 Prog = J.bTexture;
    if( J.bHalf && HalfProgram() && (s_pFragment[3][J.Blend][J.WriteA] || MakeFragment( 3, J.Blend, J.WriteA )) )
        Prog = 3;
    if( !s_pFragment[Prog][J.Blend][J.WriteA] && !MakeFragment( Prog, J.Blend, J.WriteA ) )
        return;
    sceGxmSetVertexProgram  ( pCtx, s_pVertexProgram );
    sceGxmSetFragmentProgram( pCtx, s_pFragment[Prog][J.Blend][J.WriteA] );
    if( J.bTexture == 2 )
    {
        const f32 Fog[4] = { J.Fog[0], J.Fog[1], J.Fog[2], 0.0f };
        void* pBuf = NULL;
        sceGxmReserveFragmentDefaultUniformBuffer( pCtx, &pBuf );
        if( !pBuf )
            return;
        sceGxmSetUniformDataF( pBuf, s_pFogParam, 0, 4, Fog );
    }
    sceGxmSetFrontDepthFunc( pCtx, J.DepthFunc );
    sceGxmSetFrontDepthWriteEnable( pCtx, J.DepthWrite );
    sceGxmSetCullMode( pCtx, J.Cull );
    sceGxmSetFrontPolygonMode( pCtx, J.Polygon );
    SetViewport( pCtx, J );
    sceGxmSetVertexStream( pCtx, 0, J.pVerts );
    if( J.nIndex )
        sceGxmDraw( pCtx, J.Prim, SCE_GXM_INDEX_FORMAT_U16, J.pIndex, J.nIndex );
}

// The open batch's texture and state, as the game has set them now.
static void TakeState( flush_job& J )
{
    // Texture (with this batch's filter and wrap modes), or the colour program.
    s32 Tex = 0;
    if( s_bTextured )
    {
        const SceGxmTexture* pTex = vita_vram_GetTexture( vita_vram_GetActive() );
        if( pTex )
        {
            SceGxmTexture& T = J.Texture;
            T = *pTex;
            const SceGxmTextureFilter Filter = s_bBilinear ? SCE_GXM_TEXTURE_FILTER_LINEAR : SCE_GXM_TEXTURE_FILTER_POINT;
            sceGxmTextureSetMinFilter( &T, Filter );
            sceGxmTextureSetMagFilter( &T, Filter );
            sceGxmTextureSetUAddrMode( &T, (s_Flags & DRAW_U_CLAMP) ? SCE_GXM_TEXTURE_ADDR_CLAMP : SCE_GXM_TEXTURE_ADDR_REPEAT );
            sceGxmTextureSetVAddrMode( &T, (s_Flags & DRAW_V_CLAMP) ? SCE_GXM_TEXTURE_ADDR_CLAMP : SCE_GXM_TEXTURE_ADDR_REPEAT );
            Tex = 1;
        }
    }
    if( Tex && s_bCloth )
    {
        const SceGxmTexture* pKill = vita_vram_GetTexture( s_KillID );
        if( pKill )
        {
            J.Kill = *pKill;
            sceGxmTextureSetMinFilter( &J.Kill, SCE_GXM_TEXTURE_FILTER_LINEAR );
            sceGxmTextureSetMagFilter( &J.Kill, SCE_GXM_TEXTURE_FILTER_LINEAR );
            sceGxmTextureSetUAddrMode( &J.Kill, SCE_GXM_TEXTURE_ADDR_CLAMP );
            sceGxmTextureSetVAddrMode( &J.Kill, SCE_GXM_TEXTURE_ADDR_CLAMP );
            memcpy( J.Fog, s_ClothFog, sizeof(J.Fog) );
            Tex = 2;
        }
    }
    J.bTexture = Tex;
    J.Blend    = BlendOf( s_Flags );
    J.WriteA   = (s_Flags & DRAW_XBOX_WRITE_A) ? 1 : 0;
    J.bHalf    = Tex == 1 && !s_b2D && (J.Blend == BLEND_ALPHA || J.Blend == BLEND_ADD || J.Blend == BLEND_SUB);

    // Depth: D3D's ZENABLE off also stops depth writes.
    const xbool bZ = !(s_Flags & DRAW_NO_ZBUFFER);
    J.DepthFunc  = bZ ? SCE_GXM_DEPTH_FUNC_LESS_EQUAL : SCE_GXM_DEPTH_FUNC_ALWAYS;
    J.DepthWrite = (bZ && !(s_Flags & DRAW_NO_ZWRITE)) ? SCE_GXM_DEPTH_WRITE_ENABLED : SCE_GXM_DEPTH_WRITE_DISABLED;
    J.Cull       = (s_b2D || (s_Flags & DRAW_CULL_NONE)) ? SCE_GXM_CULL_NONE : SCE_GXM_CULL_CW;
    J.Polygon    = (s_Flags & DRAW_WIRE_FRAME) ? SCE_GXM_POLYGON_MODE_TRIANGLE_LINE : SCE_GXM_POLYGON_MODE_TRIANGLE_FILL;
    TakeViewport( J );
}

// Draw the open batch and give its unused vertex space back to the ring.
static void Flush( void )
{
    if( !s_pBatch )
        return;
    if( (u8*)(s_pBatch + BATCH_VERTS) == s_pRing[s_RingSlot] + s_RingUsed )
        s_RingUsed -= (u32)((BATCH_VERTS - s_nBatch) * sizeof(draw_vert));
    const s32 n = s_nBatch;
    draw_vert* pVerts = s_pBatch;
    s_pBatch = NULL;
    s_nBatch = 0;
    if( !n )
        return;

    flush_job J;

    TakeState( J );
    const s32 Tex = J.bTexture;

    // Diagnostics: count the batch, and whether any of it lands on screen.
    s_Stats.Batches++;
    s_Stats.Verts += (u32)n;
    if( s_bTextured ) { if( Tex ) s_Stats.Textured++; else s_Stats.NoTexture++; }
    if( (u32)s_Prim < 8 ) s_Stats.Prim[s_Prim]++;
    if( !vita_RawJobsOn() || (s_RingFrame & 15) == 0 )      // the ring is uncached: reading it back is slow
    {
        xbool bOn = FALSE;
        for( s32 i = 0; i < n && !bOn; i++ )
        {
            const draw_vert& v = pVerts[i];
            if( v.W > 0.0f && v.X >= -v.W && v.X <= v.W && v.Y >= -v.W && v.Y <= v.W && v.Z >= 0.0f && v.Z <= v.W )
                bOn = TRUE;
        }
        if( !bOn ) s_Stats.Offscreen++;
    }

    J.pVerts = pVerts;
    J.Prim   = SCE_GXM_PRIMITIVE_TRIANGLES;
    J.pIndex = s_pSeqIndex;
    J.nIndex = 0;                       // too few vertices: the state only, as before
    switch( s_Prim )
    {
        case DRAW_TRIANGLES:
            if( n >= 3 ) J.nIndex = n - n % 3;
            break;
        case DRAW_TRIANGLE_STRIPS:
            J.Prim = SCE_GXM_PRIMITIVE_TRIANGLE_STRIP;
            if( n >= 3 ) J.nIndex = n;
            break;
        case DRAW_LINES:
            J.Prim = SCE_GXM_PRIMITIVE_LINES;
            if( n >= 2 ) J.nIndex = n - n % 2;
            break;
        case DRAW_LINE_STRIPS:
            if( n >= 2 )
            {
                u16* pIdx = (u16*)RingAlloc( (u32)(n - 1) * 2 * sizeof(u16) );
                if( pIdx )
                {
                    for( s32 i = 0; i < n - 1; i++ ) { pIdx[i*2] = (u16)i; pIdx[i*2+1] = (u16)(i + 1); }
                    J.Prim   = SCE_GXM_PRIMITIVE_LINES;
                    J.pIndex = pIdx;
                    J.nIndex = (n - 1) * 2;
                }
            }
            break;
        default:    // quads, rects, sprites, points: 4 vertices each
            J.pIndex = s_pQuadIndex;
            if( n >= 4 ) J.nIndex = n / 4 * 6;
            break;
    }
    vita_queue_push( FlushJob, &J, sizeof(J) );
}

// Room for one more vertex in the open batch (a new batch if it is full).
static draw_vert* NextVert( void )
{
    if( !s_pBatch || s_nBatch == BATCH_VERTS )
    {
        Flush();
        s_pBatch = (draw_vert*)RingAlloc( BATCH_VERTS * sizeof(draw_vert) );
        s_nBatch = 0;
        if( !s_pBatch )
            return NULL;
    }
    return &s_pBatch[s_nBatch++];
}

static void Emit( f32 X, f32 Y, f32 Z, f32 U, f32 V, u8 R, u8 G, u8 B, u8 A, const f32* pM )
{
    draw_vert* p = NextVert();
    if( !p )
        return;
    if( s_b2D )
    {
        // Direct3D (the Xbox) puts pixel centres on whole coordinates, GXM on
        // halves: the half-pixel shift keeps 2D art and its texel-centred UVs
        // (ui_font: (x+0.5)/W) lined up as on the Xbox, so glyphs do not pick up
        // a column of their neighbour.
        p->X = (X + 0.5f) * (2.0f / (f32)g_PhysW) - 1.0f;
        p->Y = 1.0f - (Y + 0.5f) * (2.0f / (f32)g_PhysH);
        p->Z = Z;
        p->W = 1.0f;
    }
    else
    {
        f32 C[4];
        Xform( pM ? pM : s_M, X, Y, Z, C );
        p->X = C[0]; p->Y = C[1]; p->Z = C[2]; p->W = C[3];
    }
    p->R = R; p->G = G; p->B = B; p->A = A;
    p->U = U * s_UScale;
    p->V = V * s_VScale;
}

static void EmitCurrent( f32 X, f32 Y, f32 Z )
{
    if( s_Prim == DRAW_POINTS )
    {
        // A point is a small square (GXM points would need a size output).
        const f32 h = s_b2D ? 0.75f : 0.0f;
        Emit( X - h, Y - h, Z, s_U, s_V, s_R, s_G, s_B, s_A, NULL );
        Emit( X - h, Y + h, Z, s_U, s_V, s_R, s_G, s_B, s_A, NULL );
        Emit( X + h, Y + h, Z, s_U, s_V, s_R, s_G, s_B, s_A, NULL );
        Emit( X + h, Y - h, Z, s_U, s_V, s_R, s_G, s_B, s_A, NULL );
        return;
    }
    Emit( X, Y, Z, s_U, s_V, s_R, s_G, s_B, s_A, NULL );
}

//------------------------------------------------------------------------------
//  Begin / End
//------------------------------------------------------------------------------

// The UV rule of the active texture. Xbox textures that are not a power of
// two are linear (D3DFMT_LIN_*), and the NV2A addresses those in texels, not
// 0..1, so the game passes texel coordinates for them.
static void UpdateUVScale( void )
{
    s_UScale = s_VScale = 1.0f;
    s32 W, H;
    if( s_bTextured && vita_vram_GetTexture( vita_vram_GetActive(), &W, &H ) )
    {
        if( (W & (W - 1)) || (H & (H - 1)) )
        {
            s_UScale = 1.0f / (f32)W;
            s_VScale = 1.0f / (f32)H;
        }
    }
}

static void DrawStats( void )
{
    const u32 Frame = vita_gxm_frame_number();
    if( Frame - s_StatsFrame < 150 )
        return;
    const u32 nFrames = Frame - s_StatsFrame;
    s_StatsFrame = Frame;
    vita_log( VB_INFO, "draw: last %u frames: %u batches, %u verts; textured %u, textured-but-no-texture %u, "
              "entirely off screen %u; by primitive pts %u lines %u lstrip %u tris %u tstrip %u quads %u rects %u sprites %u",
              nFrames, s_Stats.Batches, s_Stats.Verts, s_Stats.Textured, s_Stats.NoTexture, s_Stats.Offscreen,
              s_Stats.Prim[0], s_Stats.Prim[1], s_Stats.Prim[2], s_Stats.Prim[3], s_Stats.Prim[4], s_Stats.Prim[5],
              s_Stats.Prim[6], s_Stats.Prim[7] );
    memset( &s_Stats, 0, sizeof(s_Stats) );
}

void draw_Begin( draw_primitive Primitive, u32 Flags )
{
    draw_LazyInit();
    DrawStats();
    if( s_bBegin )
        return;                         // the Xbox's second draw_Begin (DRAW_XBOX_NO_BEGIN): nothing to do
    s_bBegin    = TRUE;
    s_bMul2x    = s_bNextMul2x;  s_bNextMul2x = FALSE;     // R8a
    s_bCloth    = s_bNextCloth;  s_bNextCloth = FALSE;
    s_Prim      = Primitive;
    s_Flags     = Flags;
    s_b2D       = (Flags & DRAW_2D) ? TRUE : FALSE;
    s_bTextured = (Flags & DRAW_TEXTURED) ? TRUE : FALSE;
    s_pUVs = NULL; s_pColors = NULL; s_pVerts = NULL;
    s_nBatch = 0;
    s_pBatch = NULL;
    UpdateUVScale();

    if( !s_b2D )
    {
        const view* pView = eng_GetView();
        if( pView )
        {
            f32 LV[16];
            Mul( LV, (const f32*)&s_L2W, (const f32*)&pView->GetW2V() );
            Mul( s_M, LV, (const f32*)&pView->GetV2C() );
        }
    }
}

void draw_End( void )
{
    if( !s_bBegin )
        return;
    if( s_bReady )
        Flush();
    s_bBegin = FALSE;
}

void draw_ResetAfterException( void )
{
    s_bBegin = FALSE;
    s_nBatch = 0;
    s_pBatch = NULL;
}

//------------------------------------------------------------------------------
//  State
//------------------------------------------------------------------------------

void draw_SetL2W  ( const matrix4& L2W ) { s_L2W = L2W; }

// R8a: room for vertices in the open batch, written by the caller.
s32 vita_draw_Reserve( s32 nWant, s32 Multiple, vita_draw_span& Span )
{
    if( !s_bBegin || !s_bReady || s_b2D || nWant < Multiple )
        return 0;
    if( !s_pBatch || BATCH_VERTS - s_nBatch < Multiple )
    {
        Flush();
        s_pBatch = (draw_vert*)RingAlloc( BATCH_VERTS * sizeof(draw_vert) );
        s_nBatch = 0;
        if( !s_pBatch )
            return 0;
    }
    s32 n = MIN( nWant, BATCH_VERTS - s_nBatch );
    n -= n % Multiple;
    Span.pVerts = s_pBatch + s_nBatch;
    Span.pM     = s_M;
    Span.UScale = s_UScale;
    Span.VScale = s_VScale;
    Span.bSat   = s_bSat;
    s_nBatch += n;
    return n;
}

void vita_draw_Unreserve( s32 n )
{
    if( s_pBatch && n > 0 && n <= s_nBatch )
        s_nBatch -= n;
}

xbool vita_RawJobsOn( void )
{
    static s32 s_Mode = -1, s_Was = -1;
    if( s_Mode < 0 )
    {
        s_Mode = vita_config_Int( "RawJobs", 1 );
        vita_log( VB_INFO, "raw mode: RawJobs = %d (1 decals and sprites built on the render thread, 0 as before, "
                  "2 A/B per timing report)", (int)s_Mode );
    }
    if( s_Mode != 2 )
        return s_Mode != 0;
    const s32 bOn = (vita_gxm_gpu_log_count() & 1) ? 1 : 0;
    if( s_Was != bOn )
        vita_log( VB_INFO, "RawJobs A/B: %s", bOn ? "ON" : "OFF" );
    s_Was = bOn;
    return bOn;
}

typedef char flush_job_fits[ sizeof(flush_job) <= sizeof(((vita_draw_deferred*)0)->State) ? 1 : -1 ];

xbool vita_draw_Defer( s32 nVerts, s32 nIndices, vita_draw_deferred& D )
{
    if( !s_bBegin || !s_bReady || s_b2D || s_pBatch || nVerts <= 0 || nVerts > 65535 || (!nIndices && nVerts > BATCH_VERTS) )
        return FALSE;
    const u32 VertBytes = ((u32)nVerts * sizeof(draw_vert) + 15) & ~15u;
    u8* p = (u8*)RingAlloc( VertBytes + (u32)nIndices * sizeof(u16) );
    if( !p )
        return FALSE;
    D.pVerts = (draw_vert*)p;
    D.pIndex = nIndices ? (u16*)(p + VertBytes) : NULL;
    memcpy( D.M, s_M, sizeof(D.M) );
    D.UScale = s_UScale;
    D.VScale = s_VScale;
    D.bSat   = s_bSat;
    flush_job J;
    memset( &J, 0, sizeof(J) );
    TakeState( J );
    J.pVerts = D.pVerts;
    J.Prim   = SCE_GXM_PRIMITIVE_TRIANGLES;
    J.pIndex = nIndices ? D.pIndex : s_pQuadIndex;
    memcpy( D.State, &J, sizeof(J) );
    s_Stats.Batches++;
    s_Stats.Verts += (u32)nVerts;
    if( J.bTexture ) s_Stats.Textured++; else s_Stats.NoTexture++;
    if( (u32)s_Prim < 8 ) s_Stats.Prim[s_Prim]++;
    return TRUE;
}

void vita_draw_RunDeferred( const vita_draw_deferred& D, u32 nIndices )
{
    flush_job J;
    memcpy( &J, D.State, sizeof(J) );
    J.nIndex = nIndices;
    FlushJob( &J );
}

xbool vita_draw_LowReady( void )
{
    return s_bReady && LowFragment( 0, 0 ) && LowFragment( 0, 1 );
}

void vita_draw_RunLow( const vita_draw_deferred& D, u32 nIndices )
{
    flush_job J;
    memcpy( &J, D.State, sizeof(J) );
    if( J.bTexture != 1 || !nIndices || J.Clip[2] <= J.Clip[0] || J.Clip[3] <= J.Clip[1] )
        return;
    const s32 bAdd = J.Blend == BLEND_ADD;
    SceGxmFragmentProgram* pF = HalfProgram() ? LowFragment( 1, bAdd ) : NULL;
    if( !pF )
        pF = LowFragment( 0, bAdd );
    if( !pF )
        return;
    // The viewport and scissor are in panel pixels: two of them are one of the layer's.
    J.L *= 0.5f;  J.R *= 0.5f;  J.T *= 0.5f;  J.B *= 0.5f;
    J.Clip[0] = (s16)(J.Clip[0] / 2);
    J.Clip[1] = (s16)(J.Clip[1] / 2);
    J.Clip[2] = (s16)((J.Clip[2] + 1) / 2);
    J.Clip[3] = (s16)((J.Clip[3] + 1) / 2);
    SceGxmContext* pCtx = vita_gxm_context();
    vita_gxm_state_epoch++;
    sceGxmSetFragmentTexture( pCtx, 0, &J.Texture );
    sceGxmSetVertexProgram  ( pCtx, s_pVertexProgram );
    sceGxmSetFragmentProgram( pCtx, pF );
    sceGxmSetFrontDepthFunc( pCtx, J.DepthFunc );
    sceGxmSetFrontDepthWriteEnable( pCtx, SCE_GXM_DEPTH_WRITE_DISABLED );
    sceGxmSetCullMode( pCtx, J.Cull );
    sceGxmSetFrontPolygonMode( pCtx, J.Polygon );
    SetViewport( pCtx, J );
    sceGxmSetVertexStream( pCtx, 0, J.pVerts );
    sceGxmDraw( pCtx, J.Prim, SCE_GXM_INDEX_FORMAT_U16, J.pIndex, nIndices );
}

// R8a (Vita only): 2 * src * dst blending (intensity decals) for the next
// draw_Begin only. A blend is a patcher variant of an existing program: no
// shader compile (a new shader would load the console's compiler at boot).
// A low-precision program was tried and measured (2026-12-22): 0.3 ms, removed.
void vita_draw_SetNextRawState( xbool bMul2x )
{
    s_bNextMul2x = bMul2x;
}

xbool vita_draw_SetNextCloth( const xbitmap& Kill, const f32* pFogRGB )
{
    draw_LazyInit();
    s_KillID = Kill.GetVRAMID();
    if( !s_bReady || !vita_vram_GetTexture( s_KillID ) )
        return FALSE;
    memcpy( s_ClothFog, pFogRGB, sizeof(s_ClothFog) );
    s_bNextCloth = TRUE;
    return TRUE;
}

void vita_draw_SetScissor( s32 L, s32 T, s32 R, s32 B )
{
    if( s_bBegin && s_bReady )
        Flush();
    s_Scissor[0] = L;  s_Scissor[1] = T;  s_Scissor[2] = R;  s_Scissor[3] = B;
    s_ScissorFrame = vita_gxm_frame_number();
    s_bScissor     = TRUE;
}

void vita_draw_ClearScissor( void )
{
    if( s_bBegin && s_bReady )
        Flush();
    s_bScissor = FALSE;
}

void draw_ClearL2W( void )               { s_L2W.Identity(); }

void draw_SetTexture( const xbitmap& Bitmap )
{
    if( s_bBegin && s_bReady )
        Flush();
    vram_Activate( Bitmap );
    UpdateUVScale();
}

void draw_SetTexture( void )
{
    if( s_bBegin && s_bReady )
        Flush();
    vram_Activate();
    UpdateUVScale();
}

void draw_SetZBias               ( s32 Bias ) { s_ZBias = Bias; }   // TODO(vita R4): sceGxmSetFrontDepthBias, scaled
void draw_EnableBilinear         ( void )     { s_bBilinear = TRUE; }
void draw_DisableBilinear        ( void )     { s_bBilinear = FALSE; }
void draw_EnableSatCompensation  ( void )     { s_bSat = TRUE; }
void draw_DisableSatCompensation ( void )     { s_bSat = FALSE; }
void draw_ClearZBuffer           ( const irect& Rect ) { (void)Rect; }   // a no-op on the Xbox too

//------------------------------------------------------------------------------
//  Vertex data
//------------------------------------------------------------------------------

void draw_Color( const xcolor& Color )
{
    // Saturation compensation halves the colour, as on the Xbox.
    s_R = s_bSat ? (u8)(Color.R >> 1) : Color.R;
    s_G = s_bSat ? (u8)(Color.G >> 1) : Color.G;
    s_B = s_bSat ? (u8)(Color.B >> 1) : Color.B;
    s_A = Color.A;
}

void draw_Color( f32 R, f32 G, f32 B, f32 A )
{
    s_R = (u8)(R * 255.0f); s_G = (u8)(G * 255.0f); s_B = (u8)(B * 255.0f); s_A = (u8)(A * 255.0f);
}

void draw_UV( const vector2& UV ) { s_U = UV.X; s_V = UV.Y; }
void draw_UV( f32 U, f32 V )      { s_U = U;    s_V = V; }

void draw_Vertex( const vector3& Vertex )
{
    if( s_bBegin && s_bReady )
        EmitCurrent( Vertex.GetX(), Vertex.GetY(), Vertex.GetZ() );
}

void draw_Vertex( f32 X, f32 Y, f32 Z )
{
    if( s_bBegin && s_bReady )
        EmitCurrent( X, Y, Z );
}

void draw_UVs   ( const vector2* pUVs,    s32 Count, s32 Stride ) { (void)Count; s_pUVs    = pUVs;    s_sUVs    = Stride; }
void draw_Colors( const xcolor*  pColors, s32 Count, s32 Stride ) { (void)Count; s_pColors = pColors; s_sColors = Stride; }
void draw_Verts ( const vector3* pVerts,  s32 Count, s32 Stride ) { (void)Count; s_pVerts  = pVerts;  s_sVerts  = Stride; }

void draw_Index( s32 Index )
{
    if( Index < 0 || !s_pVerts || !s_bBegin || !s_bReady )
        return;                         // -1 separators are ignored, as on the Xbox
    if( s_pUVs )
        draw_UV( *(const vector2*)((const u8*)s_pUVs + s_sUVs * Index) );
    if( s_pColors )
        draw_Color( *(const xcolor*)((const u8*)s_pColors + s_sColors * Index) );
    const vector3& P = *(const vector3*)((const u8*)s_pVerts + s_sVerts * Index);
    EmitCurrent( P.GetX(), P.GetY(), P.GetZ() );
}

void draw_Execute( const s16* pIndices, s32 NIndices )
{
    for( s32 i = 0; i < NIndices; i++ )
        draw_Index( pIndices[i] );
}

//------------------------------------------------------------------------------
//  Sprites: corners in the order Xbox_draw.cpp builds them
//------------------------------------------------------------------------------

static void SpriteQuad( const vector3& Pos, const vector2& WH, const vector2& UV0, const vector2& UV1,
                        const xcolor& Color, xbool bRotated, radian Angle )
{
    if( !s_bBegin || !s_bReady )
        return;
    draw_Color( Color );
    const u8 R = s_R, G = s_G, B = s_B, A = s_A;
    const f32 w = WH.X * 0.5f, h = WH.Y * 0.5f;
    f32 s, c;
    x_sincos( -Angle, s, c );
    const f32 v0x = c*w - s*h, v0y = s*w + c*h;
    const f32 v1x = c*w + s*h, v1y = s*w - c*h;

    if( s_b2D )
    {
        if( !bRotated )
        {
            // 2D: Position is the top-left corner.
            const f32 x = Pos.GetX(), y = Pos.GetY();
            Emit( x,        y,        0.5f, UV0.X, UV0.Y, R, G, B, A, NULL );
            Emit( x,        y + WH.Y, 0.5f, UV0.X, UV1.Y, R, G, B, A, NULL );
            Emit( x + WH.X, y + WH.Y, 0.5f, UV1.X, UV1.Y, R, G, B, A, NULL );
            Emit( x + WH.X, y,        0.5f, UV1.X, UV0.Y, R, G, B, A, NULL );
        }
        else
        {
            const f32 x = Pos.GetX(), y = Pos.GetY(), z = Pos.GetZ();
            Emit( x - v0x, y - v0y, z, UV0.X, UV0.Y, R, G, B, A, NULL );
            Emit( x - v1x, y - v1y, z, UV0.X, UV1.Y, R, G, B, A, NULL );
            Emit( x + v0x, y + v0y, z, UV1.X, UV1.Y, R, G, B, A, NULL );
            Emit( x + v1x, y + v1y, z, UV1.X, UV0.Y, R, G, B, A, NULL );
        }
        return;
    }

    // 3D: the centre goes to view space; the corners are offset there and
    // projected with V2C alone, so the sprite faces the camera.
    const view* pView = eng_GetView();
    if( !pView )
        return;
    f32 VC[4];
    Xform( (const f32*)&pView->GetW2V(), Pos.GetX(), Pos.GetY(), Pos.GetZ(), VC );
    const f32* V2C = (const f32*)&pView->GetV2C();
    Emit( VC[0] + v0x, VC[1] + v0y, VC[2], UV0.X, UV0.Y, R, G, B, A, V2C );
    Emit( VC[0] + v1x, VC[1] + v1y, VC[2], UV0.X, UV1.Y, R, G, B, A, V2C );
    Emit( VC[0] - v0x, VC[1] - v0y, VC[2], UV1.X, UV1.Y, R, G, B, A, V2C );
    Emit( VC[0] - v1x, VC[1] - v1y, VC[2], UV1.X, UV0.Y, R, G, B, A, V2C );
}

void draw_Sprite( const vector3& Position, const vector2& WH, const xcolor& Color )
{
    SpriteQuad( Position, WH, vector2( 0.0f, 0.0f ), vector2( 1.0f, 1.0f ), Color, FALSE, 0.0f );
}

void draw_SpriteUV( const vector3& Position, const vector2& WH, const vector2& UV0, const vector2& UV1, const xcolor& Color )
{
    SpriteQuad( Position, WH, UV0, UV1, Color, FALSE, 0.0f );
}

void draw_SpriteUV( const vector3& Position, const vector2& WH, const vector2& UV0, const vector2& UV1, const xcolor& Color, radian Rotate )
{
    SpriteQuad( Position, WH, UV0, UV1, Color, TRUE, Rotate );
}

void draw_SpriteImmediate( const vector2& Position, const vector2& WH, const vector2& UV0, const vector2& UV1, const xcolor& Color )
{
    SpriteQuad( vector3( Position.X, Position.Y, 0.5f ), WH, UV0, UV1, Color, FALSE, 0.0f );
}

//------------------------------------------------------------------------------
//  Oriented quads and strands (camera-facing ribbons), as on the Xbox
//------------------------------------------------------------------------------

void draw_OrientedQuad( const vector3& Pos0, const vector3& Pos1, const vector2& UV0, const vector2& UV1,
                        const xcolor& Color0, const xcolor& Color1, f32 Radius0, f32 Radius1 )
{
    vector3 Dir = Pos1 - Pos0;
    Dir.Normalize();
    vector3 CrossDir = Dir.Cross( eng_GetView()->GetPosition() - Pos0 );
    CrossDir.Normalize();
    const vector3 Cross0 = CrossDir * Radius0;
    const vector3 Cross1 = CrossDir * Radius1;

    draw_Color( Color1 );
    draw_UV( UV1.X, UV1.Y );    draw_Vertex( Pos1 + Cross1 );
    draw_UV( UV1.X, UV0.Y );    draw_Vertex( Pos1 - Cross1 );
    draw_Color( Color0 );
    draw_UV( UV0.X, UV0.Y );    draw_Vertex( Pos0 - Cross0 );
    draw_UV( UV0.X, UV0.Y );    draw_Vertex( Pos0 - Cross0 );
    draw_UV( UV0.X, UV1.Y );    draw_Vertex( Pos0 + Cross0 );
    draw_Color( Color1 );
    draw_UV( UV1.X, UV1.Y );    draw_Vertex( Pos1 + Cross1 );
}

void draw_OrientedQuad( const vector3& Pos0, const vector3& Pos1, const vector2& UV0, const vector2& UV1,
                        const xcolor& Color0, const xcolor& Color1, f32 Radius )
{
    draw_OrientedQuad( Pos0, Pos1, UV0, UV1, Color0, Color1, Radius, Radius );
}

void draw_OrientedStrand( const vector3* pPosData, s32 NumPts, const vector2& UV0, const vector2& UV1,
                          const xcolor& Color0, const xcolor& Color1, f32 Radius )
{
    // Each segment as its own oriented quad. The Xbox averages the shared
    // edge between segments; TODO(vita R6) if the joins show.
    vector2 uv0 = UV0, uv1 = UV1;
    for( s32 i = 0; i < NumPts - 1; i++ )
    {
        draw_OrientedQuad( pPosData[i], pPosData[i+1], uv0, uv1, Color0, Color1, Radius, Radius );
        uv0.X  = uv1.X;
        uv1.X += UV1.X - UV0.X;
    }
}
