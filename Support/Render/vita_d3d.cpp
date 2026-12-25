//==============================================================================
//
//  vita_d3d.cpp -- Direct3D state to GXM at draw time (see vita_d3d.hpp)
//
//  Per draw:
//    1. programs   the vertex and pixel programs for the linked masks
//                  (vita_shader_mgr), the pixel one in the variant the
//                  Direct3D state needs; patched once per stream layout
//                  (vertex) and per blend (fragment), then reused.
//    2. state      depth, cull, viewport, textures with their stage states.
//    3. constants  each program's uniforms are the Xbox constant registers it
//                  reads (c<n>, c_m<n>, c_rel[96]): copied from the register
//                  files into the program's default uniform buffer.
//    4. streams    stream 0 is the display list's GPU copy; stream 1 the
//                  instance's baked colours, copied into a per-frame ring
//                  (the game's colour tables live in cached main memory).
//    5. sceGxmDraw, triangle list, 16-bit indices.
//
//==============================================================================

#include "x_files.hpp"
#include "Entropy.hpp"
#include "vita_d3d.hpp"
#include "vita_shader_mgr.hpp"
#include "Material.hpp"
#include "Entropy/Vita/vita_vram.hpp"
#include "Entropy/Vita/vita_private.hpp"
#include "vita_gxm.hpp"
#include "vita_log.hpp"

#include <psp2/gxm.h>
#include <psp2/kernel/processmgr.h>
#include <string.h>

vita_render_state           g_RenderState;
vita_texture_stage_state    g_TextureStageState;
vita_texture_stages         g_Texture;
static vita_d3d_device      s_Device;
vita_d3d_device*            g_pd3dDevice = &s_Device;
const view*                 g_pVitaJobView = NULL;

static f32  s_VC[192][4];       // vertex constants: c-96..c95 at [n + 96]
static f32  s_PC[22][4];        // pixel constants c0..c15, c16..c21 point lights
static u32  s_VCVersion = 1, s_PCVersion = 1;    // change with the constants
static u32  s_VSMask;
static u64  s_PSMask;
static s32  s_nPointLit;        // vita_d3d_SetPointLit: lights per pixel, 0 = per vertex; SetShaders clears it

//==============================================================================
//  State objects
//==============================================================================

void vita_render_state::Push( void )
{
    if( m_Depth < 4 )
        x_memcpy( m_Stack[m_Depth], m_V, sizeof(m_V) );
    m_Depth++;
}

void vita_render_state::Pop( void )
{
    ASSERT( m_Depth > 0 );
    m_Depth--;
    if( m_Depth < 4 )
        x_memcpy( m_V, m_Stack[m_Depth], sizeof(m_V) );
}

void vita_d3d_device::SetVertexShaderConstant( s32 Register, const void* pData, s32 Count )
{
    ASSERT( Register >= -96 && Register + Count <= 96 );
    x_memcpy( s_VC[Register + 96], pData, Count * 16 );
    s_VCVersion++;
}

void vita_d3d_device::SetPixelShaderConstant( s32 Register, const void* pData, s32 Count )
{
    ASSERT( Register >= 0 && Register + Count <= 22 );
    if( !memcmp( s_PC[Register], pData, Count * 16 ) )
        return;                         // often the same material again
    x_memcpy( s_PC[Register], pData, Count * 16 );
    s_PCVersion++;
}

s32 vram_GetSurface( const xbitmap& Bitmap )
{
    return Bitmap.GetVRAMID();
}

void vita_d3d_SetShaders( u32 VSMask, u64 PSMask )
{
    s_VSMask = VSMask;
    s_PSMask = PSMask;
    s_nPointLit = 0;
}

void vita_d3d_SetPointLit  ( s32 nLights ) { s_nPointLit = nLights; }
void vita_d3d_SetPointCount( s32 nLights ) { if( s_nPointLit ) s_nPointLit = nLights; }

// config.ini PointLightOne: 1 pieces with one light use the one-light program (default),
// 0 the three-light one always, 2 test: 16 frames each (frame & 16 = one-light), same picture.
s32 vita_config_Int( const char* pKey, s32 Default );    // vita_engine.cpp
static xbool UsePointOne( void )
{
    static s32 s_Mode = -1;
    if( s_Mode < 0 )
    {
        s_Mode = vita_config_Int( "PointLightOne", 1 );
        s_Mode = (s_Mode < 0 || s_Mode > 2) ? 1 : s_Mode;
#if !defined(X_RETAIL)
        vita_gxm_every_frame = (s_Mode == 2);
#endif
        vita_log( VB_GPU, "point lights: PointLightOne = %d (1 one-light shader where it fits, 0 never, 2 test: on while frame & 16)", (int)s_Mode );
    }
    return (s_Mode == 2) ? (vita_gxm_frame_number() & 16) != 0 : s_Mode != 0;
}

//==============================================================================
//  Programs: what each one reads, and its patched forms
//==============================================================================

enum
{
    MAX_PROGRAMS    = 1024,     // vertex + fragment programs seen
    MAX_PATCHED     = 2048,     // patched fragment programs (program, vertex program, blend)
    MAX_UNIFORMS    = 48,       // constant registers one program reads
    MAX_COPIES      = 16,       // runs of neighbouring registers one program reads
};

struct uniform_ref
{
    const SceGxmProgramParameter*   pParam;
    s16                             Reg;        // first register (vertex: -96..95, pixel: 0..21)
    s16                             Count;      // registers (c_rel: 96)
};

struct uniform_copy
{
    s16                             Reg;        // first register
    s16                             Count;      // registers
    u32                             Off;        // 32-bit words into the default uniform buffer
};

struct program_info
{
    const SceGxmProgram*    pProgram;
    SceGxmShaderPatcherId   Id;
    uniform_ref             Uniform[MAX_UNIFORMS];
    s32                     nUniforms;
    uniform_copy            Copy[MAX_COPIES];   // the same as plain copies; none: library calls (MakeCopies)
    s32                     nCopies;
    const SceGxmProgramParameter* pBlendConst;  // pixel: xBlendConst
    u32                     Samplers;           // pixel: bit n = TEXUNITn sampled
    s32                     AttrReg[4];         // vertex: resource index of in_v0..3, -1 if not read
    SceGxmVertexProgram*    pPatched[2];        // vertex: without / with a colour stream
};

struct patched_fp
{
    const SceGxmProgram*    pFP;
    const SceGxmProgram*    pVP;
    u32                     Blend;
    SceGxmFragmentProgram*  pPatched;
};

static program_info s_Prog[MAX_PROGRAMS];
static s32          s_nProg;
static patched_fp   s_FP[MAX_PATCHED];
static s32          s_nFP;

// The constants as plain copies into the default uniform buffer: neighbouring registers
// merge into one run. Checked once per program against sceGxmSetUniformDataF on scratch
// memory; any difference keeps the library calls for that program.
static void MakeCopies( program_info& I )
{
    static f32 s_A[2048], s_B[2048];
    static f32 s_Src[192][4];
    I.nCopies = 0;
    const u32 Words = sceGxmProgramGetDefaultUniformBufferSize( I.pProgram ) / 4;
    if( !I.nUniforms || Words > 1024 )
        return;
    for( s32 r = 0; r < 192; r++ )
        for( s32 c = 0; c < 4; c++ )
            s_Src[r][c] = (f32)(r * 4 + c + 1);

    uniform_copy Copy[MAX_UNIFORMS];
    s32 n = 0;
    for( s32 i = 0; i < I.nUniforms; i++ )
    {
        const uniform_ref& U = I.Uniform[i];
        const u32 Off = sceGxmProgramParameterGetResourceIndex( U.pParam );
        if( Off + 4u * U.Count > Words )
            return;
        s32 j = n++;                                    // insert, sorted by offset
        for( ; j > 0 && Copy[j-1].Off > Off; j-- )
            Copy[j] = Copy[j-1];
        Copy[j].Reg = U.Reg;  Copy[j].Count = U.Count;  Copy[j].Off = Off;
    }
    s32 m = 0;
    for( s32 i = 1; i < n; i++ )
    {
        if( Copy[i].Off == Copy[m].Off + 4u * Copy[m].Count && Copy[i].Reg == Copy[m].Reg + Copy[m].Count )
            Copy[m].Count = (s16)(Copy[m].Count + Copy[i].Count);
        else
            Copy[++m] = Copy[i];
    }
    n = m + 1;
    if( n > MAX_COPIES )
        return;

    memset( s_A, 0, sizeof(s_A) );
    memset( s_B, 0, sizeof(s_B) );
    for( s32 i = 0; i < I.nUniforms; i++ )
        sceGxmSetUniformDataF( s_A, I.Uniform[i].pParam, 0, 4 * I.Uniform[i].Count, s_Src[I.Uniform[i].Reg + 96] );
    for( s32 i = 0; i < n; i++ )
        memcpy( s_B + Copy[i].Off, s_Src[Copy[i].Reg + 96], Copy[i].Count * 16 );
    if( memcmp( s_A, s_B, sizeof(s_A) ) )
    {
        vita_log( VB_INFO, "d3d: a program's constants cannot be copied directly (%d uniforms, %u words): library calls kept",
                  (int)I.nUniforms, Words );
        return;
    }
    memcpy( I.Copy, Copy, n * sizeof(Copy[0]) );
    I.nCopies = n;
}

