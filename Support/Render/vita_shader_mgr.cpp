//==============================================================================
//
//  vita_shader_mgr.cpp -- see vita_shader_mgr.hpp
//
//  The stitching below follows the Xbox shader manager line for line
//  (Support/Render/shader_mgr.inl: the fragment tables, path::path and both
//  GetShader functions), so a mask gives the same assembly on both machines.
//  Only what happens to that assembly differs: the Xbox assembled it to NV2A
//  microcode, the Vita translates it to Cg.
//
//==============================================================================

#include "x_files.hpp"
#include "Entropy.hpp"
#include "Render/Material.hpp"
#include "Render/vita_shader_mgr.hpp"
#include "Render/vita_xsh_cg.hpp"

#include "vita_log.hpp"
#include "vita_shader.hpp"

#include <psp2/kernel/processmgr.h>
#include <stdio.h>
#include <string.h>

//==============================================================================
//  Fragments: Apps/GameApp/media, embedded by vita/scripts/embed_shader_frags.py
//==============================================================================

struct xsh_frag
{
    const char* pName;
    const char* pText;
};

static const xsh_frag s_Frags[] =
{
#include "xbox_shader_frags.inc"
};

static const char* FindFragment( const char* pName )
{
    for( u32 i = 0; i < sizeof(s_Frags) / sizeof(s_Frags[0]); i++ )
        if( x_strcmp( s_Frags[i].pName, pName ) == 0 )
            return s_Frags[i].pText;
    return NULL;
}

//==============================================================================
//  Fragment tables (shader_mgr.inl: "Only these configurations can be used")
//==============================================================================

#define kTEX0   1
#define kTEX1   2
#define kTEX2   4
#define kTEX3   8

struct filedesc
{
    const char* pName;
    const char* pLabel;
    u32         Flags;
};

#define COUNT(a) (s32)(sizeof(a) / sizeof(a[0]))

// vertex
static const filedesc s_oPos_Name[] = { { NULL, NULL, 0 }, { "VS0000", "oPos_Rigid", 0 }, { "VS0001", "oPos_Skin", 0 } };
static const filedesc s_oD0__Name[] = { { NULL, NULL, 0 }, { "VS0002", "oD0_DirectLight", 0 }, { "VS0003", "oD0_PointLight", 0 },
                                        { "VS0004", "oD0_BlackLight", 0 }, { "VS0021", "oD0_WhiteLight", 0 }, { "VS0005", "oD0_Diffuse", 0 } };
static const filedesc s_oT0__Name[] = { { NULL, NULL, 0 }, { "VS0007", "oT0_Normal", 0 }, { "VS0008", "oT0_Cube", 0 }, { "VS0009", "oT0_Env", 0 },
                                        { "VS0017", "oT0_Distortion", 0 }, { "VS0025", "oT0_Intensity", 0 } };
static const filedesc s_oT3__Name[] = { { NULL, NULL, 0 }, { "VS0010", "oT3_Flashlight", 0 } };
static const filedesc s_oSt__Name[] = { { NULL, NULL, 0 }, { "VS0011", "oSt_CastShadowRigid", 0 }, { "VS0012", "oSt_CastShadowSkin", 0 } };
static const filedesc s_oSi__Name[] = { { NULL, NULL, 0 }, { "VS0016", "oT0_ShadowCreate", 0 }, { "VS0013", "oT1_ShadowInsert", 0 },
                                        { "VS0014", "oT2_ShadowInsert", 0 }, { "VS0015", "oT3_ShadowInsert", 0 }, { "VS0026", "oT1_ShadowProject", 0 },
                                        { "VS0027", "oT2_ShadowProject", 0 }, { "VS0028", "oT0_ProjectBack", 0 } };
static const filedesc s_oLm__Name[] = { { NULL, NULL, 0 }, { "VS0020", "oT0_LightMapCreate", 0 } };
static const filedesc s_oD1__Name[] = { { NULL, NULL, 0 }, { "VS0018", "oD1_Fog", 0 } };
static const filedesc s_oBlt_Name[] = { { NULL, NULL, 0 }, { "VS0019", "Blitter", 0 } };