static program_info* GetInfo( const SceGxmProgram* pProgram )
{
    for( s32 i = 0; i < s_nProg; i++ )
        if( s_Prog[i].pProgram == pProgram )
            return &s_Prog[i];
    if( s_nProg == MAX_PROGRAMS )
    {
        vita_log( VB_INFO, "d3d: more than %d programs in use; draws with new ones are dropped", MAX_PROGRAMS );
        return NULL;
    }
    program_info& I = s_Prog[s_nProg];
    x_memset( &I, 0, sizeof(I) );
    I.pProgram = pProgram;
    if( sceGxmShaderPatcherRegisterProgram( vita_gxm_patcher(), pProgram, &I.Id ) < 0 )
    {
        vita_log( VB_INFO, "d3d: registering a program with the shader patcher failed" );
        return NULL;
    }
    for( s32 i = 0; i < 4; i++ )
        I.AttrReg[i] = -1;

    const u32 n = sceGxmProgramGetParameterCount( pProgram );
    for( u32 i = 0; i < n; i++ )
    {
        const SceGxmProgramParameter* p = sceGxmProgramGetParameter( pProgram, i );
        const char* pName = sceGxmProgramParameterGetName( p );
        switch( sceGxmProgramParameterGetCategory( p ) )
        {
            case SCE_GXM_PARAMETER_CATEGORY_ATTRIBUTE:
                if( !x_strncmp( pName, "in_v", 4 ) && pName[4] >= '0' && pName[4] <= '3' )
                    I.AttrReg[pName[4] - '0'] = (s32)sceGxmProgramParameterGetResourceIndex( p );
                break;
            case SCE_GXM_PARAMETER_CATEGORY_SAMPLER:
                I.Samplers |= 1u << sceGxmProgramParameterGetResourceIndex( p );
                break;
            case SCE_GXM_PARAMETER_CATEGORY_UNIFORM:
            {
                uniform_ref U = { p, 0, 1 };
                if( !x_strcmp( pName, "xBlendConst" ) )         { I.pBlendConst = p; continue; }
                else if( !x_strcmp( pName, "c_rel" ) )          { U.Reg = 0; U.Count = 96; }
                else if( !x_strncmp( pName, "c_m", 3 ) )        U.Reg = (s16)-x_atoi( pName + 3 );
                else if( pName[0] == 'c' )                      U.Reg = (s16)x_atoi( pName + 1 );
                else
                {
                    vita_log( VB_INFO, "d3d: program uniform %s is not a constant register: left unset", pName );
                    continue;
                }
                if( I.nUniforms < MAX_UNIFORMS )
                    I.Uniform[I.nUniforms++] = U;
                break;
            }
            default:
                break;
        }
    }
    MakeCopies( I );
    s_nProg++;
    return &I;
}

// Rigid stream layout (shader_mgr.inl's declaration, as vita_Render.cpp copies it).
static SceGxmVertexProgram* PatchedVP( program_info& I, xbool bColours, xbool bSkin )
{
    // a skinned program only ever draws skinned vertices, with no colour stream
    SceGxmVertexProgram*& p = I.pPatched[(bColours && !bSkin) ? 1 : 0];
    if( p )
        return p;
    static const struct { u8 Stream, Offset, Format, Count; } s_Layout[4] =
    {
        { 0,  0, SCE_GXM_ATTRIBUTE_FORMAT_F32, 3 },     // v0 position
        { 0, 12, SCE_GXM_ATTRIBUTE_FORMAT_S8N, 4 },     // v1 normal
        { 0, 16, SCE_GXM_ATTRIBUTE_FORMAT_F32, 2 },     // v2 uv
        { 1,  0, SCE_GXM_ATTRIBUTE_FORMAT_U8N, 4 },     // v3 colour (B,G,R,A bytes; the program swaps)
    };
    static const struct { u8 Stream, Offset, Format, Count; } s_SkinLayout[4] =
    {
        { 0,  0, SCE_GXM_ATTRIBUTE_FORMAT_F32, 3 },     // v0 position
        { 0, 12, SCE_GXM_ATTRIBUTE_FORMAT_S8N, 4 },     // v1 normal
        { 0, 16, SCE_GXM_ATTRIBUTE_FORMAT_F32, 4 },     // v2 uv, weights
        { 0, 32, SCE_GXM_ATTRIBUTE_FORMAT_F32, 2 },     // v3 palette slots
    };
    SceGxmVertexAttribute Attr[4];
    s32 nAttr = 0;
    for( s32 i = 0; i < 4; i++ )
    {
        if( I.AttrReg[i] < 0 )
            continue;
        Attr[nAttr].streamIndex    = bSkin ? s_SkinLayout[i].Stream : s_Layout[i].Stream;
        Attr[nAttr].offset         = bSkin ? s_SkinLayout[i].Offset : s_Layout[i].Offset;
        Attr[nAttr].format         = bSkin ? s_SkinLayout[i].Format : s_Layout[i].Format;
        Attr[nAttr].componentCount = bSkin ? s_SkinLayout[i].Count  : s_Layout[i].Count;
        Attr[nAttr].regIndex       = (u16)I.AttrReg[i];
        nAttr++;
    }
    SceGxmVertexStream Stream[2];
    Stream[0].stride      = bSkin ? sizeof(vita_skin_vert) : sizeof(vita_rigid_vert);
    Stream[0].indexSource = SCE_GXM_INDEX_SOURCE_INDEX_16BIT;
    Stream[1].stride      = bColours ? 4 : 0;       // 0: every vertex reads s_pNoColour
    Stream[1].indexSource = SCE_GXM_INDEX_SOURCE_INDEX_16BIT;
    int r = sceGxmShaderPatcherCreateVertexProgram( vita_gxm_patcher(), I.Id, Attr, nAttr, Stream, 2, &p );
    if( r < 0 )
    {
        vita_log( VB_INFO, "d3d: patching a vertex program (colour stream %d) failed (0x%08X)", bColours, (unsigned)r );
        p = NULL;
    }
    return p;
}

//------------------------------------------------------------------------------
//  Blending
//------------------------------------------------------------------------------

static SceGxmBlendFactor GxmFactor( u32 D3D )
{
    switch( D3D )
    {
        case D3DBLEND_ZERO:             return SCE_GXM_BLEND_FACTOR_ZERO;
        case D3DBLEND_ONE:              return SCE_GXM_BLEND_FACTOR_ONE;
        case D3DBLEND_SRCCOLOR:         return SCE_GXM_BLEND_FACTOR_SRC_COLOR;
        case D3DBLEND_INVSRCCOLOR:      return SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case D3DBLEND_SRCALPHA:         return SCE_GXM_BLEND_FACTOR_SRC_ALPHA;
        case D3DBLEND_INVSRCALPHA:      return SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case D3DBLEND_DESTALPHA:        return SCE_GXM_BLEND_FACTOR_DST_ALPHA;
        case D3DBLEND_INVDESTALPHA:     return SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case D3DBLEND_DESTCOLOR:        return SCE_GXM_BLEND_FACTOR_DST_COLOR;
        case D3DBLEND_INVDESTCOLOR:     return SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case D3DBLEND_SRCALPHASAT:      return SCE_GXM_BLEND_FACTOR_SRC_ALPHA_SATURATE;
        // the constant is in the source alpha (PS_CONST_ALPHA variant)
        case D3DBLEND_CONSTANTALPHA:    return SCE_GXM_BLEND_FACTOR_SRC_ALPHA;
        case D3DBLEND_INVCONSTANTALPHA: return SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    }
    static xbool s_Logged = FALSE;
    if( !s_Logged )
    {
        s_Logged = TRUE;
        vita_log( VB_INFO, "d3d: blend factor %u has no GXM equivalent: drawn as ONE", D3D );
    }
    return SCE_GXM_BLEND_FACTOR_ONE;
}

static SceGxmBlendFunc GxmFunc( u32 D3D )
{
    switch( D3D )
    {
        case D3DBLENDOP_SUBTRACT:       return SCE_GXM_BLEND_FUNC_SUBTRACT;
        case D3DBLENDOP_REVSUBTRACT:    return SCE_GXM_BLEND_FUNC_REVERSE_SUBTRACT;
        case D3DBLENDOP_MIN:            return SCE_GXM_BLEND_FUNC_MIN;
        case D3DBLENDOP_MAX:            return SCE_GXM_BLEND_FUNC_MAX;
        default:                        return SCE_GXM_BLEND_FUNC_ADD;
    }
}

// R8d glow mask (the display frame's alpha). The Xbox's Z-prime pass leaves only the front
// surface to write it; the Vita has none, so an opaque draw without alpha writes sets the
// mask to 0: a glow drawn earlier behind it must not shine through.
xbool g_bVitaKeepDestAlpha = FALSE;
#define BLEND_KEY_CLEAR_ALPHA (1u << 16)

// Blend state as one key: enable 1, source 4, destination 4, op 3, colour mask 4 bits, clear alpha 1.
static u32 BlendKey( void )
{
    const u32 Mask = g_RenderState.Get( D3DRS_COLORWRITEENABLE ) & 15;
    if( !g_RenderState.Get( D3DRS_ALPHABLENDENABLE ) )
    {
        const u32 RGB = D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE;
        if( Mask == (RGB & 15) && !g_bVitaKeepDestAlpha && !vita_gxm_in_target() )
            return (Mask << 12) | BLEND_KEY_CLEAR_ALPHA;
        return Mask << 12;
    }
    return 1u | ((g_RenderState.Get( D3DRS_SRCBLEND ) & 15) << 1) | ((g_RenderState.Get( D3DRS_DESTBLEND ) & 15) << 5)
              | ((g_RenderState.Get( D3DRS_BLENDOP ) & 7) << 9) | (Mask << 12);
}

static SceGxmFragmentProgram* PatchedFP( program_info& F, const SceGxmProgram* pVP, u32 Blend )
{
    for( s32 i = 0; i < s_nFP; i++ )
        if( s_FP[i].pFP == F.pProgram && s_FP[i].pVP == pVP && s_FP[i].Blend == Blend )
            return s_FP[i].pPatched;
    if( s_nFP == MAX_PATCHED )
    {
        vita_log( VB_INFO, "d3d: more than %d patched fragment programs; draws needing new ones are dropped", MAX_PATCHED );
        return NULL;
    }

    // colour write mask, bit by bit (the two APIs order the channels differently)
    const u32 D3DMask = (Blend >> 12) & 15;
    u8 Mask = 0;
    if( D3DMask & D3DCOLORWRITEENABLE_RED   ) Mask |= SCE_GXM_COLOR_MASK_R;
    if( D3DMask & D3DCOLORWRITEENABLE_GREEN ) Mask |= SCE_GXM_COLOR_MASK_G;
    if( D3DMask & D3DCOLORWRITEENABLE_BLUE  ) Mask |= SCE_GXM_COLOR_MASK_B;
    if( D3DMask & D3DCOLORWRITEENABLE_ALPHA ) Mask |= SCE_GXM_COLOR_MASK_A;

    SceGxmBlendInfo Info;
    x_memset( &Info, 0, sizeof(Info) );
    Info.colorMask = (SceGxmColorMask)Mask;
    if( Blend & 1 )
    {
        Info.colorFunc = Info.alphaFunc = GxmFunc( (Blend >> 9) & 7 );
        Info.colorSrc  = Info.alphaSrc  = GxmFactor( (Blend >> 1) & 15 );
        Info.colorDst  = Info.alphaDst  = GxmFactor( (Blend >> 5) & 15 );
    }
    else
    {
        Info.colorFunc = Info.alphaFunc = SCE_GXM_BLEND_FUNC_NONE;
        Info.colorSrc  = Info.alphaSrc  = SCE_GXM_BLEND_FACTOR_ONE;
        Info.colorDst  = Info.alphaDst  = SCE_GXM_BLEND_FACTOR_ZERO;
    }
    if( Blend & BLEND_KEY_CLEAR_ALPHA )
    {
        Info.colorMask = SCE_GXM_COLOR_MASK_ALL;
        Info.colorFunc = Info.alphaFunc = SCE_GXM_BLEND_FUNC_ADD;
        Info.alphaSrc  = SCE_GXM_BLEND_FACTOR_ZERO;     // colour: source, alpha: 0
    }
    const xbool bPlain = !(Blend & 1) && (D3DMask == 15);
    SceGxmFragmentProgram* p = NULL;
    int r = sceGxmShaderPatcherCreateFragmentProgram( vita_gxm_patcher(), F.Id, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                      vita_gxm_msaa(), bPlain ? NULL : &Info, pVP, &p );
    if( r < 0 )
    {
        vita_log( VB_INFO, "d3d: patching a fragment program (blend key 0x%04X) failed (0x%08X)", Blend, (unsigned)r );
        p = NULL;
    }
    s_FP[s_nFP].pFP      = F.pProgram;
    s_FP[s_nFP].pVP      = pVP;
    s_FP[s_nFP].Blend    = Blend;
    s_FP[s_nFP].pPatched = p;
    s_nFP++;
    return p;
}

//==============================================================================
//  Per-frame buffers: the colour ring, and the stand-ins
//==============================================================================

enum
{
    RING_SLOTS = 3,                     // frames the GPU may still be reading
    RING_BYTES = 1024 * 1024,           // baked colours per frame
};

static u8*          s_pRing[RING_SLOTS];
static u32          s_RingFrame, s_RingUsed;
static s32          s_RingSlot;
static u32*         s_pNoColour;        // stream 1 when an instance has no colours
static SceGxmTexture s_White;           // a sampled stage with no texture
static xbool        s_bInit, s_bReady;

struct d3d_stats
{
    u32         Draws, SkinDraws, DepthDraws, Tris, Dropped, NoTexture, ColourBytes, SetupMisses;
    u32         PointDraws, PointWaiting, PointBy[3], PointOne;       // point lights per pixel; per vertex until the program is ready
    u32         Textures, TexturesSent, PixelConsts, PixelConstsSent;
    u32         TimedDraws;
    SceInt64    SubmitUS;               // of the timed draws only
};
static d3d_stats    s_Stats;
static SceInt64     s_StatsT0;
static xbool        s_bTiming;          // dev: two clock reads per draw cost about 1.4 us
void vita_d3d_SetTiming( xbool bOn ) { s_bTiming = bOn; }
u32 vita_d3d_SubmitUS( void ) { return (u32)s_Stats.SubmitUS; }
static u32          s_StatsFrames;

static void LazyInit( void )
{
    if( s_bInit )
        return;
    s_bInit = TRUE;
    if( !vita_gxm_context() )
        return;
    for( s32 i = 0; i < RING_SLOTS; i++ )
        if( !(s_pRing[i] = (u8*)vita_gxm_alloc_lpddr( RING_BYTES, "d3d_colour_ring" )) )
            return;
    // 8x8 white (GXM linear textures: rows of at least 8 texels), and the no-colours colour
    u8* p = (u8*)vita_gxm_alloc_lpddr( 4096, "d3d_white" );
    if( !p )
        return;
    x_memset( p, 0xFF, 256 );
    // An instance without colours is lit at 0.25 (SetupLighting, VS0021), but near a dynamic
    // light VS0003 takes its place: light + this colour + 0.05 (c-50). 0x33 = 0.20 makes the
    // same 0.25, so the light only adds. With 0 a dropped ammo box went dark at every flash.
    s_pNoColour = (u32*)(p + 256);
    *s_pNoColour = 0x00333333;
    sceGxmTextureInitLinear( &s_White, p, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, 8, 8, 0 );
    s_bReady   = TRUE;
    s_StatsT0  = sceKernelGetProcessTimeWide();
    vita_log( VB_INFO, "d3d: rigid draw path up: %d x %d KiB colour ring", RING_SLOTS, RING_BYTES >> 10 );
}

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
                vita_log( VB_GPU, "d3d: waited %u us for the GPU to finish frame %u before reusing its colour ring slot",
                          Waited, Frame - RING_SLOTS );
        }
    }
    Bytes = (Bytes + 15) & ~15u;
    if( s_RingUsed + Bytes > RING_BYTES )
        return NULL;
    void* p = s_pRing[s_RingSlot] + s_RingUsed;
    s_RingUsed += Bytes;
    return p;
}

//==============================================================================
//  Draw
//==============================================================================

static SceGxmTextureAddrMode GxmAddr( u32 D3D )
{
    switch( D3D )
    {
        case D3DTADDRESS_CLAMP:     return SCE_GXM_TEXTURE_ADDR_CLAMP;
        case D3DTADDRESS_MIRROR:    return SCE_GXM_TEXTURE_ADDR_MIRROR;
        default:                    return SCE_GXM_TEXTURE_ADDR_REPEAT;
    }
}

static SceGxmTextureFilter GxmFilter( u32 D3D )
{
    return (D3D == D3DTEXF_POINT) ? SCE_GXM_TEXTURE_FILTER_POINT : SCE_GXM_TEXTURE_FILTER_LINEAR;
}

static SceGxmDepthFunc GxmDepth( u32 D3D )
{
    switch( D3D )
    {
        case D3DCMP_NEVER:          return SCE_GXM_DEPTH_FUNC_NEVER;
        case D3DCMP_LESS:           return SCE_GXM_DEPTH_FUNC_LESS;
        case D3DCMP_EQUAL:          return SCE_GXM_DEPTH_FUNC_EQUAL;
        case D3DCMP_GREATER:        return SCE_GXM_DEPTH_FUNC_GREATER;
        case D3DCMP_NOTEQUAL:       return SCE_GXM_DEPTH_FUNC_NOT_EQUAL;
        case D3DCMP_GREATEREQUAL:   return SCE_GXM_DEPTH_FUNC_GREATER_EQUAL;
        case D3DCMP_ALWAYS:         return SCE_GXM_DEPTH_FUNC_ALWAYS;
        default:                    return SCE_GXM_DEPTH_FUNC_LESS_EQUAL;
    }
}

// The view's viewport, as the draw layer sets it for 3D (vita_draw.cpp).
static s32 s_TargetRect[4];             // x, y, w, h; w = 0: the view's viewport

void vita_d3d_SetTargetRect( s32 X, s32 Y, s32 W, s32 H )
{
    s_TargetRect[0] = X;  s_TargetRect[1] = Y;  s_TargetRect[2] = W;  s_TargetRect[3] = H;
}