// pixel
static const filedesc s_Mat_Name[] = { { NULL, NULL, 0 },
    { "PS0000", "bDiffusePerPixelIllum",        kTEX0                 }, { "PS0001", "bDiffusePerPixelEnvAdd",       kTEX0 | kTEX1         },
    { "PS0002", "bDiffusePerPixelEnv",          kTEX0 | kTEX1         }, { "PS0003", "bAlphaPerPixelIllum",          kTEX0                 },
    { "PS0004", "bAlphaPerPolyIllum",           kTEX0                 }, { "PS0005", "bAlphaPerPolyEnv",             kTEX0 | kTEX1         },
    { "PS0007", "bDiffuse",                     kTEX0                 }, { "PS0008", "bAlpha",                       kTEX0                 },
    { "PS0013", "bDiffusePerPixelIllum  bProj", kTEX0 | kTEX3         }, { "PS0014", "bDiffusePerPixelEnvAdd bProj", kTEX0 | kTEX1 | kTEX3 },
    { "PS0015", "bDiffusePerPixelEnv    bProj", kTEX0 | kTEX1 | kTEX3 }, { "PS0016", "bAlphaPerPixelIllum    bProj", kTEX0 | kTEX3         },
    { "PS0017", "bAlphaPerPolyIllum     bProj", kTEX0 | kTEX3         }, { "PS0018", "bAlphaPerPolyEnv       bProj", kTEX0 | kTEX1 | kTEX3 },
    { "PS0021", "bDiffuse               bProj", kTEX0 | kTEX3         }, { "PS0022", "bAlpha                 bProj", kTEX0 | kTEX3         } };
static const filedesc s_Det_Name[] = { { NULL, NULL, 0 }, { "PS0006", "bDetailMap", kTEX2 } };
static const filedesc s_Blr_Name[] = { { NULL, NULL, 0 }, { "PS0028", "bDepthBlur", kTEX0 | kTEX1 | kTEX3 } };
static const filedesc s_Sha_Name[] = { { NULL, NULL, 0 },
    { "PS0024", "oT1Shadow",  kTEX1 }, { "PS0025", "oT2Shadow",  kTEX2 }, { "PS0026", "oT3Shadow",  kTEX3 }, { "PS0027", "oT0Shadow", kTEX0 },
    { "PS0037", "oT1Project", kTEX0 | kTEX1 }, { "PS0038", "oT2Project", kTEX0 | kTEX1 | kTEX2 },
    { "PS0042", "oT1ProjectToLightMap", kTEX0 | kTEX1 }, { "PS0043", "oT1ProjectToLightMap", kTEX0 | kTEX1 | kTEX2 } };
static const filedesc s_Dis_Name[] = { { NULL, NULL, 0 }, { "PS0029", "bDistortion", kTEX0 }, { "PS0036", "bDistortionEnv", kTEX0 | kTEX1 } };
static const filedesc s_Ppl_Name[] = { { NULL, NULL, 0 }, { "PS0032", "bPerPixelLit", kTEX0 | kTEX1 | kTEX2 }, { "PS0044", "bPerPixelLitFog", 0 },
                                       { "PS0040", "bPerPixelLitProj", kTEX0 | kTEX1 | kTEX2 | kTEX3 } };
static const filedesc s_Ppt_Name[] = { { NULL, NULL, 0 }, { NULL, "bPerPixelLitPunchthru", kTEX3 } };
static const filedesc s_BxT_Name[] = { { NULL, NULL, 0 }, { "PS0033", "bRgbaByTex0", kTEX0 } };
static const filedesc s_Pur_Name[] = { { NULL, NULL, 0 }, { NULL, NULL, 0 } };
static const filedesc s_Dec_Name[] = { { NULL, NULL, 0 }, { "PS0034", "bDecal0", kTEX0 | kTEX1 }, { "PS0035", "bDecal1", kTEX0 } };
static const filedesc s_Glw_Name[] = { { NULL, NULL, 0 }, { "PS0030", "bForcedGlow", 0 } };
static const filedesc s_Blt_Name[] = { { NULL, NULL, 0 },
    { "PS0009", "bBltPostFx", kTEX0 | kTEX1 | kTEX2 | kTEX3 }, { "PS0020", "bBltFinal", kTEX0 },
    { "PS0039", "bBltx2", kTEX0 | kTEX1 }, { "PS0031", "bBlt", kTEX0 } };

// Index of the lowest set bit, plus one; 0 for none (shader_mgr.inl BitScan).
static s32 BitScan( u32 Bits )
{
    if( !Bits )
        return 0;
    s32 i = 1;
    while( !(Bits & 1) )
    {
        Bits >>= 1;
        i++;
    }
    return i;
}

//==============================================================================
//  Stitching
//==============================================================================

static char  s_Work[16384];
static xbool s_bWorkFull;
static char  s_WorkWhy[96];

static void Append( const char* pText )
{
    s32 Have = x_strlen( s_Work );
    s32 Add  = x_strlen( pText );
    if( Have + Add + 1 > (s32)sizeof(s_Work) )
    {
        s_bWorkFull = TRUE;
        return;
    }
    x_memcpy( s_Work + Have, pText, Add + 1 );
}