// What the last draw left on the GXM context.
struct last_texture                     // compared as bytes: only 32-bit fields
{
    SceGxmTexture   Src;
    u32             Filter, Address, bBias, Bias;
};
struct last_state
{
    u32                     Epoch;      // vita_gxm_state_epoch then
    SceGxmVertexProgram*    pVP;
    SceGxmFragmentProgram*  pFP;
    u32                     ZFunc, ZWrite, Cull;
    s32                     View[7];    // SetViewport's inputs
    u32                     TexValid;   // bit n = Tex[n] is on stage n
    last_texture            Tex[4];
    u32                     VCVersion, PCVersion, BlendColor;
    const void*             pStream0;
    const void*             pStream1;
};
static last_state   s_Last;
static xbool        s_bStateCache = TRUE;
void vita_d3d_SetStateCache( xbool bOn ) { s_bStateCache = bOn; }

static void SetViewport( SceGxmContext* pCtx, xbool bAll )
{
    s32 V[7] = { s_TargetRect[0], s_TargetRect[1], s_TargetRect[2], s_TargetRect[3], 1, 0, 0 };
    if( !s_TargetRect[2] )
    {
        V[0] = 0;  V[1] = 0;  V[2] = (s32)g_PhysW;  V[3] = (s32)g_PhysH;  V[4] = 0;
        const view* pView = vita_RenderView();
        if( pView )
            pView->GetViewport( V[0], V[1], V[2], V[3] );
        int SurfW, SurfH;               // R7: the screen or a render target
        vita_gxm_surface_size( &SurfW, &SurfH );
        V[5] = SurfW;  V[6] = SurfH;
    }
    if( !bAll && !memcmp( V, s_Last.View, sizeof(V) ) )
        return;
    memcpy( s_Last.View, V, sizeof(V) );

    if( V[4] )
    {
        const s32 X = V[0], Y = V[1], W = V[2], H = V[3];
        sceGxmSetViewport( pCtx, X + W * 0.5f, W * 0.5f, Y + H * 0.5f, -H * 0.5f, 0.0f, 1.0f );
        sceGxmSetRegionClip( pCtx, SCE_GXM_REGION_CLIP_OUTSIDE, X, Y, X + W - 1, Y + H - 1 );
        return;
    }
    const f32 sx = (f32)VITA_SCREEN_W / (f32)g_PhysW;
    const f32 sy = (f32)VITA_SCREEN_H / (f32)g_PhysH;
    const f32 L = V[0] * sx, R = V[2] * sx, T = V[1] * sy, B = V[3] * sy;
    sceGxmSetViewport( pCtx, (L + R) * 0.5f, (R - L) * 0.5f, (T + B) * 0.5f, -(B - T) * 0.5f, 0.0f, 1.0f );
    const s32 cx0 = MAX( 0, (s32)L ), cy0 = MAX( 0, (s32)T );
    const s32 cx1 = MIN( V[5], (s32)(R + 0.5f) ) - 1, cy1 = MIN( V[6], (s32)(B + 0.5f) ) - 1;
    sceGxmSetRegionClip( pCtx, SCE_GXM_REGION_CLIP_OUTSIDE, cx0, cy0, MAX( cx0, cx1 ), MAX( cy0, cy1 ) );
}

static void SetUniforms( const program_info& I, void* pBuffer, xbool bPixel )
{
    if( s_bStateCache && I.nCopies )
    {
        for( s32 i = 0; i < I.nCopies; i++ )
        {
            const uniform_copy& C = I.Copy[i];
            memcpy( (f32*)pBuffer + C.Off, bPixel ? s_PC[C.Reg] : s_VC[C.Reg + 96], C.Count * 16 );
        }
        return;
    }
    for( s32 i = 0; i < I.nUniforms; i++ )
    {
        const uniform_ref& U = I.Uniform[i];
        const f32* pSrc = bPixel ? s_PC[U.Reg] : s_VC[U.Reg + 96];
        sceGxmSetUniformDataF( pBuffer, U.pParam, 0, 4 * U.Count, pSrc );
    }
}

static void Drop( const char* pWhy )
{
    s_Stats.Dropped++;
    static u32 s_LoggedFrame;
    const u32 Frame = vita_gxm_frame_number();
    if( Frame - s_LoggedFrame > 300 || !s_LoggedFrame )
    {
        s_LoggedFrame = Frame;
        vita_log( VB_INFO, "d3d: draw dropped: %s (VS 0x%08X, PS 0x%08X%08X)", pWhy, s_VSMask,
                  (u32)(s_PSMask >> 32), (u32)s_PSMask );
    }
}

//==============================================================================
//  Draw-setup cache: everything that picks the programs for a draw (masks,
//  pixel variant, blend state, colour stream) -> the patched programs. Open
//  addressing with linear probing; one probe on a hit, so the linear searches
//  in vita_shader_GetVS/GetPS, GetInfo and PatchedFP run only on a miss.
//==============================================================================

enum { SETUP_SLOTS = 2048, SETUP_MAX = SETUP_SLOTS * 3 / 4 };

struct draw_setup
{
    u64                     PSMask;
    u32                     VSMask;
    u32                     Variant;
    u32                     Blend;
    u32                     bColourIn;          // 1 = the instance has colours (2 marks a used slot)
    program_info*           pV;
    program_info*           pF;                 // NULL: depth only (DepthOnlyBegin)
    SceGxmVertexProgram*    pVP;
    SceGxmFragmentProgram*  pFP;
};

static draw_setup s_Setup[SETUP_SLOTS];
static s32        s_nSetup;

static u32 SetupHash( u64 PSMask, u32 VSMask, u32 Variant, u32 Blend, u32 bColourIn )
{
    u64 h = PSMask ^ ((u64)VSMask << 32 | Variant) * 0x9E3779B97F4A7C15ull;
    h ^= ((u64)Blend << 1 | bColourIn) * 0xC2B2AE3D27D4EB4Full;
    h ^= h >> 29;
    h *= 0xBF58476D1CE4E5B9ull;
    h ^= h >> 32;
    return (u32)h & (SETUP_SLOTS - 1);
}

//==============================================================================
//  Pixel pick (dev builds)
//==============================================================================

s32 vita_config_Int( const char* pKey, s32 Default );    // vita_engine.cpp

static s32          s_PickX = -2, s_PickY;              // -2: not read yet, -1: off
static xbool        s_bPickFrame;
static u32          s_PickFrameNo, s_PickDraw, s_PickHits;
static SceInt64     s_PickLastUS;
static const char*  s_pPickMesh;
static const char*  s_pPickTex;
static s32          s_PickMat, s_PickPass;

xbool vita_d3d_PickActive( void ) { return s_bPickFrame; }

void vita_d3d_SetPickTag( const char* pMesh, const char* pTexture, s32 MaterialType, s32 Pass )
{
    s_pPickMesh = pMesh;  s_pPickTex = pTexture;  s_PickMat = MaterialType;  s_PickPass = Pass;
}

static void PickReset( void );
static void PickReport( void );

static void PickBeginDraw( void )
{
#if !defined(X_RETAIL)
    if( s_PickX == -2 )
    {
        s_PickX = vita_config_Int( "PickX", -1 );
        s_PickY = vita_config_Int( "PickY", -1 );
        if( s_PickX >= 0 && s_PickY >= 0 )
            vita_log( VB_INFO, "d3d pick: every 2 s, thin bright pixels of the last frame are tested against the next frame's geometry and classified as gaps or thin surfaces" );
        else
            s_PickX = -1;
    }
    if( s_PickX < 0 )
        return;
    const u32 Frame = vita_gxm_frame_number();
    if( Frame == s_PickFrameNo )
        return;
    // a new frame: close the last pick frame, maybe open this one
    if( s_bPickFrame )
    {
        PickReport();
    }
    s_PickFrameNo = Frame;
    s_bPickFrame  = FALSE;
    const SceInt64 Now = sceKernelGetProcessTimeWide();
    if( Now - s_PickLastUS >= 2000000 )
    {
        s_PickLastUS = Now;
        s_bPickFrame = TRUE;
        s_PickDraw = s_PickHits = 0;
        PickReset();
    }
#endif
}

// Seam pick, every 2 s, in two steps (a CPU depth map of the whole screen
// cost seconds a scan: a slideshow):
//  1. PickReset reads back the last finished frame and collects up to
//     PICK_CANDS thin bright pixels (at least 110 bright and 50 brighter than
//     the pixels 2 away on both sides, across rows or across columns), and for each
//     5 probe points: the pixel and its 4 neighbours.
//  2. During the next frame, each depth-writing triangle is tested only at the
//     probes inside its screen bounds (the shaders' transform, VS0000: clip =
//     c92*x + c93*y + c94*z + c95, and SetViewport's mapping), keeping the
//     nearest draw and triangle per probe.
// PickReport then reads that frame back; candidates still thin and bright
// there are classified:
//   gap   - the draw at the pixel is farther than the draws on both sides:
//           a hole between meshes showing what is behind them
//   thin  - as near as a side: a thin bright surface
// and tallied by (side, middle, side, kind, direction); the tally is logged
// every 5 scans and each new combination once with its world triangles.
enum { PICK_DRAWS = 1024, PICK_KEYS = 48, PICK_CANDS = 400, PICK_PROBES = PICK_CANDS * 5,
       PICK_TILE = 16, PICK_TX = (VITA_SCREEN_W + PICK_TILE - 1) / PICK_TILE, PICK_TY = (VITA_SCREEN_H + PICK_TILE - 1) / PICK_TILE };