// LoadShader: a fragment by table entry; entries without a name add nothing.
static void AppendFragment( const filedesc* pTable, s32 Count, s32 Index )
{
    if( Index <= 0 )
        return;
    if( Index >= Count )
    {
        x_sprintf( s_WorkWhy, "fragment index %d past a table of %d", Index, Count );
        s_bWorkFull = TRUE;
        return;
    }
    if( !pTable[Index].pName )
        return;
    const char* pText = FindFragment( pTable[Index].pName );
    if( !pText )
    {
        x_sprintf( s_WorkWhy, "fragment %s not embedded", pTable[Index].pName );
        s_bWorkFull = TRUE;
        return;
    }
    Append( pText );
    Append( "\n" );
}

static s32 TableFlags( const filedesc* pTable, s32 Count, s32 Index )
{
    return (Index > 0 && Index < Count) ? (s32)pTable[Index].Flags : 0;
}

static xbool StitchVS( vs::desc D )
{
    s32 iLink[9];
    iLink[0] = BitScan( D.oPos      );
    iLink[1] = BitScan( D.oD0       );
    iLink[2] = BitScan( D.oT0       );
    iLink[3] = BitScan( D.oT3       );
    iLink[4] = BitScan( D.oSt       );
    iLink[5] = BitScan( D.iShadow   );
    iLink[6] = BitScan( D.iLightMap );
    iLink[7] = BitScan( D.oD1       );
    iLink[8] = BitScan( D.oBlt      );

    s_Work[0] = 0;
    s_bWorkFull = FALSE;
    s_WorkWhy[0] = 0;
    Append( "xvs.1.1\n\n" );
    AppendFragment( s_oPos_Name, COUNT(s_oPos_Name), iLink[0] );
    AppendFragment( s_oLm__Name, COUNT(s_oLm__Name), iLink[6] );
    AppendFragment( s_oD0__Name, COUNT(s_oD0__Name), iLink[1] );
    AppendFragment( s_oT0__Name, COUNT(s_oT0__Name), iLink[2] );
    AppendFragment( s_oT3__Name, COUNT(s_oT3__Name), iLink[3] );
    AppendFragment( s_oSt__Name, COUNT(s_oSt__Name), iLink[4] );
    AppendFragment( s_oSi__Name, COUNT(s_oSi__Name), iLink[5] );
    AppendFragment( s_oD1__Name, COUNT(s_oD1__Name), iLink[7] );
    if( D.oD1_Fog )                 // Vita single-pass fog: colour beside the amount (vita_Render.cpp)
        Append( "mov oD1.xyz,c-42\n" );
    AppendFragment( s_oBlt_Name, COUNT(s_oBlt_Name), iLink[8] );
    if( D.bDetailMap )
    {
        Append( "mul oT2.xy,v2,c-9.zw\n" );
        // TARGET_VITA: per-vertex detail fade from view depth (r9.w), c-10.xy = -1/W, 1200/W (R6b)
        Append( "mad oT2.z,r9.w,c-10.x,c-10.y\n" );
    }
    if( D.bPunchthru || D.oT3_Mask )
        Append( "mov oT3.xy,v2.xy\n" );
    return !s_bWorkFull;
}

// Also returns the texture stages the program samples (path::ts).
static xbool StitchPS( ps::desc D, u32& Stages )
{
    s32 iLink[13];
    u32 Id = u32( D.MaterialID << (D.bProj * 8) );     // GetMatID
    iLink[ 0] = BitScan( Id );
    iLink[ 1] = BitScan( (u32)D.bDetailMap );
    iLink[ 2] = BitScan( (u32)D.bDepthBlur );
    iLink[ 3] = BitScan( (u32)D.iShadow );
    iLink[ 4] = BitScan( (u32)D.Distortion );
    iLink[ 5] = BitScan( (u32)D.bForcedGlow );
    iLink[ 6] = BitScan( (u32)D.BltId );
    iLink[ 7] = BitScan( (u32)D.bRgbaByTex0 );
    iLink[ 8] = BitScan( (u32)D.bTexelModded );
    iLink[ 9] = BitScan( (u32)D.Decal );
    iLink[10] = BitScan( (u32)D.LightMap ) & 3;
    iLink[12] = BitScan( (u32)D.bPerPixelLitPunchthru );
    iLink[11] = BitScan( (u32)D.XfcId );

    u32 Flags = 0;
    Flags |= TableFlags( s_Mat_Name, COUNT(s_Mat_Name), iLink[ 0] );
    Flags |= TableFlags( s_Det_Name, COUNT(s_Det_Name), iLink[ 1] );
    Flags |= TableFlags( s_Blr_Name, COUNT(s_Blr_Name), iLink[ 2] );
    Flags |= TableFlags( s_Sha_Name, COUNT(s_Sha_Name), iLink[ 3] );
    Flags |= TableFlags( s_Dis_Name, COUNT(s_Dis_Name), iLink[ 4] );
    Flags |= TableFlags( s_Glw_Name, COUNT(s_Glw_Name), iLink[ 5] );
    Flags |= TableFlags( s_Blt_Name, COUNT(s_Blt_Name), iLink[ 6] );
    Flags |= TableFlags( s_BxT_Name, COUNT(s_BxT_Name), iLink[ 7] );
    Flags |= TableFlags( s_Pur_Name, COUNT(s_Pur_Name), iLink[ 8] );
    Flags |= TableFlags( s_Dec_Name, COUNT(s_Dec_Name), iLink[ 9] );
    Flags |= TableFlags( s_Ppl_Name, COUNT(s_Ppl_Name), iLink[10] );
    Flags |= TableFlags( s_Ppt_Name, COUNT(s_Ppt_Name), iLink[12] );

    s_Work[0] = 0;
    s_bWorkFull = FALSE;
    s_WorkWhy[0] = 0;
    Append( "xps.1.1\n\n" );

    // validating tweaks (SWITCH_USE_TEXTURES is on in every Xbox build)
    if( D.bFogPunchthru )          Flags |= kTEX0;
    if( D.bTexelModded )           Flags |= kTEX0;
    if( D.bDiffusePerPolyEnvAdd )  Flags |= kTEX0 | kTEX1;
    if( D.bTexelOnly )             Flags |= kTEX0 | kTEX1;
    if( D.oT3LightMap )            Flags |= kTEX3;
    if( D.oT3_Mask )               Flags |= kTEX3;
    if( D.bFogPass )               Flags |= kTEX0;
    if( D.oT3_Proj )               Flags |= kTEX0 | kTEX3;
    if( D.bCloth )                 Flags |= kTEX0 | kTEX3;

    // sampling
    if( Flags & kTEX0 ) Append( "tex t0\n" );
    if( Flags & kTEX1 ) Append( "tex t1\n" );
    if( Flags & kTEX2 ) Append( "tex t2\n" );
    if( Flags & kTEX3 ) Append( "tex t3\n" );
    Stages = Flags;

    // special purpose tweaks
    if( D.oV0_Tint )               Append( "mul v0.rgb,v0.rgb,c11.rgb\n" );
    if( D.bTexelModded )           Append( "mul r0,t0,v0\n" );
    if( D.bTexelOnly )             Append( "mov r0,t1\n" );
    if( D.bShadow )                Append( "mov r0,c0\n" );
    if( D.bFogPass )               Append( "mov r0.rgb,c0.rgb + mov r0.a,t0.a\n" );
    if( D.bFogNoPpl )              Append( "mov r0.rgb,c0.rgb + mov r0.a,v1.a\n" );
    if( D.oT3_Mask )               Append( "mov r0,t3\n" );
    if( D.oT3_Proj )               Append( "mov_d2 r0,t3.b\n" );

    // second pass cases
    if( D.bLitProjPunchthru )      Append( "mov_d2 r0,t3.b\n" );
    if( D.bShadowZFog )            Append( "mov r0.rgb,v1_sat + mov r0.a,c0.a\n" );
    if( D.bApplyZFog )             Append( "mov r0,v1_sat\n" );
    if( D.bCloth )                 Append( "mul r0.rgb,v0.rgb,t0.rgb\n" );
    if( D.bFogPunchthru )          Append( "mad r0,t0,v0,v1_sat\n" );

    // shader body
    AppendFragment( s_BxT_Name, COUNT(s_BxT_Name), iLink[ 7] );     // must be first
    AppendFragment( s_Mat_Name, COUNT(s_Mat_Name), iLink[ 0] );
    // TARGET_VITA: PS0006 is "mul_x2 r0.rgb,r0.rgb,t2.a"; the Vita first fades the detail
    // toward neutral (0.5) by the per-vertex fade in oT2.z (c12.b = 0.5) (R6b)
    if( iLink[ 1] > 0 )
        Append( "mov_sat t2.b,vT2.z\nlrp t2.a,t2.b,t2.a,c12.b\nmul_x2 r0.rgb,r0.rgb,t2.a\n" );
    AppendFragment( s_Blr_Name, COUNT(s_Blr_Name), iLink[ 2] );
    AppendFragment( s_Dis_Name, COUNT(s_Dis_Name), iLink[ 4] );
    AppendFragment( s_Glw_Name, COUNT(s_Glw_Name), iLink[ 5] );
    AppendFragment( s_Blt_Name, COUNT(s_Blt_Name), iLink[ 6] );
    AppendFragment( s_Pur_Name, COUNT(s_Pur_Name), iLink[ 8] );
    AppendFragment( s_Dec_Name, COUNT(s_Dec_Name), iLink[ 9] );
    AppendFragment( s_Ppl_Name, COUNT(s_Ppl_Name), iLink[10] );
    AppendFragment( s_Ppt_Name, COUNT(s_Ppt_Name), iLink[12] );
    AppendFragment( s_Sha_Name, COUNT(s_Sha_Name), iLink[ 3] );

    // diffuse per poly
    if( D.bDiffusePerPolyEnvAdd )  Append( "mad r0.rgb,t1.rgb,c2.a,t0.rgb\n" );

    // final combiners
    if( D.xfc_Sat )                Append( "mov_x2 r0.rgb,r0.rgb\n" );
    if( D.xfc_Half )               Append( "mov_d2 r0.rgb,r0.rgb\n" );
    if( D.bPerPixelLitPunchthru )
        Append( "mov r0.rgb,t3.rgb + mov r0.a,v1.a\n" );
    else
    {
        if( D.xfc_Fog )            Append( "xfc v1.a,v1,r0,zero,zero,zero,r0.a\n" );
        if( D.xfc_Std )            Append( "xfc zero,zero,r0,zero,zero,zero,r0.a\n" );
    }
    return !s_bWorkFull;
}