struct pick_draw { const char* pMesh; const char* pTex; s16 Mat, Pass; f32 L2W[16]; const vita_rigid_vert* pV; const u16* pI; };
struct pick_key  { const char* pA; const char* pMid; const char* pB; s8 Gap, Across; u32 Count; s16 X, Y; };
static pick_draw s_PickInfo[PICK_DRAWS];
static s32       s_nPickCands;
static s16       s_CandX[PICK_CANDS], s_CandY[PICK_CANDS];
static s16       s_ProbeX[PICK_PROBES], s_ProbeY[PICK_PROBES];   // probe c*5+0 centre, +1 up, +2 down, +3 left, +4 right
static f32       s_ProbeZ[PICK_PROBES];
static s16       s_ProbeId[PICK_PROBES];
static s32       s_ProbeTri[PICK_PROBES];
static u16       s_TileStart[PICK_TX * PICK_TY + 1];             // probes sorted by tile
static u16       s_TileProbe[PICK_PROBES];
static pick_key  s_PickKey[PICK_KEYS];
static s32       s_nPickKeys;
static u32       s_PickScans, s_PickVerified;

static f32 PickLum( u32 ABGR ) { return 0.3f * (ABGR & 0xFF) + 0.59f * ((ABGR >> 8) & 0xFF) + 0.11f * ((ABGR >> 16) & 0xFF); }

// 0: not thin, 1: line across rows (horizontal), 2: across columns (vertical), 3: both
static s32 PickThin( const u32* pFB, s32 x, s32 y )
{
    // Relative test: at least 110 bright and 50 brighter than the pixels 2
    // away on both sides, so pale lines on mid-grey count too.
    const s32 W = VITA_SCREEN_W, Pix = y * W + x;
    const f32 L = PickLum( pFB[Pix] );
    if( L < 110.0f )
        return 0;
    const f32 Lim = L - 50.0f;
    s32 r = 0;
    if( PickLum( pFB[Pix - 2 * W] ) <= Lim && PickLum( pFB[Pix + 2 * W] ) <= Lim ) r |= 1;
    if( PickLum( pFB[Pix - 2] )     <= Lim && PickLum( pFB[Pix + 2] )     <= Lim ) r |= 2;
    return r;
}

static void PickReset( void )
{
    s_nPickCands = 0;
    const u32* pFB = vita_gxm_last_frame_pixels();
    if( !pFB )
        return;
    // spread the candidates: a row stride so one long line cannot fill the list
    for( s32 y = 2; y < VITA_SCREEN_H - 2 && s_nPickCands < PICK_CANDS; y++ )
        for( s32 x = 2; x < VITA_SCREEN_W - 2 && s_nPickCands < PICK_CANDS; x += 3 )
            if( PickThin( pFB, x, y ) )
            {
                s_CandX[s_nPickCands] = (s16)x;  s_CandY[s_nPickCands] = (s16)y;  s_nPickCands++;
            }
    static const s8 DX[5] = { 0, 0, 0, -1, 1 }, DY[5] = { 0, -1, 1, 0, 0 };
    u32 Count[PICK_TX * PICK_TY];
    x_memset( Count, 0, sizeof(Count) );
    const s32 nProbes = s_nPickCands * 5;
    for( s32 i = 0; i < nProbes; i++ )
    {
        s_ProbeX[i] = (s16)(s_CandX[i / 5] + DX[i % 5]);  s_ProbeY[i] = (s16)(s_CandY[i / 5] + DY[i % 5]);
        s_ProbeZ[i] = 2.0f;  s_ProbeId[i] = -1;
        Count[ (s_ProbeY[i] / PICK_TILE) * PICK_TX + s_ProbeX[i] / PICK_TILE ]++;
    }
    s_TileStart[0] = 0;
    for( s32 t = 0; t < PICK_TX * PICK_TY; t++ )
        s_TileStart[t + 1] = (u16)(s_TileStart[t] + Count[t]);
    for( s32 i = 0; i < nProbes; i++ )
    {
        const s32 t = (s_ProbeY[i] / PICK_TILE) * PICK_TX + s_ProbeX[i] / PICK_TILE;
        s_TileProbe[ s_TileStart[t + 1] - Count[t]-- ] = (u16)i;
    }
}

static const char* PickName( s32 Id ) { return (Id >= 0 && s_PickInfo[Id].pMesh) ? s_PickInfo[Id].pMesh : "(nothing)"; }

static void PickLogTri( const char* pWhat, s32 Probe )
{
    const s32 Id = s_ProbeId[Probe];
    if( Id < 0 )
        return;
    const pick_draw& D = s_PickInfo[Id];
    const s32 t = s_ProbeTri[Probe];
    f32 W[3][3];
    for( s32 k = 0; k < 3; k++ )
    {
        const f32* P = D.pV[ D.pI[t + k] ].Pos;
        for( s32 a = 0; a < 3; a++ )
            W[k][a] = D.L2W[0 * 4 + a] * P[0] + D.L2W[1 * 4 + a] * P[1] + D.L2W[2 * 4 + a] * P[2] + D.L2W[3 * 4 + a];
    }
    vita_log( VB_INFO, "d3d pick:   %s '%s' texture '%s' material %d depth %.6f world (%.2f %.2f %.2f) (%.2f %.2f %.2f) (%.2f %.2f %.2f)",
              pWhat, PickName( Id ), D.pTex ? D.pTex : "?", (int)D.Mat, s_ProbeZ[Probe],
              W[0][0], W[0][1], W[0][2], W[1][0], W[1][1], W[1][2], W[2][0], W[2][1], W[2][2] );
}

static void PickReport( void )
{
    const u32* pFB = vita_gxm_last_frame_pixels();
    if( !pFB )
        return;
    for( s32 c = 0; c < s_nPickCands; c++ )
    {
        const s32 x = s_CandX[c], y = s_CandY[c];
        const s32 Thin = PickThin( pFB, x, y );          // still a thin bright line in this frame?
        if( !Thin )
            continue;
        s_PickVerified++;
        for( s32 Across = 0; Across < 2; Across++ )
        {
            if( !(Thin & (1 << Across)) )
                continue;
            const s32 pA = c * 5 + (Across ? 3 : 1), pM = c * 5, pB = c * 5 + (Across ? 4 : 2);
            const s32 IdA = s_ProbeId[pA], IdM = s_ProbeId[pM], IdB = s_ProbeId[pB];
            const s8 Gap = (IdM != IdA && IdM != IdB && s_ProbeZ[pM] > s_ProbeZ[pA] + 0.00001f
                                                     && s_ProbeZ[pM] > s_ProbeZ[pB] + 0.00001f) ? 1 : 0;
            const char* nA = PickName( IdA ); const char* nM = PickName( IdM ); const char* nB = PickName( IdB );
            s32 k = 0;
            for( ; k < s_nPickKeys; k++ )
                if( s_PickKey[k].pA == nA && s_PickKey[k].pMid == nM && s_PickKey[k].pB == nB &&
                    s_PickKey[k].Gap == Gap && s_PickKey[k].Across == (s8)Across )
                    break;
            if( k == s_nPickKeys )
            {
                if( s_nPickKeys == PICK_KEYS )
                    continue;
                pick_key& K = s_PickKey[s_nPickKeys++];
                K.pA = nA; K.pMid = nM; K.pB = nB; K.Gap = Gap; K.Across = (s8)Across; K.Count = 0;
                K.X = (s16)x; K.Y = (s16)y;
                const u32 C = pFB[y * VITA_SCREEN_W + x];
                vita_log( VB_INFO, "d3d pick: new %s %s at (%d,%d) RGB %d %d %d: '%s' | '%s' | '%s'",
                          Gap ? "GAP" : "thin bright", Across ? "vertical line" : "horizontal line", (int)x, (int)y,
                          (int)(C & 0xFF), (int)((C >> 8) & 0xFF), (int)((C >> 16) & 0xFF), nA, nM, nB );
                PickLogTri( Across ? "left  " : "above ", pA );
                PickLogTri( "middle", pM );
                PickLogTri( Across ? "right " : "below ", pB );
            }
            s_PickKey[k].Count++;
        }
    }
    if( (++s_PickScans % 5) == 0 && s_nPickKeys )
    {
        vita_log( VB_INFO, "d3d pick: tally after %u scans, %u thin bright pixels confirmed (side | middle | side):",
                  s_PickScans, s_PickVerified );
        for( s32 k = 0; k < s_nPickKeys; k++ )
            vita_log( VB_INFO, "d3d pick:   %6u  %-4s %-10s '%s' | '%s' | '%s'  e.g. (%d,%d)", s_PickKey[k].Count,
                      s_PickKey[k].Gap ? "GAP" : "thin", s_PickKey[k].Across ? "vertical" : "horizontal",
                      s_PickKey[k].pA, s_PickKey[k].pMid, s_PickKey[k].pB, (int)s_PickKey[k].X, (int)s_PickKey[k].Y );
    }
}