//==============================================================================
//  Programs
//==============================================================================

enum
{
    MAX_VS = 512,
    MAX_PS = 768,
};

// Ticket: nonzero while the program compiles in the background (vita_shader_request);
// lookups return NULL until it is collected, and the callers draw their fallback.
struct vs_entry { u32 Mask; u32 Variant; const SceGxmProgram* pProgram; s32 Ticket; };
struct ps_entry { u64 Mask; u32 Variant; const SceGxmProgram* pProgram; s32 Ticket; };

static vs_entry s_VS[MAX_VS];
static s32      s_nVS;
static ps_entry s_PS[MAX_PS];
static s32      s_nPS;

// Hash index over s_VS / s_PS: shader_mgr::Link looks both up on every draw, and the
// masks the Xbox lists do not have (all fogged ones) sit at the end of the arrays.
// Open addressing, linear probing; 0 = empty, else entry number + 1. Entries are never removed.
enum { LOOKUP_SLOTS = 2048 };               // over twice MAX_PS, so a probe always ends
static u16      s_VSIndex[LOOKUP_SLOTS];
static u16      s_PSIndex[LOOKUP_SLOTS];
static xbool    s_bLinearLookup;            // dev A/B: the old linear search

void vita_shader_SetLinearLookup( xbool bLinear ) { s_bLinearLookup = bLinear; }

static u32 LookupHash( u32 Lo, u32 Hi, u32 Variant )
{
    u32 h = (Lo ^ (Hi * 0x85EBCA6Bu) ^ (Variant * 0xC2B2AE35u)) * 0x9E3779B1u;
    return (h ^ (h >> 15)) & (LOOKUP_SLOTS - 1);
}

static s32 FindVS( u32 Mask, u32 Variant )
{
    if( s_bLinearLookup )
    {
        for( s32 i = 0; i < s_nVS; i++ )
            if( s_VS[i].Mask == Mask && s_VS[i].Variant == Variant )
                return i;
        return -1;
    }
    for( u32 h = LookupHash( Mask, 0, Variant ); s_VSIndex[h]; h = (h + 1) & (LOOKUP_SLOTS - 1) )
    {
        const vs_entry& E = s_VS[ s_VSIndex[h] - 1 ];
        if( E.Mask == Mask && E.Variant == Variant )
            return s_VSIndex[h] - 1;
    }
    return -1;
}

static s32 FindPS( u64 Mask, u32 Variant )
{
    if( s_bLinearLookup )
    {
        for( s32 i = 0; i < s_nPS; i++ )
            if( s_PS[i].Mask == Mask && s_PS[i].Variant == Variant )
                return i;
        return -1;
    }
    for( u32 h = LookupHash( (u32)Mask, (u32)(Mask >> 32), Variant ); s_PSIndex[h]; h = (h + 1) & (LOOKUP_SLOTS - 1) )
    {
        const ps_entry& E = s_PS[ s_PSIndex[h] - 1 ];
        if( E.Mask == Mask && E.Variant == Variant )
            return s_PSIndex[h] - 1;
    }
    return -1;
}

static void AddIndex( u16* pIndex, u32 Hash, s32 iEntry )
{
    while( pIndex[Hash] )
        Hash = (Hash + 1) & (LOOKUP_SLOTS - 1);
    pIndex[Hash] = (u16)(iEntry + 1);
}

static xbool    s_bPreparing;               // inside vita_shader_Prepare: misses are expected

static char     s_Cg[32768];

struct build_stats
{
    s32         Compiled, Cached, Failed;
    SceInt64    CompileUS, CacheUS;
};
static build_stats s_Stats;