static void PickTestDraw( const vita_gpu_dlist& DList, const u32* pColours, u32 Variant, u32 Blend )
{
    (void)pColours; (void)Variant; (void)Blend;
    const u32 iDraw = s_PickDraw++;
    if( iDraw >= PICK_DRAWS || !s_nPickCands )
        return;
    s_PickInfo[iDraw].pMesh = s_pPickMesh;  s_PickInfo[iDraw].pTex = s_pPickTex;
    s_PickInfo[iDraw].Mat = (s16)s_PickMat; s_PickInfo[iDraw].Pass = (s16)s_PickPass;
    x_memcpy( s_PickInfo[iDraw].L2W, s_VC[0 + 96], sizeof(f32) * 16 );   // c0..c3: local to world
    s_PickInfo[iDraw].pV = (const vita_rigid_vert*)DList.pVert;  s_PickInfo[iDraw].pI = (const u16*)DList.pIndex;
    // only depth-writing draws decide what is in front
    if( !g_RenderState.Get( D3DRS_ZENABLE ) || !g_RenderState.Get( D3DRS_ZWRITEENABLE ) )
        return;
    s32 X0 = 0, Y0 = 0, X1 = (s32)g_PhysW, Y1 = (s32)g_PhysH;
    if( const view* pView = vita_RenderView() )
        pView->GetViewport( X0, Y0, X1, Y1 );
    const f32 sx = (f32)VITA_SCREEN_W / (f32)g_PhysW, sy = (f32)VITA_SCREEN_H / (f32)g_PhysH;
    const f32 L = X0 * sx, R = X1 * sx, T = Y0 * sy, B = Y1 * sy;
    const f32* M = s_VC[92 + 96];
    const vita_rigid_vert* pV = (const vita_rigid_vert*)DList.pVert;
    const u16* pI = (const u16*)DList.pIndex;
    for( s32 t = 0; t + 2 < DList.nIndices; t += 3 )
    {
        f32 X[3], Y[3], Z[3];
        xbool bOk = TRUE;
        for( s32 k = 0; k < 3; k++ )
        {
            const f32* P = pV[ pI[t + k] ].Pos;
            f32 C[4];
            for( s32 j = 0; j < 4; j++ )
                C[j] = M[0 * 4 + j] * P[0] + M[1 * 4 + j] * P[1] + M[2 * 4 + j] * P[2] + M[3 * 4 + j];
            if( C[3] <= 0.001f ) { bOk = FALSE; break; }
            X[k] = (L + R) * 0.5f + (R - L) * 0.5f * (C[0] / C[3]);
            Y[k] = (T + B) * 0.5f - (B - T) * 0.5f * (C[1] / C[3]);
            Z[k] = C[2] / C[3];
        }
        if( !bOk )
            continue;
        const f32 A = (X[1] - X[0]) * (Y[2] - Y[0]) - (X[2] - X[0]) * (Y[1] - Y[0]);
        if( A == 0.0f )
            continue;
        const f32 bx0 = MAX( L, MIN( X[0], MIN( X[1], X[2] ) ) ), bx1 = MIN( R - 0.001f, MAX( X[0], MAX( X[1], X[2] ) ) );
        const f32 by0 = MAX( T, MIN( Y[0], MIN( Y[1], Y[2] ) ) ), by1 = MIN( B - 0.001f, MAX( Y[0], MAX( Y[1], Y[2] ) ) );
        if( bx0 > bx1 || by0 > by1 )
            continue;
        const s32 tx0 = MAX( 0, (s32)bx0 / PICK_TILE ), tx1 = MIN( PICK_TX - 1, (s32)bx1 / PICK_TILE );
        const s32 ty0 = MAX( 0, (s32)by0 / PICK_TILE ), ty1 = MIN( PICK_TY - 1, (s32)by1 / PICK_TILE );
        for( s32 ty = ty0; ty <= ty1; ty++ )
            for( s32 tx = tx0; tx <= tx1; tx++ )
            {
                const s32 Tile = ty * PICK_TX + tx;
                for( s32 q = s_TileStart[Tile]; q < s_TileStart[Tile + 1]; q++ )
                {
                    const s32 i = s_TileProbe[q];
                    const f32 Px = s_ProbeX[i] + 0.5f, Py = s_ProbeY[i] + 0.5f;
                    const f32 w0 = ((X[1] - Px) * (Y[2] - Py) - (X[2] - Px) * (Y[1] - Py)) / A;
                    const f32 w1 = ((X[2] - Px) * (Y[0] - Py) - (X[0] - Px) * (Y[2] - Py)) / A;
                    const f32 w2 = 1.0f - w0 - w1;
                    if( w0 < 0.0f || w1 < 0.0f || w2 < 0.0f )
                        continue;
                    const f32 Zp = w0 * Z[0] + w1 * Z[1] + w2 * Z[2];
                    if( Zp < s_ProbeZ[i] ) { s_ProbeZ[i] = Zp; s_ProbeId[i] = (s16)iDraw; s_ProbeTri[i] = t; }
                }
            }
    }
}

static void Draw( const vita_gpu_dlist& DList, const u32* pColours, s32 FirstIndex, s32 Count );

static draw_setup*  s_pLastSetup;       // the last draw's programs; NULL after a skinned or dropped one

// The baked colours in this frame's ring slot. NULL: full, the draw is dropped.
static const void* CopyColours( const vita_gpu_dlist& DList, const u32* pColours )
{
    const u32 Bytes = (u32)DList.nVerts * 4;
    void* p = RingAlloc( Bytes );
    if( !p )
    {
        static u32 s_LoggedFrame;
        if( vita_gxm_frame_number() - s_LoggedFrame > 300 )
        {
            s_LoggedFrame = vita_gxm_frame_number();
            vita_log( VB_RAM, "d3d: frame %u filled the %u KiB colour ring slot; its remaining lit draws are dropped",
                      s_LoggedFrame, RING_BYTES >> 10 );
        }
        s_Stats.Dropped++;
        return NULL;
    }
    x_memcpy( p, pColours, Bytes );
    s_Stats.ColourBytes += Bytes;
    return p;
}

// The last draw's programs, state, textures and pixel constants again: only the vertex
// constants, the streams and the indices are new. FALSE: not possible, nothing was sent.
static xbool DrawAgain( const vita_gpu_dlist& DList, const u32* pColours )
{
    const draw_setup* pS = s_pLastSetup;
    last_state& L = s_Last;
    if( !pS || !s_bStateCache || s_bPickFrame || L.Epoch != vita_gxm_state_epoch || L.PCVersion != s_PCVersion ||
        (pS->bColourIn & 1) != (pColours ? 1u : 0u) || !DList.pVert || !DList.pIndex || DList.nIndices < 3 || DList.bSkin )
        return FALSE;
    const SceInt64 T0 = s_bTiming ? sceKernelGetProcessTimeWide() : 0;
    SceGxmContext* pCtx = vita_gxm_context();
    const void* pStream1 = s_pNoColour;
    if( pColours && pS->pV->AttrReg[3] >= 0 )
    {
        pStream1 = CopyColours( DList, pColours );
        if( !pStream1 )
            return TRUE;                // dropped, as Draw does
    }
    if( pS->pV->nUniforms )
    {
        void* pBuf = NULL;
        sceGxmReserveVertexDefaultUniformBuffer( pCtx, &pBuf );
        if( pBuf )
            SetUniforms( *pS->pV, pBuf, FALSE );
        L.VCVersion = pBuf ? s_VCVersion : 0;
    }
    if( L.pStream0 != DList.pVert ) { sceGxmSetVertexStream( pCtx, 0, DList.pVert ); L.pStream0 = DList.pVert; }
    if( L.pStream1 != pStream1 )    { sceGxmSetVertexStream( pCtx, 1, pStream1 );    L.pStream1 = pStream1; }
    sceGxmDraw( pCtx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, DList.pIndex, (u32)DList.nIndices );
    s_Stats.Draws++;
    s_Stats.Tris += (u32)DList.nIndices / 3;
    if( s_bTiming ) { s_Stats.SubmitUS += sceKernelGetProcessTimeWide() - T0; s_Stats.TimedDraws++; }
    return TRUE;
}

#if !defined(X_RETAIL)
// Everything a draw reads, for the check of repeated pieces (vita_pipeline.inl)
static u32 HashWords( u32 h, const void* pData, u32 Bytes )
{
    const u32* p = (const u32*)pData;
    for( u32 i = 0; i < Bytes / 4; i++ )
        h = (h ^ p[i]) * 16777619u;
    return h;
}
u32 vita_d3d_StateHash( void )
{
    u32 h = 2166136261u;
    h = HashWords( h, s_VC, sizeof(s_VC) );
    h = HashWords( h, s_PC, sizeof(s_PC) );
    h = HashWords( h, g_RenderState.m_V, sizeof(g_RenderState.m_V) );
    h = HashWords( h, g_TextureStageState.m_V, sizeof(g_TextureStageState.m_V) );
    h = HashWords( h, g_Texture.m_ID, sizeof(g_Texture.m_ID) );
    h = HashWords( h, &s_VSMask, sizeof(s_VSMask) );
    return HashWords( h, &s_PSMask, sizeof(s_PSMask) );
}
#endif

void vita_d3d_DrawRigid( const vita_gpu_dlist& DList, const u32* pColours, xbool bRepeat )
{
    if( bRepeat && DrawAgain( DList, pColours ) )
        return;
    Draw( DList, pColours, 0, DList.nIndices );
}

void vita_d3d_DrawSkin( const vita_gpu_dlist& DList, s32 FirstIndex, s32 Count )
{
    Draw( DList, NULL, FirstIndex, Count );
}

// A draw without a pixel shader and with all colour writes off: the depth pass of fading
// objects (pipeline_mgr::SetZPrime). Direct3D 8 takes it as it is; GXM wants a fragment
// program set, but can switch the fragment stage off, so depth is all that is written.
static void DepthOnlyBegin( SceGxmContext* pCtx )
{
    // The blended pass that follows uses another vertex program, whose depth may differ in
    // the last bits: push this one a little away from the eye (as ShadowBias, reversed).
    static s32 s_Bias = -1;
    if( s_Bias < 0 )
    {
        s_Bias = vita_config_Int( "FadeBias", 4 );
        s_Bias = MIN( 16, MAX( 0, s_Bias ) );
        vita_log( VB_INFO, "d3d: depth pass of fading objects: depth bias FadeBias = %d", (int)s_Bias );
    }
    sceGxmSetFrontDepthBias( pCtx, s_Bias ? 1 : 0, s_Bias );
    sceGxmSetFrontFragmentProgramEnable( pCtx, SCE_GXM_FRAGMENT_PROGRAM_DISABLED );
}

static void DepthOnlyEnd( SceGxmContext* pCtx, int Result )
{
    sceGxmSetFrontFragmentProgramEnable( pCtx, SCE_GXM_FRAGMENT_PROGRAM_ENABLED );
    sceGxmSetFrontDepthBias( pCtx, 0, 0 );
    s_Stats.DepthDraws++;
    static xbool s_bLogged;
    if( Result < 0 && !s_bLogged )
    {
        s_bLogged = TRUE;
        vita_log( VB_INFO, "d3d: a depth-only draw failed (0x%08X)", (unsigned)Result );
    }
}

static void Draw( const vita_gpu_dlist& DList, const u32* pColours, s32 FirstIndex, s32 Count )
{
    s_pLastSetup = NULL;
    PickBeginDraw();
    LazyInit();
    if( !s_bReady || !DList.pVert || !DList.pIndex || Count < 3 || FirstIndex < 0 || FirstIndex + Count > DList.nIndices )
        return;
    const SceInt64 T0 = s_bTiming ? sceKernelGetProcessTimeWide() : 0;
    SceGxmContext* pCtx = vita_gxm_context();

    // 1. programs ---------------------------------------------------------------
    // The pixel variant: Direct3D state GXM cannot do outside the program.
    u32 Variant = 0;
    for( s32 s = 0; s < 4; s++ )
        if( g_TextureStageState.Get( s, D3DTSS_ALPHAKILL ) == D3DTALPHAKILL_ENABLE )
            Variant |= 0x10u << s;
    if( g_RenderState.Get( D3DRS_ALPHATESTENABLE ) )
        Variant |= PS_ALPHA_TEST;
    const xbool bBlend = g_RenderState.Get( D3DRS_ALPHABLENDENABLE ) != 0;
    if( bBlend && (g_RenderState.Get( D3DRS_SRCBLEND )  == D3DBLEND_CONSTANTALPHA ||
                   g_RenderState.Get( D3DRS_DESTBLEND ) == D3DBLEND_INVCONSTANTALPHA) )
        Variant |= PS_CONST_ALPHA;
    if( g_Texture.m_ID[1] && vita_vram_IsCube( g_Texture.m_ID[1] ) && vita_shader_MayUseCube( s_PSMask ) )
        Variant |= 1u << 1;             // PS_VARIANT_CUBE, stage 1
    if( s_nPointLit && !DList.bSkin )
    {
        Variant |= PS_POINT_LIGHTS;
        if( s_nPointLit == 1 && UsePointOne() )
            Variant |= PS_POINT_ONE;
    }

    const u32 Blend     = BlendKey();
    const u32 bColourIn = (pColours != NULL) ? 1u : 0u;
    u32 Slot;
    draw_setup* pS = NULL;
FindSetup:
    Slot = SetupHash( s_PSMask, s_VSMask, Variant, Blend, bColourIn );
    for( ;; Slot = (Slot + 1) & (SETUP_SLOTS - 1) )
    {
        draw_setup& E = s_Setup[Slot];
        if( !E.bColourIn )
            break;                                      // empty: a miss
        if( E.PSMask == s_PSMask && E.VSMask == s_VSMask && E.Variant == Variant &&
            E.Blend == Blend && (E.bColourIn & 1) == bColourIn )
        {
            pS = &E;
            break;
        }
    }

    if( !pS )
    {
        // miss: the full lookups, then remember the result
        const xbool bPoint = (Variant & PS_POINT_LIGHTS) != 0;
        vs::desc VS;
        VS.Mask = s_VSMask;
        if( bPoint )
            VS.oD0_PointLight = false;                  // the baked or fixed light alone stays
        const SceGxmProgram* pVSProg = VS.Mask  ? vita_shader_GetVS( VS.Mask, bPoint ) : NULL;
        const SceGxmProgram* pPSProg = s_PSMask ? vita_shader_GetPS( s_PSMask, Variant ) : NULL;
        if( bPoint && (!pVSProg || !pPSProg) )
        {
            if( Variant & PS_POINT_ONE )
                Variant &= ~PS_POINT_ONE;               // not ready: the three-light one, if that is
            else
            {
                Variant &= ~PS_POINT_LIGHTS;            // not ready either: per vertex this time
                s_Stats.PointWaiting++;
            }
            goto FindSetup;
        }
        const xbool bDepthOnly = !s_PSMask && !(g_RenderState.Get( D3DRS_COLORWRITEENABLE ) & 15);
        if( !pVSProg || (!pPSProg && !bDepthOnly) )
        {
            Drop( "no vertex or pixel program for the masks" );
            return;
        }
        program_info* pV = GetInfo( pVSProg );
        program_info* pF = bDepthOnly ? NULL : GetInfo( pPSProg );
        if( !pV || (!pF && !bDepthOnly) )
        {
            Drop( "program not registered" );
            return;
        }
        SceGxmVertexProgram*   pVP = PatchedVP( *pV, bColourIn && pV->AttrReg[3] >= 0, DList.bSkin );
        SceGxmFragmentProgram* pFP = !pVP ? NULL : pF ? PatchedFP( *pF, pVSProg, Blend ) : vita_gxm_clear_program();
        if( !pVP || !pFP )
        {
            Drop( "program patching failed" );
            return;
        }
        static draw_setup s_Overflow;                   // table full: used for this draw only
        if( s_nSetup < SETUP_MAX )
        {
            pS = &s_Setup[Slot];                        // Slot is the empty slot the probe stopped at
            s_nSetup++;
            s_Stats.SetupMisses++;
        }
        else
        {
            pS = &s_Overflow;
            static xbool s_bLogged;
            if( !s_bLogged )
            {
                s_bLogged = TRUE;
                vita_log( VB_CPU, "d3d: draw-setup cache full (%d entries): new combinations take the slow lookups every draw", SETUP_MAX );
            }
        }
        pS->PSMask = s_PSMask;  pS->VSMask = s_VSMask;  pS->Variant = Variant;
        pS->Blend  = Blend;     pS->bColourIn = 2u | bColourIn;
        pS->pV = pV;  pS->pF = pF;  pS->pVP = pVP;  pS->pFP = pFP;
    }
    if( Variant & PS_POINT_LIGHTS )
    {
        s_Stats.PointDraws++;
        s_Stats.PointBy[MIN( 3, s_nPointLit ) - 1]++;
        if( Variant & PS_POINT_ONE )
            s_Stats.PointOne++;
    }
    program_info* pV = pS->pV;
    program_info* pF = pS->pF;
    SceGxmVertexProgram*   pVP = pS->pVP;
    SceGxmFragmentProgram* pFP = pS->pFP;
    const xbool bColours = bColourIn && (pV->AttrReg[3] >= 0) && !DList.bSkin;

    // stream 1 before any GPU state: a full ring drops the draw
    const void* pStream1 = s_pNoColour;
    if( bColours )
    {
        pStream1 = CopyColours( DList, pColours );
        if( !pStream1 )
            return;
    }

    // GXM keeps its state between draws. s_Last is what this file sent last; an epoch
    // bump means other code (vita_draw, vita_gxm) or a new scene changed the context.
    last_state& L = s_Last;
    const xbool bAll = !s_bStateCache || L.Epoch != vita_gxm_state_epoch;
    L.Epoch = vita_gxm_state_epoch;
    const xbool bNewVP = bAll || L.pVP != pVP;
    const xbool bNewFP = bAll || L.pFP != pFP;
    if( bNewVP ) { sceGxmSetVertexProgram  ( pCtx, pVP ); L.pVP = pVP; }
    if( bNewFP ) { sceGxmSetFragmentProgram( pCtx, pFP ); L.pFP = pFP; }

    // 2. state ------------------------------------------------------------------
    // Direct3D's ZENABLE off also stops depth writes.
    const xbool bZ     = g_RenderState.Get( D3DRS_ZENABLE ) != 0;
    const u32   ZFunc  = bZ ? g_RenderState.Get( D3DRS_ZFUNC ) : (u32)D3DCMP_ALWAYS;
    const u32   ZWrite = (bZ && g_RenderState.Get( D3DRS_ZWRITEENABLE )) ? 1u : 0u;
    const u32   Cull   = g_RenderState.Get( D3DRS_CULLMODE );
    if( bAll || L.ZFunc != ZFunc )
    {
        sceGxmSetFrontDepthFunc( pCtx, GxmDepth( ZFunc ) );
        L.ZFunc = ZFunc;
    }
    if( bAll || L.ZWrite != ZWrite )
    {
        sceGxmSetFrontDepthWriteEnable( pCtx, ZWrite ? SCE_GXM_DEPTH_WRITE_ENABLED : SCE_GXM_DEPTH_WRITE_DISABLED );
        L.ZWrite = ZWrite;
    }
    if( bAll || L.Cull != Cull )
    {
        sceGxmSetCullMode( pCtx, (Cull == D3DCULL_CW) ? SCE_GXM_CULL_CW : (Cull == D3DCULL_CCW) ? SCE_GXM_CULL_CCW : SCE_GXM_CULL_NONE );
        L.Cull = Cull;
    }
    if( bAll )
        sceGxmSetFrontPolygonMode( pCtx, SCE_GXM_POLYGON_MODE_TRIANGLE_FILL );
    SetViewport( pCtx, bAll );
    if( bAll )
        L.TexValid = 0;                 // stages this draw does not sample are unknown too

    for( s32 s = 0; s < 4; s++ )
    {
        if( !pF || !(pF->Samplers & (1u << s)) )
            continue;
        const SceGxmTexture* pTex = vita_vram_GetTexture( g_Texture.m_ID[s] );
        if( !pTex )
        {
            pTex = &s_White;
            s_Stats.NoTexture++;
        }
        // The stage's settings, and the texture's own control words (an ID can be reused).
        last_texture K;
        K.Src     = *pTex;
        K.Filter  = g_TextureStageState.Get( s, D3DTSS_MINFILTER ) | (g_TextureStageState.Get( s, D3DTSS_MAGFILTER ) << 8)
                  | (g_TextureStageState.Get( s, D3DTSS_MIPFILTER ) << 16);
        K.Address = g_TextureStageState.Get( s, D3DTSS_ADDRESSU ) | (g_TextureStageState.Get( s, D3DTSS_ADDRESSV ) << 8);
        K.bBias   = g_TextureStageState.Get( s, D3DTSS_VITA_LODBIAS ) != 0;
        K.Bias    = K.bBias ? g_TextureStageState.Get( s, D3DTSS_MIPMAPLODBIAS ) : 0;
        s_Stats.Textures++;
        if( (L.TexValid & (1u << s)) && !memcmp( &K, &L.Tex[s], sizeof(K) ) )
            continue;
        s_Stats.TexturesSent++;
        L.Tex[s] = K;
        L.TexValid |= 1u << s;

        SceGxmTexture T = *pTex;
        sceGxmTextureSetMinFilter( &T, GxmFilter( g_TextureStageState.Get( s, D3DTSS_MINFILTER ) ) );
        sceGxmTextureSetMagFilter( &T, GxmFilter( g_TextureStageState.Get( s, D3DTSS_MAGFILTER ) ) );
        sceGxmTextureSetMipFilter( &T, (g_TextureStageState.Get( s, D3DTSS_MIPFILTER ) == D3DTEXF_LINEAR)
                                       ? SCE_GXM_TEXTURE_MIP_FILTER_ENABLED : SCE_GXM_TEXTURE_MIP_FILTER_DISABLED );
        if( !vita_vram_IsCube( g_Texture.m_ID[s] ) )    // a cube map keeps sceGxmTextureInitCube's modes
        {
            sceGxmTextureSetUAddrMode( &T, GxmAddr( g_TextureStageState.Get( s, D3DTSS_ADDRESSU ) ) );
            sceGxmTextureSetVAddrMode( &T, GxmAddr( g_TextureStageState.Get( s, D3DTSS_ADDRESSV ) ) );
        }
        if( K.bBias )
        {   // TARGET_VITA: D3D LOD bias (f32 bits) -> GXM 1/8 steps, 31 = no bias (R6b; encoding assumed)
            f32 Bias; x_memcpy( &Bias, &K.Bias, 4 );
            s32 Code = 31 + (s32)( Bias * 8.0f + ((Bias < 0.0f) ? -0.5f : 0.5f) );
            Code = (Code < 0) ? 0 : ((Code > 63) ? 63 : Code);
            sceGxmTextureSetLodBias( &T, (u32)Code );
        }
        sceGxmSetFragmentTexture( pCtx, s, &T );
    }

    // 3. constants ---------------------------------------------------------------
    // A reserved default uniform buffer stays in use until the next reserve, so the
    // same program with the same constants needs no new one.
    if( pV->nUniforms && (bNewVP || L.VCVersion != s_VCVersion) )
    {
        void* pBuf = NULL;
        sceGxmReserveVertexDefaultUniformBuffer( pCtx, &pBuf );
        if( pBuf )
            SetUniforms( *pV, pBuf, FALSE );
        L.VCVersion = pBuf ? s_VCVersion : 0;           // 0: no version, the next draw tries again
    }
    if( !pF )
    {
        if( bNewFP )                    // the clear program has a buffer; nothing reads it here
        {
            void* pBuf = NULL;
            sceGxmReserveFragmentDefaultUniformBuffer( pCtx, &pBuf );
            L.PCVersion = 0;
        }
    }
    else if( pF->nUniforms || pF->pBlendConst )
    {
        const u32 C = g_RenderState.Get( D3DRS_BLENDCOLOR );
        s_Stats.PixelConsts++;
        if( bNewFP || L.PCVersion != s_PCVersion || (pF->pBlendConst && L.BlendColor != C) )
        {
            void* pBuf = NULL;
            sceGxmReserveFragmentDefaultUniformBuffer( pCtx, &pBuf );
            if( pBuf )
                SetUniforms( *pF, pBuf, TRUE );
            if( pBuf && pF->pBlendConst )
            {
                const f32 K[4] = { ((C >> 16) & 0xFF) / 255.0f, ((C >> 8) & 0xFF) / 255.0f, (C & 0xFF) / 255.0f, (C >> 24) / 255.0f };
                sceGxmSetUniformDataF( pBuf, pF->pBlendConst, 0, 4, K );
            }
            L.PCVersion  = pBuf ? s_PCVersion : 0;
            L.BlendColor = C;
            s_Stats.PixelConstsSent++;
        }
    }

    // 4. streams and 5. draw ------------------------------------------------------
    if( bAll || L.pStream0 != DList.pVert ) { sceGxmSetVertexStream( pCtx, 0, DList.pVert ); L.pStream0 = DList.pVert; }
    if( bAll || L.pStream1 != pStream1 )    { sceGxmSetVertexStream( pCtx, 1, pStream1 );    L.pStream1 = pStream1; }
    if( !pF )
        DepthOnlyBegin( pCtx );
    const int Result = sceGxmDraw( pCtx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, DList.pIndex + FirstIndex, (u32)Count );
    if( !pF )
        DepthOnlyEnd( pCtx, Result );
    if( s_bPickFrame && !DList.bSkin )          // the pick reads rigid positions only
        PickTestDraw( DList, pColours, Variant, Blend );

    s_Stats.Draws++;
    if( DList.bSkin )
        s_Stats.SkinDraws++;
    s_Stats.Tris     += (u32)Count / 3;
    if( !DList.bSkin && pF )
        s_pLastSetup = pS;
    if( s_bTiming ) { s_Stats.SubmitUS += sceKernelGetProcessTimeWide() - T0; s_Stats.TimedDraws++; }
}