// pTicket: during play, queue the compile in the background (*pTicket = its ticket)
static const SceGxmProgram* Compile( const char* pName, xbool bPixel, const xsh_cg_options& Opt, s32* pTicket = NULL )
{
    char Err[256];
    if( xsh_to_cg( s_Work, bPixel ? 1 : 0, &Opt, s_Cg, sizeof(s_Cg), Err, sizeof(Err) ) < 0 )
    {
        vita_log( VB_INFO, "shaders: %s: not translated: %s", pName, Err );
        s_Stats.Failed++;
        return NULL;
    }
    if( pTicket )
    {
        const SceGxmProgram* p = NULL;
        *pTicket = vita_shader_request( pName, s_Cg, bPixel ? true : false, &p );
        return p;
    }
    bool bCompiled = false;
    SceInt64 T0 = sceKernelGetProcessTimeWide();
    const SceGxmProgram* p = vita_shader_get( pName, s_Cg, bPixel ? true : false, &bCompiled );
    SceInt64 US = sceKernelGetProcessTimeWide() - T0;
    if( !p )                s_Stats.Failed++;
    else if( bCompiled )    { s_Stats.Compiled++; s_Stats.CompileUS += US; }
    else                    { s_Stats.Cached++;   s_Stats.CacheUS   += US; }
    return p;
}

// Point-light programs are asked for a few at a time: with the background queue full,
// vita_shader_request compiles on the spot, a stall of up to half a second each.
enum { MAX_POINT_PENDING = 4 };

const SceGxmProgram* vita_shader_GetVS( u32 Mask, xbool bPointLights )
{
    const u32 Variant = bPointLights ? 1u : 0u;
    const s32 i = FindVS( Mask, Variant );
    if( i >= 0 )
    {
        if( s_VS[i].Ticket && !vita_shader_poll( s_VS[i].Ticket, &s_VS[i].pProgram ) )
            s_VS[i].Ticket = 0;
        return s_VS[i].pProgram;
    }
    if( bPointLights && (s_nVS >= MAX_VS || vita_shader_pending() >= MAX_POINT_PENDING) )
        return NULL;
    s32 Ticket = 0;

    char Name[32];
    x_sprintf( Name, bPointLights ? "xvs_%08x_pl" : "xvs_%08x", Mask );
    vs::desc D;
    D.Mask = Mask;
    const SceGxmProgram* p = NULL;
    if( !StitchVS( D ) )
    {
        vita_log( VB_INFO, "shaders: %s: not stitched: %s", Name, s_WorkWhy[0] ? s_WorkWhy : "longer than 16 KiB" );
        s_Stats.Failed++;
    }
    else
    {
        xsh_cg_options Opt;
        x_memset( &Opt, 0, sizeof(Opt) );
        Opt.bgra_v3 = D.oPos_Rigid;         // rigid: v3 is the D3DCOLOR stream
        Opt.point_lights = bPointLights ? 1 : 0;
        // Stream layouts (shader_mgr.inl declarations, as the Vita copies them):
        // rigid  FLOAT3 pos, S8N x4 normal, FLOAT2 uv, U8N x4 colour
        // skin   FLOAT3 pos, S8N x4 normal, FLOAT4 uv/weights, FLOAT2 bones
        static const int s_Rigid[4] = { 3, 4, 2, 4 };
        static const int s_Skin [4] = { 3, 4, 4, 2 };
        const int* pSize = D.oPos_Rigid ? s_Rigid : D.oPos_Skin ? s_Skin : NULL;
        if( pSize )
            for( s32 i = 0; i < 4; i++ )
                Opt.v_size[i] = pSize[i];
        SceInt64 T0 = sceKernelGetProcessTimeWide();
        p = Compile( Name, FALSE, Opt, s_bPreparing ? NULL : &Ticket );
        if( !s_bPreparing )
            vita_log( VB_CPU, "shaders: %s is not in the Xbox's shipped list: %s in %d ms", Name,
                      Ticket ? "queued for a background compile" : "built on first use",
                      (s32)((sceKernelGetProcessTimeWide() - T0) / 1000) );
    }
    // failures are kept too, so a bad mask is reported once
    if( s_nVS < MAX_VS )
    {
        s_VS[s_nVS].Mask     = Mask;
        s_VS[s_nVS].Variant  = Variant;
        s_VS[s_nVS].pProgram = p;
        s_VS[s_nVS].Ticket   = Ticket;
        AddIndex( s_VSIndex, LookupHash( Mask, 0, Variant ), s_nVS );
        s_nVS++;
    }
    return p;
}