void vita_d3d_EndFrame( void )
{
    // The 3D pass can end more than once a frame (platform_EndShaders): count
    // GPU frames, not calls.
    static u32 s_LastFrame;
    if( vita_gxm_frame_number() != s_LastFrame )
    {
        s_LastFrame = vita_gxm_frame_number();
        s_StatsFrames++;
    }
    const SceInt64 Now = sceKernelGetProcessTimeWide();
    if( !s_bReady || Now - s_StatsT0 < 5000000 )
        return;
    const u32 n = MAX( 1u, s_StatsFrames );
    // At 60 FPS a frame is 16.7 ms; the submit cost is CPU time on the game thread.
    // Only the split's sampled draws are timed (SetTiming): their average for all of them.
    const u32 Draws    = s_Stats.Draws / n;
    const f32 PerDraw  = s_Stats.TimedDraws ? (f32)s_Stats.SubmitUS / (f32)s_Stats.TimedDraws : 0.0f;
    const s32 SubmitUS = (s32)(PerDraw * (f32)Draws);
    vita_log( SubmitUS > 4000 ? VB_CPU : VB_NOT_BOUND,
              "d3d: per frame (avg of %u): %u draws (%u skinned), %u triangles, %d us CPU to submit (%.1f us/draw), "
              "%u KiB colours copied, %u dropped, %u stages without a texture; draw-setup cache %d entries, %u misses in 5 s; "
              "sent %u of %u textures, %u of %u pixel constant sets; %u depth-only draws in 5 s; "
              "point lights: %u draws per pixel, %u still per vertex (shader not ready) in 5 s; "
              "with 1/2/3 lights: %u/%u/%u, one-light shader %u",
              n, Draws, s_Stats.SkinDraws / n, s_Stats.Tris / n, SubmitUS, PerDraw,
              (s_Stats.ColourBytes / n) >> 10, s_Stats.Dropped / n, s_Stats.NoTexture / n,
              (int)s_nSetup, s_Stats.SetupMisses, s_Stats.TexturesSent / n, s_Stats.Textures / n,
              s_Stats.PixelConstsSent / n, s_Stats.PixelConsts / n, s_Stats.DepthDraws,
              s_Stats.PointDraws, s_Stats.PointWaiting,
              s_Stats.PointBy[0], s_Stats.PointBy[1], s_Stats.PointBy[2], s_Stats.PointOne );
    x_memset( &s_Stats, 0, sizeof(s_Stats) );
    s_StatsFrames = 0;
    s_StatsT0     = Now;
}