const SceGxmProgram* vita_shader_GetPS( u64 Mask, u32 Variant )
{
    const s32 i = FindPS( Mask, Variant );
    if( i >= 0 )
    {
        if( s_PS[i].Ticket && !vita_shader_poll( s_PS[i].Ticket, &s_PS[i].pProgram ) )
            s_PS[i].Ticket = 0;
        return s_PS[i].pProgram;
    }
    if( (Variant & PS_POINT_LIGHTS) && (s_nPS >= MAX_PS || vita_shader_pending() >= MAX_POINT_PENDING) )
        return NULL;
    s32 Ticket = 0;

    char Name[40];
    x_sprintf( Name, "xps_%08x%08x_v%03x", (u32)(Mask >> 32), (u32)Mask, Variant );
    ps::desc D;
    D.Mask = Mask;
    u32 Stages = 0;
    const SceGxmProgram* p = NULL;
    if( !StitchPS( D, Stages ) )
    {
        vita_log( VB_INFO, "shaders: %s: not stitched: %s", Name, s_WorkWhy[0] ? s_WorkWhy : "longer than 16 KiB" );
        s_Stats.Failed++;
    }
    else
    {
        xsh_cg_options Opt;
        x_memset( &Opt, 0, sizeof(Opt) );
        Opt.cube_stages = PS_VARIANT_CUBE( Variant ) & Stages;
        Opt.kill_stages = PS_VARIANT_KILL( Variant ) & Stages;
        Opt.alpha_test  = (Variant & PS_ALPHA_TEST) ? 1 : 0;
        Opt.const_alpha = (Variant & PS_CONST_ALPHA) ? 1 : 0;
        Opt.point_lights = !(Variant & PS_POINT_LIGHTS) ? 0 : (Variant & PS_POINT_ONE) ? 1 : 3;
        SceInt64 T0 = sceKernelGetProcessTimeWide();
        p = Compile( Name, TRUE, Opt, s_bPreparing ? NULL : &Ticket );
        if( !s_bPreparing )
            vita_log( VB_CPU, "shaders: %s is not in the Xbox's shipped list: %s in %d ms", Name,
                      Ticket ? "queued for a background compile" : "built on first use",
                      (s32)((sceKernelGetProcessTimeWide() - T0) / 1000) );
    }
    if( s_nPS < MAX_PS )
    {
        s_PS[s_nPS].Mask     = Mask;
        s_PS[s_nPS].Variant  = Variant;
        s_PS[s_nPS].pProgram = p;
        s_PS[s_nPS].Ticket   = Ticket;
        AddIndex( s_PSIndex, LookupHash( (u32)Mask, (u32)(Mask >> 32), Variant ), s_nPS );
        s_nPS++;
    }
    return p;
}

//==============================================================================
//  Boot
//==============================================================================

#define SHADER_ROOT "C:\\GameData\\A51\\Release\\Xbox"

// The Xbox's prebuilt lists: u32 count, u32 microcode size, then one record
// per shader whose first bytes are its flag mask (u64 pixel, u32 vertex),
// 32 bytes per pixel record and 28 per vertex record (measured from the
// shipped files; the records are shader_mgr.inl's ps::detail / vs::detail).
static s32 ReadMasks( const char* pFile, s32 RecordSize, s32 MaskSize, u64* pOut, s32 Max )
{
    X_FILE* f = x_fopen( xfs( "%s\\%s", SHADER_ROOT, pFile ), "rb" );
    if( !f )
    {
        vita_log( VB_INFO, "shaders: %s\\%s not found (BOOT.DFS not mounted?)", SHADER_ROOT, pFile );
        return 0;
    }
    u32 Head[2] = { 0, 0 };
    x_fread( Head, sizeof(Head), 1, f );
    s32 n = 0;
    u8  Rec[32];
    for( u32 i = 0; i < Head[0] && n < Max; i++ )
    {
        if( x_fread( Rec, RecordSize, 1, f ) != 1 )
            break;
        u64 m = 0;
        x_memcpy( &m, Rec, MaskSize );
        pOut[n++] = m;
    }
    x_fclose( f );
    if( n != (s32)Head[0] )
        vita_log( VB_INFO, "shaders: %s lists %u shaders, read %d", pFile, Head[0], n );
    return n;
}

static void DrawProgress( s32 Done, s32 Total )
{
    eng_Begin( "ShaderPrep" );
    const s32 L = 120, R = 520, T = 232, B = 248;
    draw_Rect( irect( L - 2, T - 2, R + 2, B + 2 ), xcolor( 60, 60, 60, 255 ), FALSE );
    s32 X = L + (s32)((s64)(R - L) * Done / (Total > 0 ? Total : 1));
    if( X > L )
        draw_Rect( irect( L, T, X, B ), xcolor( 40, 200, 160, 255 ), FALSE );
    eng_End();
    eng_PageFlip();
}

// Pixel masks whose stage 1 can hold a cube map: the environment materials
// (geom_mgr.inl: FLAG_ENV_CUBE_MAP puts the area cube map on stage 1).
xbool vita_shader_MayUseCube( u64 Mask )
{
    ps::desc D;
    D.Mask = Mask;
    return D.bDiffusePerPixelEnvAdd || D.bDiffusePerPixelEnv || D.bAlphaPerPolyEnv ||
           D.bLit_DiffusePerPixelEnvAdd || D.bLit_DiffusePerPixelEnv || D.bLit_AlphaPerPolyEnv ||
           D.bDiffusePerPolyEnvAdd || D.bDistortEnv;
}

// The masks in the Xbox lists were written by MSVC. GCC must place the
// ps::desc / vs::desc bit-fields at the same bits, or every mask means
// something else; check a few that span the words and groups.
static xbool CheckLayout( void )
{
    ps::desc P;
    vs::desc V;
    P.Mask = 1ull << 32;            if( !P.bProj )              return FALSE;
    P.Mask = 0xFFull << 33;         if( P.iShadow != 0xFF )     return FALSE;
    P.Mask = 1ull << 49;            if( !P.xfc_Fog )            return FALSE;
    P.Mask = 1ull << 63;            if( !P.bCloth )             return FALSE;
    P.Mask = 0xFFFFull;             if( P.MaterialID != 0xFFFF ) return FALSE;
    P.Mask = 3ull << 25;            if( P.Distortion != 3 )     return FALSE;
    V.Mask = 0x7Fu << 19;           if( V.iShadow != 0x7F )     return FALSE;
    V.Mask = 1u << 27;              if( !V.Blitter )            return FALSE;
    V.Mask = 1u << 31;              if( !V.oT3_Mask )           return FALSE;
    return TRUE;
}

void vita_shader_Prepare( void )
{
    if( !CheckLayout() )
    {
        vita_log( VB_INFO, "shaders: ps::desc / vs::desc bit-fields are not at the Xbox's bits: the shipped masks cannot be used" );
        return;
    }

    static u64 s_VSMasks[MAX_VS];
    static u64 s_PSMasks[MAX_PS];
    s32 nVS = ReadMasks( "shaders.vsl", 28, 4, s_VSMasks, MAX_VS );
    s32 nPS = ReadMasks( "shaders.psl", 32, 8, s_PSMasks, MAX_PS / 2 );
    s32 nCube = 0;
    for( s32 i = 0; i < nPS; i++ )
        if( vita_shader_MayUseCube( s_PSMasks[i] ) )
            nCube++;
    s32 Total = nVS + nPS + nCube;
    if( !Total )
        return;

    x_memset( &s_Stats, 0, sizeof(s_Stats) );
    s_bPreparing = TRUE;
    vita_shader_batch( true );              // one pack write at the end, not 404
    SceInt64 T0   = sceKernelGetProcessTimeWide();
    SceInt64 Draw = 0;                      // last progress frame
    s32      Done = 0;

    for( s32 i = 0; i < nVS + nPS + nPS; i++ )
    {
        if( i < nVS )
            vita_shader_GetVS( (u32)s_VSMasks[i] );
        else if( i < nVS + nPS )
            vita_shader_GetPS( s_PSMasks[i - nVS], 0 );
        else if( vita_shader_MayUseCube( s_PSMasks[i - nVS - nPS] ) )
            vita_shader_GetPS( s_PSMasks[i - nVS - nPS], 1u << 1 );
        else
            continue;
        Done++;

        // a frame every 100 ms keeps the bar moving and the watchdog fed
        SceInt64 Now = sceKernelGetProcessTimeWide();
        if( Now - Draw > 100000 )
        {
            DrawProgress( Done, Total );
            Draw = Now;
        }
    }
    vita_shader_batch( false );
    s_bPreparing = FALSE;

    s32 MS = (s32)((sceKernelGetProcessTimeWide() - T0) / 1000);
    vita_log( VB_INFO, "shaders: %d combinations from the Xbox lists (%d vertex, %d pixel, %d pixel with a cube map) ready in %d ms: "
              "%d compiled, %d from the cache, %d failed",
              Total, nVS, nPS, nCube, MS, s_Stats.Compiled, s_Stats.Cached, s_Stats.Failed );
    if( s_Stats.Compiled )
        vita_log( VB_CPU, "shaders: compiling %d took %d ms (%d ms each on average), first launch only",
                  s_Stats.Compiled, (s32)(s_Stats.CompileUS / 1000), (s32)(s_Stats.CompileUS / 1000 / s_Stats.Compiled) );
    if( s_Stats.Cached )
        vita_log( VB_BANDWIDTH, "shaders: reading %d from the card cache took %d ms (%d us each)",
                  s_Stats.Cached, (s32)(s_Stats.CacheUS / 1000), (s32)(s_Stats.CacheUS / s_Stats.Cached) );
}
