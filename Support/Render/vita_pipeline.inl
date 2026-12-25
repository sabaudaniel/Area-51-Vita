//==============================================================================
//
//  vita_pipeline.inl -- the Xbox shader pipeline's rigid path (R4), included by
//  vita_Render.cpp
//
//  Ported from geom_mgr.inl (pipeline_mgr) and shader_mgr.inl (shader_mgr),
//  function by function and in the same order of state changes, so materials
//  choose shaders, blends and lighting exactly as on the Xbox. Direct3D calls
//  go to the state shim (vita_d3d.hpp); the draw turns that state into GXM.
//
//  Differences from the Xbox, each deliberate:
//    - No whole-scene Z-prime pass. The Xbox draws every non-alpha material
//      once for depth (pipeline_mgr::RenderToZBuffer), then draws colour
//      without writing depth. The Vita's GPU removes hidden pixels itself
//      (tile-based deferred rendering), so the extra pass would only cost
//      time: here the colour pass writes depth for those same materials
//      (non-alpha, or FLAG_FORCE_ZFILL). The per-object Z-prime of fading
//      objects (ORDER_ZPRIME) is kept: it decides what a fading object hides.
//    - Not yet on the Vita, each logged once when the game asks for it:
//      shadows, flashlight, detail
//      maps and fog (R6); distortion, glow passes, picture-in-picture (R7);
//      env-mapped decals (drawn as plain diffuse).
//    - R5: skinned meshes follow the Xbox's skinned path (bone palette in
//      vertex constants c[4*slot], directional character lights). Their
//      projected shadows (ApplyProjectedShadows) are R6.
//
//==============================================================================

#define VITA_R4_TODO( pWhat )                                                       \
    do { static xbool s_Logged = FALSE;                                             \
         if( !s_Logged ) { s_Logged = TRUE;                                         \
             vita_log( VB_INFO, "render: %s is not on the Vita yet", pWhat ); } } while( 0 )

//==============================================================================
//  Render passes as jobs (vita_queue.hpp): the pass runs with the view of the
//  moment it was pushed. The instance list and the scratch memory it points to
//  stay as they are until the next BeginNormalRender, which syncs first.
//==============================================================================
struct vita_pass_job
{
    view    View;
    void    (*pPass)( void );
};

static void vita_RunPassJob( const void* pData )
{
    const vita_pass_job& J = *(const vita_pass_job*)pData;
    g_pVitaJobView = &J.View;
    J.pPass();
    g_pVitaJobView = NULL;
}

static void vita_PushPass( void (*pPass)( void ) )
{
    vita_pass_job J;
    J.View  = *eng_GetView();
    J.pPass = pPass;
    vita_queue_push( vita_RunPassJob, &J, sizeof(J) );
}

//==============================================================================
//  Dev split of "geometry: draw" (render::EndNormalRender), every 5 s.
//  config.ini ShaderLookup: 1 = hash index (default), 0 = the old linear search,
//  2 = A/B, the other one every call, so both see the same scene.
//  config.ini DrawState: 1 = send only changed GXM state (default), 0 = all of it
//  on every draw, 2 = A/B every call (ShaderLookup then stays on the hash index).
//  Two calls of eight are sampled in detail (one of each in A/B). Their timers
//  cost time, so the totals come from the other six only.
//==============================================================================
static xbool s_bDrawFast = TRUE;    // this call: repeated pieces keep the last one's setup
#if !defined(X_RETAIL)
s32  vita_config_Int  ( const char* pKey, s32 Default );    // vita_engine.cpp
u32  vita_prof_NowUS  ( void );
static xbool s_bRepeatCheck;        // this call: compare every repeat with the full setup
static u32   s_nRepeatChecked, s_nRepeatBad;
static xbool s_bSplitSample;        // time this call's instances
enum { SPLIT_BAKED, SPLIT_RIGID, SPLIT_SKIN, SPLIT_KINDS }; // baked = rigid with vertex colours
struct vita_split
{
    u32 Calls, TotalUS;                                     // not sampled
    u32 Samples, SampleUS, SortUS, LinkUS, RecvUS;          // sampled
    u32 N[SPLIT_KINDS], US[SPLIT_KINDS], SubmitUS[SPLIT_KINDS];
    u32 Repeats;                                            // all calls: pieces drawn with the last one's setup
};
static vita_split s_Split[2];       // [1] = linear search, or all state sent
static s32        s_DrawState = 1;
static s32        s_FastMode  = 1;  // config.ini DrawFast
static u32        s_iSplit;

struct vita_split_scope             // one instance
{
    s32 Kind; u32 T0, D0;
    vita_split_scope( s32 K ) : Kind( K ), T0( 0 ), D0( 0 )
    {
        if( s_bSplitSample ) { D0 = vita_d3d_SubmitUS(); T0 = vita_prof_NowUS(); }
    }
    ~vita_split_scope()
    {
        if( !s_bSplitSample ) return;
        vita_split& S = s_Split[s_iSplit];
        S.US[Kind]       += vita_prof_NowUS() - T0;
        S.SubmitUS[Kind] += vita_d3d_SubmitUS() - D0;
        S.N[Kind]++;
    }
};
struct vita_split_time              // one part
{
    u32& Sum; u32 T0;
    vita_split_time( u32& S ) : Sum( S ), T0( s_bSplitSample ? vita_prof_NowUS() : 0 ) {}
    ~vita_split_time() { if( s_bSplitSample ) Sum += vita_prof_NowUS() - T0; }
};
#define VITA_SPLIT_INST( k )    vita_split_scope _SplitInst( k )
#define VITA_SPLIT_TIME( f )    vita_split_time  _SplitTime( s_Split[s_iSplit].f )

static u32 s_SplitT0;
static void vita_split_Begin( void )
{
    static s32 s_Mode = -1;
    static u32 s_Call;
    if( s_Mode < 0 )
    {
        s_Mode = vita_config_Int( "ShaderLookup", 1 );
        s_DrawState = vita_config_Int( "DrawState", 1 );
        s_FastMode = vita_config_Int( "DrawFast", 1 );
        if( s_FastMode == 2 )
            s_DrawState = 1;            // one A/B at a time
        if( s_FastMode == 2 || s_DrawState == 2 )
            s_Mode = 1;
        vita_log( VB_INFO, "geometry split: DrawFast = %d (1 repeated pieces keep the setup, 0 full setup, 2 A/B every call + check)", (int)s_FastMode );
        vita_log( VB_INFO, "geometry split: DrawState = %d (1 changed state only, 0 all of it, 2 A/B every call)", (int)s_DrawState );
        const u32 T0 = vita_prof_NowUS();
        for( s32 i = 0; i < 1000; i++ )
            vita_prof_NowUS();
        vita_log( VB_INFO, "geometry split: ShaderLookup = %d (1 hash, 0 linear, 2 A/B every call); one clock read costs %u ns",
                  (int)s_Mode, vita_prof_NowUS() - T0 );
    }
    s_Call++;
    s_iSplit = (s_Mode == 2) ? (s_Call & 1) : (s_Mode == 0) ? 1 : 0;
    vita_shader_SetLinearLookup( s_iSplit != 0 );
    if( s_DrawState == 2 || s_FastMode == 2 )
        s_iSplit = s_Call & 1;
    s_bDrawFast    = (s_FastMode == 2) ? (s_iSplit == 0) : (s_FastMode != 0);
    s_bRepeatCheck = (s_FastMode == 2) && (s_Call % 66) == 2;       // even: a call with the shortcut
    vita_d3d_SetStateCache( (s_DrawState == 2) ? (s_iSplit == 0) : (s_DrawState != 0) );
    s_bSplitSample = !s_bRepeatCheck && (s_Call & 7) < 2;
    vita_d3d_SetTiming( s_bSplitSample );
    s_SplitT0 = vita_prof_NowUS();
}

static void vita_split_End( void )
{
    const u32 Now = vita_prof_NowUS();
    vita_split& S = s_Split[s_iSplit];
    if( s_bRepeatCheck )      ;         // the check's time is not the pass's
    else if( s_bSplitSample ) { S.Samples++; S.SampleUS += Now - s_SplitT0; }
    else                      { S.Calls++;   S.TotalUS  += Now - s_SplitT0; }
    s_bSplitSample = FALSE;
    s_bRepeatCheck = FALSE;
    vita_d3d_SetTiming( FALSE );

    static u32 s_LogUS;
    if( Now - s_LogUS < 5000000 )
        return;
    s_LogUS = Now;
    for( s32 m = 0; m < 2; m++ )
    {
        const vita_split& P = s_Split[m];
        if( !P.Calls && !P.Samples )
            continue;
        const f32 k = P.Samples ? 0.001f / P.Samples : 0.0f;
        const f32 n = P.Samples ? 1.0f / P.Samples : 0.0f;
        vita_log( VB_INFO, "geometry split, %s: total %.2f ms (%u calls) | sampled (%u): %.2f ms = baked %.2f (%.0f inst, submit %.2f) "
                  "+ rigid %.2f (%.0f inst, submit %.2f) + skin %.2f (%.0f inst, submit %.2f) + shadow receive %.2f + sort %.2f + rest; link %.2f; %.0f repeats per call",
                  (s_FastMode == 2) ? (m ? "full" : "repeat") : (s_DrawState == 2) ? (m ? "allstate" : "changed") : (m ? "linear" : "hash"), P.Calls ? P.TotalUS * 0.001f / P.Calls : 0.0f, P.Calls, P.Samples, P.SampleUS * k,
                  P.US[0] * k, P.N[0] * n, P.SubmitUS[0] * k, P.US[1] * k, P.N[1] * n, P.SubmitUS[1] * k,
                  P.US[2] * k, P.N[2] * n, P.SubmitUS[2] * k, P.RecvUS * k, P.SortUS * k, P.LinkUS * k,
                  (f32)P.Repeats / MAX( 1u, P.Calls + P.Samples ) );
    }
    if( s_FastMode == 2 )
        vita_log( VB_INFO, "geometry split: repeats checked against the full setup so far: %u, different: %u", s_nRepeatChecked, s_nRepeatBad );
    x_memset( s_Split, 0, sizeof(s_Split) );
}
#else
#define VITA_SPLIT_INST( k )
#define VITA_SPLIT_TIME( f )
static void vita_split_Begin( void ) {}
static void vita_split_End  ( void ) {}
#endif

//------------------------------------------------------------------------------
//  Lights (Xbox: xbox_render.hpp). Built per instance in scratch memory by
//  platform_CalculateRigidLighting / platform_CalculateSkinLighting.
//------------------------------------------------------------------------------

struct lights
{
    struct point
    {
        vector4 Pos;        // W = radius
        vector4 Col;
    };
    struct dir
    {
        vector4 Dir;
        vector4 Col;
    };

    vector4 Ambient;
    u32     Count;
    union
    {
        point*  pPoint;
        void*   pBoth;
        dir*    pDir;
    };
};

//==============================================================================
//  shader_mgr: the parts the rigid path uses (shader_mgr.inl)
//==============================================================================

struct pipeline_mgr;
extern pipeline_mgr* g_pPipeline;

struct shader_mgr
{
    vs::desc    m_VSFlags;
    ps::desc    m_PSFlags;
    f32         m_WhiteConst;
    f32         m_FixedAlpha;

    void        SetWhiteConst   ( f32 W )   { m_WhiteConst = W; }
    void        SetFixedAlpha   ( f32 A )   { m_FixedAlpha = A; }
    void        Begin           ( void );
    void        End             ( void );
    u32         Link            ( vs::desc& VSFlags, ps::desc& PSFlags );
    u32         Link            ( u32 MtxCount, const matrix4* pMtx, vs::desc& VSFlags, const vector4* pAmbient, ps::desc& PSFlags );
    s32         SetPointLights  ( const lights* pLights, const matrix4& L2W );
    void        SetDirLights    ( const lights* pLights );
};

static shader_mgr   s_VitaShaderMgr;
shader_mgr*         g_pShaderMgr = &s_VitaShaderMgr;

void shader_mgr::Begin( void )
{
    // D3DSCM_192CONSTANTS: the register file already spans c-96..c95
    m_VSFlags.clear();
    m_PSFlags.clear();
    g_RenderState.Set( D3DRS_FOGENABLE, FALSE );
}

void shader_mgr::End( void )
{
    g_RenderState.Set( D3DRS_SPECULARENABLE, FALSE );
    g_RenderState.Set( D3DRS_FOGENABLE, FALSE );
    m_PSFlags.clear();
    m_VSFlags.clear();
    for( s32 i = 0; i < 4; i++ )
        g_Texture.Clear( i );
}

//------------------------------------------------------------------------------

static vector4       s_C0( 0.0f, 0.0f, 0.0f, 1.0f );
static vector4       s_C1( 0.5f, 0.5f, 0.5f, 0.5f );
static vector4       s_C2( 0.0f, 0.0f, 0.0f, 0.0f );
static const vector4 s_C5( 0.0f, 0.0f, 0.0f, 1.0f );

static xbool PipelineAlphaBlend( void );    // g_pPipeline->m_bAlphaBlend

static void LoadConstants( ps::desc PSFlags, f32 FixedAlpha )
{
    // Diffuse consts /////////////////////////////////////////////////////////
    if( PSFlags.bPerPixelLitPunchthru )
    {
        s_C0.GetW() = 0.0f;
        const f32 Scalar = 0.5f / 255.0f;
        s_C0.GetZ() = 0.5f - Scalar;        // adjust for rounding error in pixel shader hardware
        s_C1.GetW() = 1.0f;
    }
    else
    {
        if( PSFlags.bShadow ||
            (PSFlags.bDiffuse && !PSFlags.bPerPixelLitProj && !PipelineAlphaBlend()) )
        {
            s_C0.GetW() = 0.0f;
            s_C0.GetZ() = 0.0f;
        }
        else
        {
            s_C0.GetW() = 1.0f;
            s_C0.GetZ() = 0.0f;
        }
        s_C1.GetW() = 0.5f;
    }

    // Alpha fading ///////////////////////////////////////////////////////////
    g_pd3dDevice->SetPixelShaderConstant( 5, &s_C5, 1 );

    // Env mapping ////////////////////////////////////////////////////////////
    if( !(PSFlags.bDiffusePerPixelEnv || PSFlags.bDiffusePerPixelEnvAdd) && PSFlags.bAlphaPerPolyEnv )
    {
        s_C0.GetW() = FixedAlpha;
        s_C0.GetZ() = 1.0f;
    }
    if( PSFlags.bDiffusePerPolyEnvAdd )
    {
        f32 Const[4] = { 0.0f, 0.0f, 0.0f, FixedAlpha };
        g_pd3dDevice->SetPixelShaderConstant( 2, Const, 1 );
    }

    // Shadow consts //////////////////////////////////////////////////////////
    if( PSFlags.oT1Shadow || PSFlags.oT2Shadow || PSFlags.oT3Shadow )
        s_C0.GetW() = 0.5f;
    g_pd3dDevice->SetPixelShaderConstant( 0, &s_C0, 1 );
    g_pd3dDevice->SetPixelShaderConstant( 1, &s_C1, 1 );

    // Forced glows ///////////////////////////////////////////////////////////
    if( PSFlags.bForcedGlow )
    {
        static f32 Ambient[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
        g_pd3dDevice->SetPixelShaderConstant( 6, Ambient, 1 );
        g_RenderState.Set( D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_ALL );
    }

    // Detail map consts //////////////////////////////////////////////////////
    if( PSFlags.bDetailMap )
    {
        static const f32 Int = 4.0f;
        s_C2.GetW() = Int;
    }
}

static u32 s_nLinks;                    // every shader link (repeated pieces)

u32 shader_mgr::Link( vs::desc& VSFlags, ps::desc& PSFlags )
{
    s_nLinks++;
    xbool bCanContinue = TRUE;

    // VERTEX SHADER **********************************************************
    if( VSFlags.Mask )
    {
        if( !vita_shader_GetVS( VSFlags.Mask ) )
            bCanContinue = FALSE;
        static f32 Lum = 0.05f;
        const vector4 LumConst( Lum, Lum, Lum, 0.0f );
        g_pd3dDevice->SetVertexShaderConstant( -50, &LumConst, 1 );
        if( VSFlags.oD0_WhiteLight )
        {
            const vector4 Light( m_WhiteConst, m_WhiteConst, m_WhiteConst, m_WhiteConst );
            g_pd3dDevice->SetVertexShaderConstant( -7, &Light, 1 );
        }
        m_VSFlags.Mask = VSFlags.Mask;
    }
    else
        m_VSFlags.clear();

    // PIXEL SHADER ***********************************************************
    if( PSFlags.Mask )
    {
        // special force diffuse case
        if( !PSFlags.MaterialID && PSFlags.bForcedGlow )
            PSFlags.bDiffuse = true;
        if( !vita_shader_GetPS( PSFlags.Mask, 0 ) )
            bCanContinue = FALSE;
        m_PSFlags = PSFlags;
        LoadConstants( PSFlags, m_FixedAlpha );
    }
    else
        m_PSFlags.clear();

    // DEFAULT TO DIFFUSE (This is bad) ****************************************
    if( !bCanContinue )
    {
        ps::desc PS; PS.clear();
        vs::desc VS; VS.clear();
        g_TextureStageState.Set( 0, D3DTSS_ALPHAKILL, D3DTALPHAKILL_DISABLE );
        g_RenderState.Set( D3DRS_ALPHABLENDENABLE, FALSE );
        VS.oPos       = m_VSFlags.oPos;
        VS.oT0_Normal = true;
        PS.bDiffuse   = true;
        PS.xfc_Std    = true;
        static s32 s_nTold;             // it can happen for every draw: 20 lines are enough
        if( !vita_shader_pending() && s_nTold < 20 && ++s_nTold )   // TARGET_VITA: not while a shader compiles in the background
            vita_log( VB_INFO, "render: shader masks VS 0x%08X / PS 0x%08X%08X not built: drawn as plain diffuse, as the Xbox does",
                      VSFlags.Mask, (u32)(PSFlags.Mask >> 32), (u32)PSFlags.Mask );
        return Link( VS, PS );
    }
    vita_d3d_SetShaders( m_VSFlags.Mask, m_PSFlags.Mask );
    return 0;
}

u32 shader_mgr::Link( u32 MtxCount, const matrix4* pMtx, vs::desc& VSFlags, const vector4* pAmbient, ps::desc& PSFlags )
{
    u32 Address = Link( VSFlags, PSFlags );
    if( VSFlags.Mask )
    {
        s32 ConstAddr = 96;
        for( u32 i = 0; i < MtxCount; i++ )
        {
            ConstAddr -= 4;
            ASSERT( ConstAddr >= 83 );
            g_pd3dDevice->SetVertexShaderConstant( ConstAddr, &pMtx[i], 4 );
        }
        const vector4 Void( 1.0f, 1.0f, 1.0f, 1.0f );
        if( !pAmbient )
            pAmbient = &Void;
        g_pd3dDevice->SetVertexShaderConstant( 83, pAmbient, 1 );
    }
    return Address;
}

// Point lights per pixel (the Xbox's light map pass, RenderToLightMap, in the one pass).
// config.ini PointLightPixel: 1 per pixel (default), 0 per vertex. Read at the first use.
s32 vita_config_Int( const char* pKey, s32 Default );    // vita_engine.cpp
static xbool s_bPointPixel = TRUE;

static void vita_InitPointPixel( void )
{
    static xbool s_bRead = FALSE;
    if( s_bRead )
        return;
    s_bRead = TRUE;
    s_bPointPixel = vita_config_Int( "PointLightPixel", 1 ) != 0;
    vita_log( VB_GPU, "point lights: per %s", s_bPointPixel ? "pixel" : "vertex" );
}

s32 shader_mgr::SetPointLights( const lights* pLights, const matrix4& L2W )
{
    ASSERT( pLights );
    s32 iResult = 0;
    matrix4 Mtx( L2W );
    Mtx.InvertRT();
    vector4 Const[6];
    x_memset( &Const, 0, sizeof(Const) );
    f32 Extra[4] = { 0.5f, 0.0f, 0.0f, 1.0f };
    s32 n = pLights->Count;
    if( n )
    {
        ASSERT( n <= 3 );
        iResult = n;
        for( s32 i = 0; i < n; i++ )
        {
            lights::point& Light = pLights->pPoint[i];
            {
                f32 R = Light.Pos.GetW();
                Light.Pos.GetW() = 1.0f;
                Const[i*2+0] = Mtx.Transform( Light.Pos );
                Const[i*2+0].GetW() = R;
                Light.Pos.GetW() = R;
            }
            Const[i*2+1].GetX() = Light.Col.GetX();
            Const[i*2+1].GetY() = Light.Col.GetY();
            Const[i*2+1].GetZ() = Light.Col.GetZ();
            Const[i*2+1].GetW() = 1.0f;
        }
        g_pd3dDevice->SetVertexShaderConstant( 84, Const, 6 );
        g_pd3dDevice->SetVertexShaderConstant( -1, Extra, 1 );
        if( s_bPointPixel )
        {
            // the same lights for the pixel programs: c16.. position and 1/R, c19.. colour
            vector4 Pix[6];
            x_memset( &Pix, 0, sizeof(Pix) );
            for( s32 i = 0; i < n; i++ )
            {
                const f32 R = Const[i*2+0].GetW();
                Pix[i]   = Const[i*2+0];
                Pix[i].GetW() = (R > 0.0f) ? 1.0f / R : 0.0f;
                Pix[i+3] = Const[i*2+1];
            }
            g_pd3dDevice->SetPixelShaderConstant( 16, Pix, 6 );
        }
    }
    return iResult;
}

// shader_mgr.inl: up to 4 directional lights as two matrices at c84
void shader_mgr::SetDirLights( const lights* pLights )
{
    matrix4 Mtx[2];
    x_memset( &Mtx, 0, sizeof(Mtx) );
    const s32 n = MIN( 4, (s32)pLights->Count );
    for( s32 i = 0; i < n; i++ )
    {
        const lights::dir& Light = pLights->pDir[i];
        Mtx[0]( i, 0 ) = Light.Dir.GetX();
        Mtx[0]( i, 1 ) = Light.Dir.GetY();
        Mtx[0]( i, 2 ) = Light.Dir.GetZ();
        Mtx[1]( 0, i ) = Light.Col.GetX();
        Mtx[1]( 1, i ) = Light.Col.GetY();
        Mtx[1]( 2, i ) = Light.Col.GetZ();
        Mtx[1]( 3, i ) = 0.0f;
    }
    g_pd3dDevice->SetVertexShaderConstant( 84, Mtx, 8 );
}

//==============================================================================
//  pipeline_mgr: the rigid path (geom_mgr.inl)
//==============================================================================

static bbox s_CurrentBBox;              // xbox_platform.inl: the geometry being drawn
static xbool s_DetailMapPresent;        // xbox_platform.inl: the material has a detail map
static s32   s_DetailDraws;             // R6b: detail-mapped draws since the last frame-timing log
static s32   s_SpotDraws;               // R6c: flashlight/projector-lit draws since the last log

// geom_mgr.inl xbox_CalcDistance: view-space depth of the near edge of the bounding sphere
static f32 vita_CalcDistance( const matrix4& L2W, const bbox& B )
{
    vector3 Center( B.GetCenter() );
    const f32 Radius = B.GetRadius();
    Center = vita_RenderView()->GetW2V() * (L2W * Center);
    f32 MinZ = Center.GetZ() - Radius;
    if( MinZ < 0.01f ) MinZ = 0.01f;
    return MinZ;
}

// xbox_platform.inl: detail maps only on near instances
static const f32 VITA_DETAIL_DIST = 1200.0f;     // xbox_platform.inl fDist
s32 vita_config_Int( const char* pKey, s32 Default );    // vita_engine.cpp

// Vita: detail fades to neutral over this many units before the cut-off (config.ini DetailFade)
static f32 vita_DetailFade( void )
{
    static f32 Fade = -1.0f;
    if( Fade < 0.0f )
    {
        s32 v = vita_config_Int( "DetailFade", 900 );
        v = (v < 0) ? 0 : ((v > 1200) ? 1200 : v);
        Fade = (f32)v;
        vita_log( VB_INFO, "detail: fade over the last %d of %d units", (int)v, (int)VITA_DETAIL_DIST );
    }
    return Fade;
}

static void vita_FlagDetail( render_instance& Inst )
{
    static const f32 fDist = VITA_DETAIL_DIST;
    if( s_DetailMapPresent && (vita_CalcDistance( *Inst.Data.Rigid.pL2W, s_CurrentBBox ) < fDist) )
        Inst.Flags |= render::INSTFLAG_DETAIL;
}
static xbool s_bForcedToGlow;

// R8b distortion (cloaked actors and their weapons, Material_Distortion meshes).
// The Xbox copies the frame drawn so far into a 448x336 texture (0.7 of 640x480)
// and draws each distorted mesh sampling it at its screen position pushed along
// its eye-space normal (VS0017, PS0029). The Vita copies the display buffer once
// per frame into a 672x381 target (0.7 of 960x544) by splitting the scene (R7).
// Half size (480x272) was tried: too soft (user, 2026-12-22).
static const s32 VITA_DISTORT_W = 672;
static const s32 VITA_DISTORT_H = 381;
static s32   s_DistortID     = -1;      // VRAM ID of the copy; 0 = could not be made
static xbool s_bDistortReady = FALSE;   // this frame's copy exists: distorted meshes draw
static u32   s_DistortFrame  = 0xFFFFFFFF;
static s32   s_DistortStats[4];         // copies, draws, frames without a copy (depth not kept yet), reuses

//------------------------------------------------------------------------------
//  Repeated pieces (Vita-only, config.ini DrawFast). Instances are sorted by material and
//  mesh, so most rigid ones need the setup of the one before them: BeginPass is skipped and
//  only what belongs to the instance is sent (RepeatPass). s_Repeat is the last full setup;
//  a new material, a new pass or any other shader link ends it.
//------------------------------------------------------------------------------

struct vita_repeat
{
    xbool       bValid;
    u32         nLinks;                 // s_nLinks after that setup
    u32         Flags;                  // that instance's render flags
    xbool       bLights;                // it had dynamic point lights
    xbool       bColours;               // it had baked vertex colours
    vs::desc    VSFlags;                // what BeginPass linked
    ps::desc    PSFlags;
};
static vita_repeat s_Repeat;

// Can Inst be drawn with the setup in R? Same material, nothing linked since (the caller
// checked). RepeatPass sends: the matrices, point light constants, UV offset, vertex colours.
static xbool vita_SameSetup( const vita_repeat& R, const render_instance& Inst )
{
    // The flags BeginPass reads. Not CLIPPED: it changes nothing in the setup.
    const u32 Mask = render::GLOWING | render::INSTFLAG_FILTERLIGHT | render::INSTFLAG_SPOTLIGHT |
                     render::INSTFLAG_SHADOW_PASS | render::INSTFLAG_DETAIL;
    if( (R.Flags | Inst.Flags) & render::FADING_ALPHA )
        return FALSE;                   // each has its own fade amount and blend state
    return ((R.Flags ^ Inst.Flags) & Mask) == 0
        && R.bLights  == (Inst.pLighting != NULL)
        && R.bColours == (Inst.Data.Rigid.pColInfo != NULL);
}

struct pipeline_mgr
{
    // Render.cpp reads these directly
    xbool           m_bPipActive;                   // picture-in-picture pass (R7)

    vs::desc        m_VSFlags;
    ps::desc        m_PSFlags;
    void*           m_pLightData;
    s32             m_iSubMesh;
    geom*           m_pActiveRigidGeom;
    xbool           m_bUseRigidGeom;
    render_instance* m_pInst;
    matrix4         m_L2W;
    s32             m_AlphaFade;
    f32             m_TintColour[4];

    xbool           m_bAlphaBlend;
    xbool           m_bIsPunchthru;
    xbool           m_bForceZFill;
    xbool           m_bIsDiffIllum;
    xbool           m_bSelfIllumUseDiffuse;
    xbool           m_bIsSelfIllum;
    xbool           m_bDirtySelfIllum;
    xbool           m_bZPrime;
    xbool           m_bMatCanReceiveShadow;
    xbool           m_bUsingPIP;
    xbool           m_bSkipMaterial;                // Vita: a material type not drawn yet
    f32             m_DetailScale;
    f32             m_FixedAlpha;
    u32             m_MaterialFlags;
    s32             m_MaterialType;
    const xbitmap*  m_pEnvironmentMap;
    s32             m_pDetailMap;                   // VRAM ID (Xbox: a texture pointer)
    radian3         m_NormalRot;                    // distortion: rotation of the normals (cloak pain)

                    pipeline_mgr        ( void ) { x_memset( this, 0, sizeof(*this) ); }

    xbool           SetZMaterial        ( const material& Material );
    void            BeginNormalRender   ( void );
    void            BeginRigid          ( geom* pGeom, s32 iSubMesh );
    void            BeginSkin           ( geom* pGeom, s32 iSubMesh );
    void            End                 ( void );
    void            SetZPrime           ( xbool bZPrime );
    void            SetupEnvMap         ( u32 Flags, const xbitmap* pEnvironmentMap, const xbitmap* pDiffuseMap );
    void            SetMaterial         ( const material& Material );
    void            SetupL2W            ( render_instance& Inst, vs::desc& VSFlags, ps::desc& PSFlags );
    void            RenderInstance      ( xbool bRepeat = FALSE );
    void            RepeatPass          ( render_instance& Inst );
    void            RenderToPrimary     ( render_instance& Inst );
    xbool           BeginPass           ( render_instance& Inst );
    vector4*        SetupLighting       ( vs::desc& VSFlags, ps::desc& PSFlags );
    void            AddFilterLight      ( ps::desc& PSFlags );
    void            AddDetailMap        ( vs::desc& VSFlags, ps::desc& PSFlags );
    xbool           AddFlashlight       ( vs::desc& VSFlags, ps::desc& PSFlags );
    void            SetupCubeConsts     ( vs::desc& VSFlags );
    void            SetupTexConsts      ( ps::desc& PSFlags );
    void            SetupChannels       ( vs::desc& VSFlags, ps::desc& PSFlags );
    void            SetDefaultDistortion( void );
    void            SetEnvDistortion    ( void );
    void            DrawDistortion      ( vs::desc& VSFlags, ps::desc& PSFlags );
};

static pipeline_mgr s_VitaPipeline;
pipeline_mgr*       g_pPipeline = &s_VitaPipeline;

static xbool PipelineAlphaBlend( void ) { return g_pPipeline->m_bAlphaBlend; }

//------------------------------------------------------------------------------

xbool pipeline_mgr::SetZMaterial( const material& Material )
{
    // Only the whole-scene Z-prime pass calls this; the Vita does not run it
    // (see the top of this file), so nothing is drawn.
    (void)Material;
    return FALSE;
}

void pipeline_mgr::BeginNormalRender( void )
{
    s_Repeat.bValid = FALSE;
    g_RenderState.Set( D3DRS_SHADEMODE, D3DSHADE_GOURAUD );
    g_RenderState.Set( D3DRS_STENCILENABLE, FALSE );
    // Direct3D's defaults for what the Xbox renderer never sets
    g_RenderState.Set( D3DRS_ZFUNC, D3DCMP_LESSEQUAL );
    g_RenderState.Set( D3DRS_ZENABLE, TRUE );
    g_RenderState.Set( D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_ALL );
    static f32 fBias = -1.5f;
    s_bForcedToGlow = FALSE;
    m_pLightData    = NULL;
    for( s32 i = 0; i < 4; i++ )
    {
        g_TextureStageState.Set( i, D3DTSS_MIPMAPLODBIAS, *((u32*)(&fBias)) );
        g_TextureStageState.Set( i, D3DTSS_VITA_LODBIAS, 0 );
        g_TextureStageState.Set( i, D3DTSS_ALPHAKILL, D3DTALPHAKILL_DISABLE );
        g_TextureStageState.Set( i, D3DTSS_MAGFILTER, D3DTEXF_LINEAR );
        g_TextureStageState.Set( i, D3DTSS_MINFILTER, D3DTEXF_LINEAR );
        g_TextureStageState.Set( i, D3DTSS_ADDRESSU,  D3DTADDRESS_WRAP );
        g_TextureStageState.Set( i, D3DTSS_ADDRESSV,  D3DTADDRESS_WRAP );
        g_TextureStageState.Set( i, D3DTSS_ADDRESSW,  D3DTADDRESS_WRAP );
        g_TextureStageState.Set( i, D3DTSS_MIPFILTER, D3DTEXF_LINEAR );
    }
}

void pipeline_mgr::BeginRigid( geom* pGeom, s32 iSubMesh )
{
    m_VSFlags.oPos       = 0;
    m_VSFlags.oPos_Rigid = true;
    m_pLightData         = NULL;
    m_iSubMesh           = iSubMesh;
    m_pActiveRigidGeom   = pGeom;
    m_bUseRigidGeom      = 1;
}

void pipeline_mgr::BeginSkin( geom* pGeom, s32 iSubMesh )
{
    m_VSFlags.oPos      = 0;
    m_VSFlags.oPos_Skin = true;
    m_pLightData        = NULL;
    m_iSubMesh          = iSubMesh;
    m_pActiveRigidGeom  = pGeom;
    m_bUseRigidGeom     = 0;
}

void pipeline_mgr::End( void )
{
}

void pipeline_mgr::SetZPrime( xbool bZPrime )
{
    s_Repeat.bValid = FALSE;
    if( bZPrime )
    {
        // setup pure z priming states
        g_RenderState.Set( D3DRS_DESTBLEND, D3DBLEND_ZERO );
        g_RenderState.Set( D3DRS_ZFUNC, D3DCMP_LESSEQUAL );
        g_RenderState.Set( D3DRS_ALPHABLENDENABLE, FALSE );
        g_RenderState.Set( D3DRS_COLORWRITEENABLE, FALSE );
        g_RenderState.Set( D3DRS_SRCBLEND, D3DBLEND_ONE );
        g_RenderState.Set( D3DRS_CULLMODE, D3DCULL_CW );
        g_RenderState.Set( D3DRS_ZWRITEENABLE, TRUE );
        m_VSFlags.clear();
        m_PSFlags.clear();
        g_pShaderMgr->SetWhiteConst( 1.0f );
        m_VSFlags.oD0_WhiteLight = true;
    }
    m_bZPrime       = bZPrime;
    m_bSkipMaterial = FALSE;
}

// The area's cube map for the environment materials, 0 for none (then plain diffuse).
// Dev switch config.ini ReflectionsAB = 1: off for 600 frames, then on for 600.
static s32 vita_ReflectionCube( void )
{
    static s32 s_AB = -1;
    if( s_AB < 0 )
        s_AB = vita_config_Int( "ReflectionsAB", 0 );
    xbool bOn = TRUE;
    if( s_AB > 0 )
        bOn = ((vita_gxm_frame_number() / 600) & 1) != 0;
    const s32 ID = s_pCurrCubeMap ? (s32)s_pCurrCubeMap->m_hTexture : 0;

    static s32 s_Logged = -1;
    const s32 State = !ID ? 2 : bOn ? 1 : 0;
    if( State != s_Logged )
    {
        s_Logged = State;
        vita_log( VB_GPU, "reflections: %s from frame %u", !ID ? "no cube map, plain diffuse" : bOn ? "ON" : "OFF", vita_gxm_frame_number() );
    }
    return bOn ? ID : 0;
}

void pipeline_mgr::SetupEnvMap( u32 Flags, const xbitmap* pEnvironmentMap, const xbitmap* pDiffuseMap )
{
    // load stages
    if( pDiffuseMap )
        g_Texture.Set( 0, vram_GetSurface( *pDiffuseMap ) );
    g_TextureStageState.Set( 1, D3DTSS_ADDRESSU, D3DTADDRESS_WRAP );
    g_TextureStageState.Set( 1, D3DTSS_ADDRESSV, D3DTADDRESS_WRAP );
    g_TextureStageState.Set( 1, D3DTSS_ADDRESSW, D3DTADDRESS_WRAP );

    // select mapping: cube or env
    if( Flags & geom::material::FLAG_ENV_CUBE_MAP )
    {
        // ENV_POSITIONS (constants: SetupCubeConsts). SetMaterial checked that there is a cube map.
        g_Texture.Set( 1, (s32)s_pCurrCubeMap->m_hTexture );
        m_VSFlags.oT0_Cube = true;
        return;
    }
    if( pEnvironmentMap )
        g_Texture.Set( 1, vram_GetSurface( *pEnvironmentMap ) );
    if( Flags & geom::material::FLAG_ENV_VIEW_SPACE )
    {
        // ENV_VIEWSPACE
        const view* pView = vita_RenderView();
        matrix4 W2V( pView->GetW2V() );
        g_pd3dDevice->SetVertexShaderConstant( -5, &W2V, 4 );
    }
    else
    {
        // ENV_WORLDSPACE
        matrix4 L2W;
        L2W.Identity();
        g_pd3dDevice->SetVertexShaderConstant( -5, &L2W, 4 );
    }
    m_VSFlags.oT0_Env = true;
}

// R6b diagnostic: average alpha of mip 0 (0..1), or -1 for formats not handled
static f32 vita_AvgAlpha( const xbitmap& B )
{
    const byte* p = B.GetPixelData( 0 );
    const s32 W = B.GetWidth( 0 ), H = B.GetHeight( 0 );
    if( !p || (W <= 0) || (H <= 0) )
        return -1.0f;
    const s32 F = (s32)B.GetFormat();
    const s32 nBlocks = ((W + 3) / 4) * ((H + 3) / 4);
    f64 Sum = 0.0;
    s32 n = 0;
    if( F == xbitmap::FMT_A8 )
        for( s32 i = 0; i < W * H; i++, n++ ) Sum += p[i];
    else if( F == xbitmap::FMT_32_ARGB_8888 )
        for( s32 i = 0; i < W * H; i++, n++ ) Sum += p[i * 4 + 3];
    else if( F == xbitmap::FMT_DXT1 )
        for( s32 b = 0; b < nBlocks; b++, p += 8 )
        {
            const u32 c0 = p[0] | (p[1] << 8), c1 = p[2] | (p[3] << 8);
            const u32 Idx = p[4] | (p[5] << 8) | (p[6] << 16) | ((u32)p[7] << 24);
            for( s32 i = 0; i < 16; i++, n++ )
                Sum += ((c0 <= c1) && (((Idx >> (i * 2)) & 3) == 3)) ? 0 : 255;
        }
    else if( (F == xbitmap::FMT_DXT2) || (F == xbitmap::FMT_DXT3) )
        for( s32 b = 0; b < nBlocks; b++, p += 16 )
            for( s32 i = 0; i < 16; i++, n++ )
                Sum += ((p[i >> 1] >> ((i & 1) * 4)) & 15) * 17;
    else if( (F == xbitmap::FMT_DXT4) || (F == xbitmap::FMT_DXT5) )
        for( s32 b = 0; b < nBlocks; b++, p += 16 )
        {
            const s32 a0 = p[0], a1 = p[1];
            u64 Bits = 0;
            for( s32 k = 0; k < 6; k++ ) Bits |= (u64)p[2 + k] << (8 * k);
            for( s32 i = 0; i < 16; i++, n++ )
            {
                const s32 c = (s32)((Bits >> (3 * i)) & 7);
                s32 a;
                if( c == 0 )        a = a0;
                else if( c == 1 )   a = a1;
                else if( a0 > a1 )  a = ((8 - c) * a0 + (c - 1) * a1) / 7;
                else if( c < 6 )    a = ((6 - c) * a0 + (c - 1) * a1) / 5;
                else                a = (c == 6) ? 0 : 255;
                Sum += a;
            }
        }
    else
        return -1.0f;
    return n ? (f32)(Sum / n / 255.0) : -1.0f;
}

static void vita_LogDetailMap( const xbitmap& B, s32 ID, f32 Scale )
{
    static s32 Seen[64];
    static s32 nSeen = 0;
    for( s32 i = 0; i < nSeen; i++ )
        if( Seen[i] == ID ) return;
    if( nSeen >= 64 ) return;
    Seen[nSeen++] = ID;
    vita_log( VB_INFO, "detail map %d: format %d, %dx%d, %d mips, avg alpha %.3f, scale %.2f",
              ID, (int)B.GetFormat(), B.GetWidth(), B.GetHeight(), B.GetNMips(), vita_AvgAlpha( B ), Scale );
}

void pipeline_mgr::SetMaterial( const material& Material )
{
    s_Repeat.bValid = FALSE;
    m_bSkipMaterial = FALSE;

    // Get maps ///////////////////////////////////////////////////////////////
    texture*       pDiffuse    = Material.m_DiffuseMap.GetPointer();
    const xbitmap* pDiffuseMap = pDiffuse ? &pDiffuse->m_Bitmap : NULL;
    texture*       pEnvironment = Material.m_EnvironmentMap.GetPointer();
    m_pEnvironmentMap = pEnvironment ? &pEnvironment->m_Bitmap : NULL;
    texture*       pDetail     = Material.m_DetailMap.GetPointer();
    const xbitmap* pDetailMap  = pDetail ? &pDetail->m_Bitmap : NULL;
    if( !pDiffuseMap )
    {
        // the Xbox stops in the debugger here (int 3)
        vita_log( VB_INFO, "render: a material without a diffuse map: not drawn" );
        m_bSkipMaterial = TRUE;
        return;
    }

    // Set min/mag filters ////////////////////////////////////////////////////
    for( s32 i = 0; i < 4; i++ )
    {
        g_TextureStageState.Set( i, D3DTSS_MINFILTER, D3DTEXF_LINEAR );
        g_TextureStageState.Set( i, D3DTSS_MAGFILTER, D3DTEXF_LINEAR );
    }

    // Set texture flags //////////////////////////////////////////////////////
    xbool bIsAdditive      = !!(Material.m_Flags & geom::material::FLAG_IS_ADDITIVE);
    m_bSelfIllumUseDiffuse = !!(Material.m_Flags & geom::material::FLAG_ILLUM_USES_DIFFUSE);
    m_bIsPunchthru         = !!(Material.m_Flags & geom::material::FLAG_IS_PUNCH_THRU);
    m_bForceZFill          = !!(Material.m_Flags & geom::material::FLAG_FORCE_ZFILL);
    m_bIsDiffIllum         = !!(Material.m_Type == Material_Diff_PerPixelIllum);
    m_DetailScale          = Material.m_DetailScale;
    m_FixedAlpha           = Material.m_FixedAlpha;
    m_MaterialFlags        = Material.m_Flags;
    m_MaterialType         = Material.m_Type;
    m_bZPrime              = false;
    g_pShaderMgr->SetFixedAlpha( m_FixedAlpha );

    // Setup z blending ///////////////////////////////////////////////////////
    m_bAlphaBlend = IsAlphaMaterial( (material_type)Material.m_Type );
    m_bMatCanReceiveShadow = !m_bAlphaBlend && m_bForceZFill;
    if( m_bForceZFill )
        g_RenderState.Set( D3DRS_ZWRITEENABLE, TRUE );
    g_RenderState.Set( D3DRS_ALPHATESTENABLE, m_bAlphaBlend );
    if( m_bAlphaBlend )
    {
        g_RenderState.Set( D3DRS_ALPHAFUNC, D3DCMP_GREATER );
        g_RenderState.Set( D3DRS_ALPHAREF, 4 );
    }
    g_RenderState.Set( D3DRS_ALPHABLENDENABLE, m_bAlphaBlend );
    g_RenderState.Set( D3DRS_OCCLUSIONCULLENABLE, TRUE );
    g_RenderState.Set( D3DRS_BLENDOP, D3DBLENDOP_ADD );
    g_RenderState.Set( D3DRS_ZENABLE, TRUE );
    g_RenderState.Set( D3DRS_MULTISAMPLERENDERTARGETMODE, D3DMULTISAMPLEMODE_1X );
    g_RenderState.Set( D3DRS_MULTISAMPLEMODE, D3DMULTISAMPLEMODE_1X );
    g_RenderState.Set( D3DRS_MULTISAMPLEANTIALIAS, FALSE );

    // Addressing (the Xbox clamps only the picture-in-picture target) ///////
    {
        extern s32 xbox_GetPipTextureID( void );
        m_bUsingPIP = (pDiffuseMap->GetVRAMID() > 0 && pDiffuseMap->GetVRAMID() == xbox_GetPipTextureID());
        const u32 Addr = m_bUsingPIP ? D3DTADDRESS_CLAMP : D3DTADDRESS_WRAP;
        g_TextureStageState.Set( 0, D3DTSS_ADDRESSU, Addr );
        g_TextureStageState.Set( 0, D3DTSS_ADDRESSV, Addr );
        g_TextureStageState.Set( 0, D3DTSS_ADDRESSW, Addr );
    }

    g_Texture.Clear( 1 );
    g_Texture.Clear( 2 );
    g_Texture.Clear( 3 );

    // select pixel shader ////////////////////////////////////////////////////
    m_VSFlags.clear();
    m_PSFlags.clear();
    s32 Type = Material.m_Type;
    if( (Type == Material_Diff_PerPixelEnv) && (Material.m_Flags & geom::material::FLAG_ENV_CUBE_MAP) && !vita_ReflectionCube() )
        Type = Material_Diff;           // switched off, or the cube map did not load
    switch( Type )
    {
        // TARGET_VITA: R8b (geom_mgr.inl SetMaterial)
        case Material_Distortion_PerPolyEnv:
            g_TextureStageState.Set( 0, D3DTSS_ALPHAKILL, D3DTALPHAKILL_ENABLE );
            SetEnvDistortion();
            break;

        case Material_Distortion:
            SetDefaultDistortion();
            break;

        case Material_Diff_PerPixelIllum:
            g_TextureStageState.Set( 0, D3DTSS_ALPHAKILL, D3DTALPHAKILL_ENABLE );
            g_Texture.Set( 0, vram_GetSurface( *pDiffuseMap ) );
            g_RenderState.Set( D3DRS_ALPHABLENDENABLE, FALSE );
            m_PSFlags.bDiffusePerPixelIllum = true;
            m_VSFlags.oT0_Normal = true;
            break;

        case Material_Alpha_PerPixelIllum:
            g_TextureStageState.Set( 0, D3DTSS_ALPHAKILL, D3DTALPHAKILL_ENABLE );
            g_Texture.Set( 0, vram_GetSurface( *pDiffuseMap ) );
            m_PSFlags.bAlphaPerPixelIllum = true;
            m_VSFlags.oT0_Normal = true;
            break;

        case Material_Alpha_PerPolyIllum:
            g_TextureStageState.Set( 0, D3DTSS_ALPHAKILL, D3DTALPHAKILL_ENABLE );
            g_Texture.Set( 0, vram_GetSurface( *pDiffuseMap ) );
            m_PSFlags.bAlphaPerPolyIllum = true;
            m_VSFlags.oT0_Normal = true;
            break;

        case Material_Diff_PerPixelEnv:
            g_TextureStageState.Set( 0, D3DTSS_ALPHAKILL, D3DTALPHAKILL_DISABLE );
            g_RenderState.Set( D3DRS_ALPHABLENDENABLE, FALSE );
            SetupEnvMap( Material.m_Flags, m_pEnvironmentMap, pDiffuseMap );
            if( bIsAdditive )
                m_PSFlags.bDiffusePerPixelEnvAdd = true;
            else
                m_PSFlags.bDiffusePerPixelEnv = true;
            break;

        // First pass: diffuse blended with the frame like Material_Alpha.
        // (The Xbox's second, env pass is disabled in its code: "#if 0 Fix when I get time".)
        case Material_Alpha_PerPolyEnv:
            g_TextureStageState.Set( 0, D3DTSS_ALPHAKILL, D3DTALPHAKILL_ENABLE );
            g_Texture.Set( 0, vram_GetSurface( *pDiffuseMap ) );
            m_VSFlags.oT0_Normal = true;
            m_PSFlags.bAlpha = true;
            break;

        case Material_Diff:
            g_TextureStageState.Set( 0, D3DTSS_ALPHAKILL, D3DTALPHAKILL_DISABLE );
            g_Texture.Set( 0, vram_GetSurface( *pDiffuseMap ) );
            g_RenderState.Set( D3DRS_ALPHABLENDENABLE, FALSE );
            m_VSFlags.oT0_Normal = true;
            m_PSFlags.bDiffuse = true;
            break;

        case Material_Alpha:
            g_TextureStageState.Set( 0, D3DTSS_ALPHAKILL, D3DTALPHAKILL_ENABLE );
            g_Texture.Set( 0, vram_GetSurface( *pDiffuseMap ) );
            m_VSFlags.oT0_Normal = true;
            m_PSFlags.bAlpha = true;
            break;

        default:
            vita_log( VB_INFO, "render: unknown material type %d: not drawn", Type );
            m_bSkipMaterial = TRUE;
            return;
    }

    // Setup alpha material blends ////////////////////////////////////////////
    if( m_MaterialFlags & geom::material::FLAG_IS_ADDITIVE )
    {
        g_RenderState.Set( D3DRS_SRCBLEND, D3DBLEND_SRCALPHA );
        g_RenderState.Set( D3DRS_DESTBLEND, D3DBLEND_ONE );
        g_RenderState.Set( D3DRS_BLENDOP, D3DBLENDOP_ADD );
    }
    else if( m_MaterialFlags & geom::material::FLAG_IS_SUBTRACTIVE )
    {
        g_RenderState.Set( D3DRS_BLENDOP, D3DBLENDOP_REVSUBTRACT );
        g_RenderState.Set( D3DRS_SRCBLEND, D3DBLEND_SRCALPHA );
        g_RenderState.Set( D3DRS_DESTBLEND, D3DBLEND_ONE );
    }
    else
    {
        g_RenderState.Set( D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA );
        g_RenderState.Set( D3DRS_SRCBLEND, D3DBLEND_SRCALPHA );
        g_RenderState.Set( D3DRS_BLENDOP, D3DBLENDOP_ADD );
    }

    // sidedness override /////////////////////////////////////////////////////
    if( (Material.m_Flags & geom::material::FLAG_DOUBLE_SIDED) || m_bAlphaBlend )
        g_RenderState.Set( D3DRS_CULLMODE, D3DCULL_NONE );
    else
        g_RenderState.Set( D3DRS_CULLMODE, D3DCULL_CW );

    // punch through (this decides stage 0's alpha kill: it overrides the cases above, as on the Xbox)
    if( m_bIsPunchthru )
        g_TextureStageState.Set( 0, D3DTSS_ALPHAKILL, D3DTALPHAKILL_ENABLE );
    else
        g_TextureStageState.Set( 0, D3DTSS_ALPHAKILL, D3DTALPHAKILL_DISABLE );

    // detail map (applied by AddDetailMap: R6)
    m_pDetailMap = pDetailMap ? vram_GetSurface( *pDetailMap ) : 0;
    if( pDetailMap && m_pDetailMap )
        vita_LogDetailMap( *pDetailMap, m_pDetailMap, m_DetailScale );     // R6b diagnostic
}

void pipeline_mgr::SetupL2W( render_instance& Inst, vs::desc& VSFlags, ps::desc& PSFlags )
{
    m_AlphaFade = Inst.Alpha;
    m_pInst     = &Inst;

    // Upload local to clip transform
    const view* pView = vita_RenderView();
    matrix4 L2C( pView->GetW2C() );
    VSFlags = m_VSFlags;
    PSFlags = m_PSFlags;
    if( !m_bUseRigidGeom )
        VSFlags.oPos_Skin = true;       // bones are already local to world: L2C is the world to clip
    else
    {
        m_L2W = m_pInst->Data.Rigid.pL2W[0];
        VSFlags.oPos_Rigid = true;
        L2C *= m_L2W;
    }
    g_pd3dDevice->SetVertexShaderConstant( 92, &L2C, 4 );
}

static s32 s_PickPass;   // pixel pick: 0 colour pass, 1 per-poly-illum alpha pass, 2 z prime

void pipeline_mgr::RenderInstance( xbool bRepeat )
{
    if( !m_bUseRigidGeom )
    {
        // Skinned (geom_mgr.inl RenderInstance, SetSkinConst): the commands in
        // order, each upload putting a bone's matrix in its palette slot
        skin_data& Data = m_pInst->Data.Skin;
        skin_geom::dlist_xbox& DList = Data.pGeom->m_System.pXbox[m_iSubMesh];
        const vita_gpu_skin* pS = (const vita_gpu_skin*)DList.hPushBuffer;
        if( !pS )
            return;                     // not converted or no CDRAM at load (logged then)
        for( s32 i = 0; i < pS->nCmds; i++ )
        {
            const vita_skin_cmd& Cmd = pS->pCmd[i];
            if( Cmd.Type == vita_skin_cmd::UPLOAD )
                g_pd3dDevice->SetVertexShaderConstant( Cmd.Slot * 4, &Data.pBones[Cmd.Bone], 4 );
            else if( Cmd.Type == vita_skin_cmd::DRAW )
                vita_d3d_DrawSkin( pS->DList, (s32)Cmd.First, (s32)Cmd.Count );
        }
        return;
    }
    rigid_data& Data = m_pInst->Data.Rigid;
    rigid_geom::dlist_xbox& DList = ((rigid_geom*)Data.pGeom)->m_System.pXbox[m_iSubMesh];
    const vita_gpu_dlist* pG = (const vita_gpu_dlist*)DList.hPushBuffer;
    if( !pG )
        return;                         // no CDRAM for it at load (logged then)
    g_pd3dDevice->SetVertexShaderConstant( 0, &m_L2W, 4 );
    if( vita_d3d_PickActive() )
    {
        // names for the pixel pick: the mesh holding this submesh, and its diffuse texture
        const geom* pGeom = Data.pGeom;
        const char* pMesh = "?";
        for( s32 i = 0; i < pGeom->m_nMeshes; i++ )
            if( m_iSubMesh >= pGeom->m_pMesh[i].iSubMesh && m_iSubMesh < pGeom->m_pMesh[i].iSubMesh + pGeom->m_pMesh[i].nSubMeshes )
                pMesh = pGeom->GetMeshName( i );
        const geom::material& Mat = pGeom->m_pMaterial[ pGeom->m_pSubMesh[m_iSubMesh].iMaterial ];
        vita_d3d_SetPickTag( pMesh, Mat.nTextures > 0 ? pGeom->GetTextureName( Mat.iTexture ) : "-",
                             m_MaterialType, s_PickPass );
    }
    vita_d3d_DrawRigid( *pG, (const u32*)m_pLightData, bRepeat );
}

// The instance's own part of BeginPass, on top of the setup in s_Repeat
void pipeline_mgr::RepeatPass( render_instance& Inst )
{
    m_AlphaFade = Inst.Alpha;
    m_pInst     = &Inst;
    m_L2W       = Inst.Data.Rigid.pL2W[0];
    matrix4 L2C( vita_RenderView()->GetW2C() );
    L2C *= m_L2W;
    g_pd3dDevice->SetVertexShaderConstant( 92, &L2C, 4 );
    if( s_Repeat.VSFlags.oD0_PointLight )
        vita_d3d_SetPointCount( g_pShaderMgr->SetPointLights( (lights*)Inst.pLighting, m_L2W ) );
    m_pLightData = (void*)Inst.Data.Rigid.pColInfo;
    SetupCubeConsts( s_Repeat.VSFlags );
    SetupTexConsts ( s_Repeat.PSFlags );
    if( s_Repeat.PSFlags.bDetailMap )
        s_DetailDraws++;
    if( s_Repeat.VSFlags.oT3_Projection )
        s_SpotDraws++;
}

void pipeline_mgr::RenderToPrimary( render_instance& Inst )
{
    if( m_bSkipMaterial )
        return;
#if !defined(X_RETAIL)
    u32 Predicted = 0;
#endif
    if( s_bDrawFast && m_bUseRigidGeom && s_Repeat.bValid && s_Repeat.nLinks == s_nLinks && vita_SameSetup( s_Repeat, Inst ) )
    {
        RepeatPass( Inst );
#if !defined(X_RETAIL)
        s_Split[s_iSplit].Repeats++;
        if( s_bRepeatCheck )
            Predicted = vita_d3d_StateHash() | 1;   // then the full setup, and compare
        else
#endif
        {
            RenderInstance( TRUE );
            return;
        }
    }
    s_Repeat.bValid = FALSE;
    const u32 nLinks = s_nLinks;
    if( BeginPass( Inst ) )
    {
#if !defined(X_RETAIL)
        if( Predicted )
        {
            s_nRepeatChecked++;
            if( (vita_d3d_StateHash() | 1) != Predicted && ++s_nRepeatBad <= 10 )
                vita_log( VB_INFO, "geometry split: a repeat differs from the full setup: flags 0x%08X, last full 0x%08X, lights %d, colours %d, material type %d",
                          Inst.Flags, s_Repeat.Flags, Inst.pLighting != NULL, Inst.Data.Rigid.pColInfo != NULL, (int)m_MaterialType );
        }
#endif
        // one link: the shaders were ready (Link calls itself for the plain-diffuse fallback)
        if( m_bUseRigidGeom && s_nLinks == nLinks + 1 )
        {
            s_Repeat.bValid   = TRUE;
            s_Repeat.nLinks   = s_nLinks;
            s_Repeat.Flags    = Inst.Flags;
            s_Repeat.bLights  = Inst.pLighting != NULL;
            s_Repeat.bColours = Inst.Data.Rigid.pColInfo != NULL;
        }
        RenderInstance();

        // Xbox: skinned projective shadows here (ApplyProjectedShadows): R6

        // Second pass of alpha per-poly-illum: write the fixed alpha into the
        // frame's alpha (the glow mask, read by R7's glow pass).
        if( m_MaterialType == Material_Alpha_PerPolyIllum )
        {
            g_RenderState.Set( D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_ALPHA );
            g_RenderState.Set( D3DRS_ALPHABLENDENABLE, FALSE );
            {
                // shader_mgr::SetPixelShader( kDIFFUSE )
                ps::desc PS; PS.clear();
                vs::desc VS; VS.clear();
                PS.bBlt = true;
                VS.Mask = g_pShaderMgr->m_VSFlags.Mask;
                g_pShaderMgr->Link( VS, PS );
                f32 Const[4] = { 0.0f, 0.0f, 0.0f, m_FixedAlpha };
                g_pd3dDevice->SetPixelShaderConstant( 0, Const, 1 );
                s_PickPass = 1;
                RenderInstance();
                s_PickPass = 0;
            }
            g_RenderState.Set( D3DRS_BLENDOP, D3DBLENDOP_ADD );
            g_RenderState.Set( D3DRS_ALPHABLENDENABLE, TRUE );
        }
    }
}

xbool pipeline_mgr::BeginPass( render_instance& Inst )
{
    ps::desc PSFlags = m_PSFlags;
    vs::desc VSFlags = m_VSFlags;
    SetupL2W( Inst, VSFlags, PSFlags );

    // Per-object z prime (fading objects) ***********************************
    if( m_bZPrime )
    {
        if( m_bIsPunchthru )
            return false;
        g_pShaderMgr->Link( VSFlags, PSFlags );
        s_PickPass = 2;
        RenderInstance();
        s_PickPass = 0;
        return false;
    }

    // Distortion effect (R8b) ************************************************
    if( VSFlags.oT0_Distortion )
    {
        DrawDistortion( VSFlags, PSFlags );
        return false;
    }

    // Mutant vision mode *****************************************************
    s32 bMutantGlows = !!(m_pInst->Flags & render::GLOWING);
    if( bMutantGlows && !m_bPipActive )
    {
        if( PSFlags.bAlphaPerPixelIllum )
        {
            PSFlags.bAlphaPerPixelIllum = false;
            PSFlags.bAlpha = true;
        }
        PSFlags.bDetailMap  = false;
        PSFlags.bForcedGlow = true;
        s_bForcedToGlow     = TRUE;
    }

    // Fog (R6a), single pass: VS0018 puts the fog amount in oD1.a and the
    // colour in oD1.rgb, the final combiner PS0011 mixes it in. Not for
    // blended, fading, glowing or PIP draws, nor the per-pixel lit shaders
    // (PS0032 etc. read v1.a as their own alpha) *****************************
    const xbool bFog = vita_FogActive() && !bMutantGlows && !m_bPipActive && !m_bAlphaBlend &&
                       !(m_pInst->Flags & render::FADING_ALPHA) &&
                       !PSFlags.bPerPixelLit && !PSFlags.bPerPixelLitFog &&
                       !PSFlags.bPerPixelLitProj && !PSFlags.bPerPixelLitPunchthru;
    if( bFog )
    {
        VSFlags.oD1_Fog = true;
        PSFlags.xfc_Fog = true;
        PSFlags.xfc_Std = false;
        g_pd3dDevice->SetVertexShaderConstant( -43, &s_FogConst [s_FogIndex], 1 );
        g_pd3dDevice->SetVertexShaderConstant( -42, &s_FogColour[s_FogIndex], 1 );
    }

    // normal material rendering **********************************************
    vita_InitPointPixel();
    vector4* pAmbient = SetupLighting( VSFlags, PSFlags );
    // Flashlight / texture projection (R6c). The Xbox limits it to punch-through
    // for PERPIXEL_POINTLIGHT instances (their light map has it); one pass here, so always.
    // Detail maps (R6b) after it, as on the Xbox, so a near glowing object keeps
    // its detail there too
    AddFlashlight( VSFlags, PSFlags );
    AddDetailMap( VSFlags, PSFlags );
    {
        VITA_SPLIT_TIME( LinkUS );
        g_pShaderMgr->Link( 0, NULL, VSFlags, pAmbient, PSFlags );
    }
    // Point lights per pixel where the Xbox's light map has them: opaque rigid pieces, not in
    // picture-in-picture. Fading ones stay per vertex (Vita: fewer shader versions).
    // m_VSFlags: what was linked, without the light if it fell back to plain diffuse.
    if( s_bPointPixel && m_bUseRigidGeom && !m_bAlphaBlend && !m_bPipActive &&
        !(m_pInst->Flags & render::FADING_ALPHA) && g_pShaderMgr->m_VSFlags.oD0_PointLight )
        vita_d3d_SetPointLit( ((lights*)m_pInst->pLighting)->Count );
    if( bMutantGlows )
    {
        const vector4 One( 1.0f, 1.0f, 1.0f, 1.0f );
        g_pd3dDevice->SetPixelShaderConstant( 6, pAmbient ? pAmbient : &One, 1 );
    }
    if( m_pInst->Flags & render::INSTFLAG_FILTERLIGHT )
        g_pd3dDevice->SetPixelShaderConstant( 11, m_TintColour, 1 );
    SetupCubeConsts( VSFlags );
    SetupTexConsts ( PSFlags );
    SetupChannels  ( VSFlags, PSFlags );
    s_Repeat.VSFlags = VSFlags;         // valid only when RenderToPrimary says so
    s_Repeat.PSFlags = PSFlags;
    g_RenderState.Set( D3DRS_ALPHABLENDENABLE, m_bAlphaBlend );
    if( m_bIsSelfIllum )
        g_RenderState.Set( D3DRS_SRCBLEND, D3DBLEND_SRCALPHA );

    // Fade objects by m_AlphaFade ********************************************
    if( m_pInst->Flags & render::FADING_ALPHA )
    {
        if( m_bIsPunchthru || m_bAlphaBlend )
        {
            f32 FadeReg[4] = { 0.0f, 0.0f, 0.0f, f32(m_AlphaFade) / 255.0f };
            g_pd3dDevice->SetPixelShaderConstant( 5, FadeReg, 1 );
            g_TextureStageState.Set( 0, D3DTSS_ALPHAKILL, D3DTALPHAKILL_ENABLE );
            g_RenderState.Set( D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA );
            g_RenderState.Set( D3DRS_SRCBLEND, D3DBLEND_SRCALPHA );
        }
        else
        {
            const f32 FadeReg[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
            g_pd3dDevice->SetPixelShaderConstant( 5, FadeReg, 1 );
            g_RenderState.Set( D3DRS_BLENDCOLOR, D3DCOLOR_RGBA( 0, 0, 0, m_AlphaFade ) );
            g_RenderState.Set( D3DRS_DESTBLEND, D3DBLEND_INVCONSTANTALPHA );
            g_RenderState.Set( D3DRS_SRCBLEND, D3DBLEND_CONSTANTALPHA );
        }
        g_RenderState.Set( D3DRS_ZFUNC, D3DCMP_LESSEQUAL );
        g_RenderState.Set( D3DRS_BLENDOP, D3DBLENDOP_ADD );
        g_RenderState.Set( D3DRS_ALPHABLENDENABLE, TRUE );
        g_RenderState.Set( D3DRS_SPECULARENABLE, FALSE );
        g_RenderState.Set( D3DRS_ZWRITEENABLE, FALSE );
        g_RenderState.Set( D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE );
    }
    else
    {
        // Xbox: m_bForceZFill (the Z-prime pass wrote the rest). Vita: no
        // Z-prime pass, so also every material that pass would have covered.
        g_RenderState.Set( D3DRS_ZWRITEENABLE, m_bForceZFill || !m_bAlphaBlend );
    }
    return true;
}

vector4* pipeline_mgr::SetupLighting( vs::desc& VSFlags, ps::desc& PSFlags )
{
    if( !m_bUseRigidGeom )
    {
        // SKINNED LIGHTING (geom_mgr.inl): directional character lights
        g_RenderState.Set( D3DRS_ALPHABLENDENABLE, m_bAlphaBlend );
        PSFlags.xfc_Std = true;
        lights* pLights = (lights*)m_pInst->pLighting;
        if( pLights )
        {
            static vector4 Ambient;
            Ambient = pLights->Ambient;
            Ambient.GetW() = 1.0f;
            if( m_pInst->Flags & render::GLOWING )
            {
                g_pShaderMgr->SetWhiteConst( 1.0f );
                VSFlags.oD0_WhiteLight = true;
            }
            else
            {
                g_pShaderMgr->SetDirLights( pLights );
                VSFlags.oD0_DirectLight = true;
            }
            AddFilterLight( PSFlags );
            return &Ambient;
        }
        VSFlags.oD0_BlackLight = true;
        AddFilterLight( PSFlags );
        return NULL;
    }

    // RIGID LIGHTING (point lights per pixel: BeginPass, after Link)
    AddFilterLight( PSFlags );
    VSFlags.oD0 = 0;

    // Setup vertex lighting
    lights* pLights = (lights*)m_pInst->pLighting;
    if( pLights && !s_bForcedToGlow )
    {
        g_pShaderMgr->SetPointLights( pLights, m_L2W );
        VSFlags.oD0_PointLight = true;
    }

    // Add baked lighting
    rigid_data& Data = m_pInst->Data.Rigid;
    if( Data.pColInfo )
    {
        m_pLightData = (void*)Data.pColInfo;
        VSFlags.oD0_Diffuse = true;
    }
    else
    {
        // white = 25% luminance with this flag
        g_pShaderMgr->SetWhiteConst( 0.25f );
        VSFlags.oD0_WhiteLight = true;
        m_pLightData = NULL;
    }

    // Handle shadowing blend
    if( !(m_pInst->Flags & render::INSTFLAG_SHADOW_PASS) || m_bAlphaBlend )
    {
        g_RenderState.Set( D3DRS_ALPHABLENDENABLE, m_bAlphaBlend );
        if( m_MaterialFlags & geom::material::FLAG_IS_ADDITIVE )
        {
            g_RenderState.Set( D3DRS_SRCBLEND, D3DBLEND_SRCALPHA );
            g_RenderState.Set( D3DRS_DESTBLEND, D3DBLEND_ONE );
            g_RenderState.Set( D3DRS_BLENDOP, D3DBLENDOP_ADD );
        }
        else if( m_MaterialFlags & geom::material::FLAG_IS_SUBTRACTIVE )
        {
            g_RenderState.Set( D3DRS_BLENDOP, D3DBLENDOP_REVSUBTRACT );
            g_RenderState.Set( D3DRS_SRCBLEND, D3DBLEND_SRCALPHA );
            g_RenderState.Set( D3DRS_DESTBLEND, D3DBLEND_ONE );
        }
        else
        {
            g_RenderState.Set( D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA );
            g_RenderState.Set( D3DRS_SRCBLEND, D3DBLEND_SRCALPHA );
            g_RenderState.Set( D3DRS_BLENDOP, D3DBLENDOP_ADD );
        }
    }
    else
    {
        g_RenderState.Set( D3DRS_SRCBLEND, D3DBLEND_DESTCOLOR );
        g_RenderState.Set( D3DRS_DESTBLEND, D3DBLEND_ONE );
        g_RenderState.Set( D3DRS_BLENDOP, D3DBLENDOP_ADD );
        g_RenderState.Set( D3DRS_ALPHABLENDENABLE, TRUE );
    }
    PSFlags.xfc_Std = true;
    return NULL;
}

void pipeline_mgr::AddFilterLight( ps::desc& PSFlags )
{
    if( m_pInst->Flags & render::INSTFLAG_FILTERLIGHT )
    {
        PSFlags.oV0_Tint = true;
        m_TintColour[0]  = f32(s_FrameFilterColor.R) / 128.0f;
        m_TintColour[1]  = f32(s_FrameFilterColor.G) / 128.0f;
        m_TintColour[2]  = f32(s_FrameFilterColor.B) / 128.0f;
        m_TintColour[3]  = 1.0f;
        return;
    }
    PSFlags.oV0_Tint = false;
}

void pipeline_mgr::SetupCubeConsts( vs::desc& VSFlags )
{
    if( VSFlags.oT0_Cube )
    {
        const view* pView = vita_RenderView();
        vector3 Pos = pView->GetPosition();
        matrix4 L2R = m_L2W;
        L2R.Translate( -Pos );
        g_pd3dDevice->SetVertexShaderConstant( -5, &L2R, 4 );
    }
}

// geom_mgr.inl AddFlashlight (R6c): projected texture on stage 3, VS0010
// (oT3 = projector texture coordinate, oD0.a = intensity), PS ...Proj variants
xbool pipeline_mgr::AddFlashlight( vs::desc& VSFlags, ps::desc& PSFlags )
{
    if( m_bPipActive )
        return FALSE;
    if( s_ProjMap && (m_pInst->Flags & render::INSTFLAG_SPOTLIGHT) )
    {
        g_Texture.Set( 3, s_ProjMap );
        g_TextureStageState.Set( 3, D3DTSS_ALPHAKILL, D3DTALPHAKILL_DISABLE );
        g_TextureStageState.Set( 3, D3DTSS_ADDRESSU,  D3DTADDRESS_CLAMP );
        g_TextureStageState.Set( 3, D3DTSS_ADDRESSV,  D3DTADDRESS_CLAMP );
        g_pd3dDevice->SetVertexShaderConstant( -36, &s_ProjMatrix, 4 );
        g_pd3dDevice->SetVertexShaderConstant( -32, &s_ProjPos, 1 );
        VSFlags.oT3_Projection = true;
        if( PSFlags.LightMap )
        {
            PSFlags.LightMap         = 0;
            PSFlags.bPerPixelLitProj = true;
        }
        else
        {
            PSFlags.bProj = true;
        }
        s_SpotDraws++;
        return TRUE;
    }
    g_Texture.Clear( 3 );
    VSFlags.oT3_Projection = false;
    PSFlags.bDetailMap     = false;     // (as the Xbox; AddDetailMap sets it again)
    PSFlags.bProj          = false;
    return FALSE;
}

void pipeline_mgr::AddDetailMap( vs::desc& VSFlags, ps::desc& PSFlags )
{
    if( m_bPipActive )
        return;
    if( m_pDetailMap && (m_pInst->Flags & render::INSTFLAG_DETAIL) )
    {
        static f32 fBias = -0.5f;
        g_TextureStageState.Set( 2, D3DTSS_MIPMAPLODBIAS, *((u32*)(&fBias)) );
        g_TextureStageState.Set( 2, D3DTSS_VITA_LODBIAS, 1 );
        g_TextureStageState.Set( 2, D3DTSS_MAGFILTER, D3DTEXF_ANISOTROPIC );
        g_TextureStageState.Set( 2, D3DTSS_MINFILTER, D3DTEXF_ANISOTROPIC );
        g_TextureStageState.Set( 2, D3DTSS_ADDRESSU,  D3DTADDRESS_WRAP );
        g_TextureStageState.Set( 2, D3DTSS_ADDRESSV,  D3DTADDRESS_WRAP );
        g_Texture.Set( 2, m_pDetailMap );
        {   // TARGET_VITA: fade the detail in per vertex (VS: oT2.z = depth * c-10.x + c-10.y),
            // so neighbouring pieces of a wall or floor fade together (R6b)
            const f32 W = vita_DetailFade();
            const vector4 C10( (W > 0.0f) ? -1.0f / W : 0.0f, (W > 0.0f) ? VITA_DETAIL_DIST / W : 1.0f, 0.0f, 0.0f );
            g_pd3dDevice->SetVertexShaderConstant( -10, &C10, 1 );
            const vector4 C12( 0.0f, 0.0f, 0.5f, 0.0f );
            g_pd3dDevice->SetPixelShaderConstant( 12, &C12, 1 );
        }
        VSFlags.bDetailMap = true;
        PSFlags.bDetailMap = true;
        s_DetailDraws++;
    }
    else
    {
        VSFlags.bDetailMap = false;
        PSFlags.bDetailMap = false;
        g_Texture.Clear( 2 );
        g_TextureStageState.Set( 2, D3DTSS_VITA_LODBIAS, 0 );
    }
}

void pipeline_mgr::SetupTexConsts( ps::desc& PSFlags )
{
    vector4 Pos;
    Pos.GetX() = (f32)m_pInst->UOffset / 255.0f;
    Pos.GetY() = (f32)m_pInst->VOffset / 255.0f;
    Pos.GetZ() = PSFlags.bDetailMap ? m_DetailScale : 1.0f;     // VS: mul oT2.xy,v2,c-9.zw
    Pos.GetW() = PSFlags.bDetailMap ? m_DetailScale : 1.0f;
    g_pd3dDevice->SetVertexShaderConstant( -9, &Pos, 1 );
    Pos.GetX() = 1.0f;                  // Xbox: PIP size for its texel-addressed linear PIP texture;
    Pos.GetY() = 1.0f;                  // Vita textures take 0..1, the PIP one too
    g_pd3dDevice->SetVertexShaderConstant( -8, &Pos, 1 );
}

void pipeline_mgr::SetupChannels( vs::desc& VSFlags, ps::desc& PSFlags )
{
    u32 Flags = D3DCOLORWRITEENABLE_ALL;
    m_bIsSelfIllum = VSFlags.oT0_Distortion || PSFlags.bDiffusePerPixelIllum || PSFlags.bAlphaPerPixelIllum
                  || PSFlags.bAlphaPerPolyIllum || PSFlags.bForcedGlow;
    if( m_bIsSelfIllum )
    {
        m_bDirtySelfIllum = true;       // (the Xbox's flag edits here come after Link: no effect)
        if( !m_bPipActive )
            s_GlowFrame = vita_gxm_frame_number();      // R8d: the frame has something to glow
    }
    else
        Flags &= ~D3DCOLORWRITEENABLE_ALPHA;
    g_RenderState.Set( D3DRS_COLORWRITEENABLE, Flags );
}

//==============================================================================
//  platform_* for rigid geometry (xbox_platform.inl)
//==============================================================================

static xbool s_bMatCanReceiveShadow;

void platform_BeginShaders( void )
{
    g_pShaderMgr->Begin();
}

void platform_EndShaders( void )
{
    {   // R6b: detail-mapped draws per frame, every 300 frames, first 20 times
        static s32 Frames = 0, Logs = 0;
        if( (++Frames == 300) && (Logs < 20) )
        {
            vita_log( VB_INFO, "detail: %.1f detail-mapped draws per frame (300 frames)", s_DetailDraws / 300.0f );
            Logs++;
        }
        static s32 SpotLogs = 0;        // R6c: lit draws, first 40 non-zero counts
        if( (Frames == 300) && s_SpotDraws && (SpotLogs < 40) )
        {
            vita_log( VB_INFO, "flashlight: %.1f projector-lit draws per call (300 calls)", s_SpotDraws / 300.0f );
            SpotLogs++;
        }
        if( Frames == 300 ) { Frames = 0; s_DetailDraws = 0; s_SpotDraws = 0; }
    }
    g_pShaderMgr->End();
    vita_d3d_EndFrame();
}

void platform_ActivateMaterial( const material& Material )
{
    s_DetailMapPresent = !!(Material.m_Flags & geom::material::FLAG_HAS_DETAIL_MAP);
    if( IsAlphaMaterial( (material_type)Material.m_Type ) && !(Material.m_Flags & geom::material::FLAG_FORCE_ZFILL) )
        s_bMatCanReceiveShadow = FALSE;
    else
        s_bMatCanReceiveShadow = TRUE;
    g_pPipeline->SetMaterial( Material );
}

void platform_ActivateDistortionMaterial( const material* pMaterial, const radian3& NormalRot )
{
    // Vita: the rotation is kept for both paths (the Xbox's material path used
    // the last default distortion's)
    s_Repeat.bValid = FALSE;
    g_pPipeline->m_NormalRot = NormalRot;
    if( pMaterial )
        g_pPipeline->SetMaterial( *pMaterial );
    else
    {
        g_pPipeline->SetDefaultDistortion();
        g_RenderState.Set( D3DRS_CULLMODE, D3DCULL_CW );    // Vita: the Xbox kept the last material's
    }
    s_bMatCanReceiveShadow = FALSE;
    s_DetailMapPresent     = FALSE;
}

void platform_ActivateZPrimeMaterial( void )
{
    g_pPipeline->SetZPrime( true );
    s_bMatCanReceiveShadow = FALSE;
    s_DetailMapPresent     = FALSE;
}

void* platform_CalculateRigidLighting( const matrix4& L2W, const bbox& BBox )
{
    (void)L2W;
    void* pResult = NULL;
    s32 n = g_LightMgr.CollectLights( BBox, 3 );
    if( n )
    {
        lights* pLights = (lights*)smem_BufferAlloc( sizeof(lights) );
        lights::point* pPoint = (lights::point*)smem_BufferAlloc( n * sizeof(lights::point) );
        if( !pLights || !pPoint )
            return NULL;                // scratch memory full: unlit by dynamic lights this frame
        pLights->pPoint = pPoint;
        pLights->Count  = n;
        f32     Radius;
        xcolor  Color;
        vector3 Pos;
        for( s32 i = 0; i < n; i++ )
        {
            g_LightMgr.GetCollectedLight( i, Pos, Radius, Color );
            pLights->pPoint[i].Pos.Set( Pos.GetX(), Pos.GetY(), Pos.GetZ(), Radius );
            pLights->pPoint[i].Col.Set( f32(Color.R) / 255, f32(Color.G) / 255, f32(Color.B) / 255, 1.0f );
        }
        pResult = pLights;
    }
    return pResult;
}

void platform_BeginRigidGeom( geom* pGeom, s32 iSubMesh )
{
    s_CurrentBBox = pGeom->m_BBox;
    g_pPipeline->BeginRigid( pGeom, iSubMesh );
}

void platform_RenderRigidInstance( render_instance& Inst )
{
    VITA_SPLIT_INST( Inst.Data.Rigid.pColInfo ? SPLIT_BAKED : SPLIT_RIGID );
    vita_FlagDetail( Inst );
    if( Inst.Flags & render::CLIPPED )
        Inst.Flags |= render::INSTFLAG_CLIPPED;
    // Xbox: INSTFLAG_SHADOW_PASS when the material can receive shadows. Its
    // blend (DESTCOLOR, ONE) lights the shadow pass's result, which is R6.
    if( (Inst.Flags & render::SHADOW_PASS) && s_bMatCanReceiveShadow )
        VITA_R4_TODO( "dynamic shadow receiving (R6; drawn unshadowed meanwhile)" );
    if( Inst.Flags & render::GLOWING )
        Inst.Flags |= render::INSTFLAG_GLOWING;
    if( Inst.Flags & render::FADING_ALPHA )
    {
        Inst.Flags |= render::INSTFLAG_FADING_ALPHA;
        Inst.Flags &= ~(render::INSTFLAG_DETAIL | render::INSTFLAG_SPOTLIGHT | render::INSTFLAG_SHADOW_PASS);
    }
    g_pPipeline->RenderToPrimary( Inst );
}

void platform_EndRigidGeom( void )
{
    g_pPipeline->End();
}

//------------------------------------------------------------------------------
//  R5: skinned geometry (xbox_platform.inl)
//------------------------------------------------------------------------------

void* platform_CalculateSkinLighting( u32 Flags, const matrix4& L2W, const bbox& BBox, xcolor Ambient )
{
    (void)Flags;
    const s32 n = g_LightMgr.CollectCharLights( L2W, BBox, 4 );
    lights* pLights = (lights*)smem_BufferAlloc( sizeof(lights) );
    if( !pLights )
        return NULL;                    // scratch memory full: unlit this frame
    pLights->Ambient.GetX() = f32( Ambient.R ) / 255;
    pLights->Ambient.GetY() = f32( Ambient.G ) / 255;
    pLights->Ambient.GetZ() = f32( Ambient.B ) / 255;
    pLights->Ambient.GetW() = 1.0f;
    pLights->Count = n;
    pLights->pDir  = NULL;
    if( n )
    {
        pLights->pDir = (lights::dir*)smem_BufferAlloc( n * sizeof(lights::dir) );
        if( !pLights->pDir )
        {
            pLights->Count = 0;
            return pLights;
        }
        vector3 Dir;
        xcolor  Col;
        for( s32 i = 0; i < n; i++ )
        {
            g_LightMgr.GetCollectedCharLight( i, Dir, Col );
            pLights->pDir[i].Dir.Set( Dir.GetX(), Dir.GetY(), Dir.GetZ(), 1 );
            pLights->pDir[i].Col.Set( f32(Col.R) / 255, f32(Col.G) / 255, f32(Col.B) / 255, 1.0f );
        }
    }
    return pLights;
}

void platform_BeginSkinGeom( geom* pGeom, s32 iSubMesh )
{
    s_CurrentBBox = pGeom->m_BBox;
    g_pPipeline->BeginSkin( pGeom, iSubMesh );
}

void platform_RenderSkinInstance( render_instance& Inst )
{
    VITA_SPLIT_INST( SPLIT_SKIN );
    vita_FlagDetail( Inst );            // Xbox reads Data.Rigid.pL2W here too
    if( render::IsFilterLightEnabled() && ((Inst.Flags & render::DISABLE_FILTERLIGHT) == 0) )
        Inst.Flags |= render::INSTFLAG_FILTERLIGHT;
    if( Inst.Flags & render::CLIPPED )
        Inst.Flags |= render::INSTFLAG_CLIPPED;
    if( (Inst.Flags & render::SHADOW_PASS) && s_bMatCanReceiveShadow )
        VITA_R4_TODO( "dynamic shadow receiving (R6; drawn unshadowed meanwhile)" );
    if( Inst.Flags & render::GLOWING )
        Inst.Flags |= render::INSTFLAG_GLOWING;
    if( Inst.Flags & render::FADING_ALPHA )
    {
        Inst.Flags |= render::INSTFLAG_FADING_ALPHA;
        Inst.Flags &= ~(render::INSTFLAG_DETAIL | render::INSTFLAG_SPOTLIGHT | render::INSTFLAG_SHADOW_PASS);
    }
    g_pPipeline->RenderToPrimary( Inst );
}

void platform_EndSkinGeom( void )
{
    g_pPipeline->End();
}

//==============================================================================
//  Render-to-texture (R7): picture-in-picture and the scope frame copy
//  (Xbox: geom_mgr.inl xbox_GetPipTexture, xbox_SetPipTarget, xbox_FrameCopy)
//==============================================================================

// One PIP texture for every pip object, as on the Xbox. pip::OnInit asks for
// it; the size is the Xbox's 256x128 game pixels, scaled to the panel like the
// screen. -1 until made; 0 when it could not be made.
static s32 s_PipVramID = -1;

s32 xbox_GetPipTextureID( void ) { return s_PipVramID; }

s32 xbox_GetPipTexture( void )
{
    if( s_PipVramID == -1 )
    {
        const s32 W = (s32)(256.0f * VITA_SCREEN_W / (f32)g_PhysW + 0.999f);
        const s32 H = (s32)(128.0f * VITA_SCREEN_H / (f32)g_PhysH + 0.999f);
        s_PipVramID = vita_vram_CreateTarget( W, H, TRUE, "pip" );
        if( !vita_vram_GetTarget( s_PipVramID ) )
            s_PipVramID = 0;
    }
    return s_PipVramID > 0 ? s_PipVramID : -1;
}

xbool xbox_IsPipTarget( void )
{
    return g_pPipeline && g_pPipeline->m_bPipActive;
}

// PipId as obj_mgr.hpp's PipTarget: 0 main, 1 PIP, 2 off. The Vita draws the
// PIP view in its own GXM scene on the PIP texture (the Xbox drew it on its
// primary target and copied it); the main scene resumes on the display buffer,
// which still holds the frame's clear.
void xbox_SetPipTarget( s32 PipId, s32 W, s32 H )
{
    (void)W; (void)H;                   // pip objects are all 256x128 (pip::OnInit)
    if( !g_pPipeline )
        return;
    const xbool bWasPip = g_pPipeline->m_bPipActive;
    if( bWasPip || PipId == 1 )
        vita_queue_sync( "picture-in-picture" );    // recorded passes read m_bPipActive
    g_pPipeline->m_bPipActive = FALSE;
    vita_gxm_target* pTarget = (s_PipVramID > 0) ? vita_vram_GetTarget( s_PipVramID ) : NULL;
    if( PipId == 1 )
    {
        if( !pTarget )
            return;                     // no target: obj_mgr skips the view
        if( !bWasPip )
            vita_gxm_target_begin( pTarget, 0xFF000000 );
        g_pPipeline->m_bPipActive = TRUE;
        return;
    }
    if( bWasPip )
    {
        vita_gxm_target_fill_alpha( 0x7F );     // Xbox: D3DCLEAR_TARGET_A 0x7F7F7F7F before its copy
        vita_gxm_target_end( false );
        static s32 s_nLogged;
        if( s_nLogged < 3 )
        {
            s_nLogged++;
            vita_log( VB_INFO, "render: picture-in-picture view drawn into its texture (#%d)", s_PipVramID );
        }
    }
}

// The display buffer being drawn, as a texture (bilinear, clamped).
static const SceGxmTexture& vita_FrameTexture( void )
{
    static SceGxmTexture s_Frame;
    sceGxmTextureInitLinear( &s_Frame, vita_gxm_display_buffer(), SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR,
                             VITA_SCREEN_W, VITA_SCREEN_H, 0 );
    sceGxmTextureSetMinFilter( &s_Frame, SCE_GXM_TEXTURE_FILTER_LINEAR );
    sceGxmTextureSetMagFilter( &s_Frame, SCE_GXM_TEXTURE_FILTER_LINEAR );
    sceGxmTextureSetUAddrMode( &s_Frame, SCE_GXM_TEXTURE_ADDR_CLAMP );
    sceGxmTextureSetVAddrMode( &s_Frame, SCE_GXM_TEXTURE_ADDR_CLAMP );
    return s_Frame;
}

//------------------------------------------------------------------------------
// R8b distortion (geom_mgr.inl SetDefaultDistortion, SetEnvDistortion,
// SetupDistortion, SetupDistortionConsts, BeginDistortion).

void pipeline_mgr::SetDefaultDistortion( void )
{
    g_TextureStageState.Set( 0, D3DTSS_ADDRESSU, D3DTADDRESS_CLAMP );
    g_TextureStageState.Set( 0, D3DTSS_ADDRESSV, D3DTADDRESS_CLAMP );
    g_TextureStageState.Set( 0, D3DTSS_ADDRESSW, D3DTADDRESS_CLAMP );
    g_RenderState.Set( D3DRS_DESTBLEND, D3DBLEND_ZERO );
    g_RenderState.Set( D3DRS_SRCBLEND,  D3DBLEND_ONE  );
    m_bZPrime       = false;
    m_bSkipMaterial = FALSE;
    m_MaterialType  = Material_Distortion;
    m_VSFlags.clear();
    m_VSFlags.oT0_Distortion = true;
    m_PSFlags.clear();
    m_PSFlags.bDistortion = true;
}

void pipeline_mgr::SetEnvDistortion( void )
{
    g_TextureStageState.Set( 0, D3DTSS_ADDRESSU, D3DTADDRESS_CLAMP );
    g_TextureStageState.Set( 0, D3DTSS_ADDRESSV, D3DTADDRESS_CLAMP );
    g_TextureStageState.Set( 0, D3DTSS_ADDRESSW, D3DTADDRESS_CLAMP );
    g_TextureStageState.Set( 1, D3DTSS_ADDRESSU, D3DTADDRESS_WRAP );
    g_TextureStageState.Set( 1, D3DTSS_ADDRESSV, D3DTADDRESS_WRAP );
    g_TextureStageState.Set( 1, D3DTSS_ADDRESSW, D3DTADDRESS_WRAP );
    g_RenderState.Set( D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA );
    g_RenderState.Set( D3DRS_SRCBLEND, D3DBLEND_SRCALPHA );
    g_RenderState.Set( D3DRS_ALPHABLENDENABLE, FALSE );
    g_RenderState.Set( D3DRS_BLENDOP, D3DBLENDOP_ADD );
    m_VSFlags.oT0_Distortion = true;
    m_VSFlags.oT0_Env = true;
    m_PSFlags.clear();
    m_PSFlags.bDiffusePerPolyEnvAdd = true;
    if( m_pEnvironmentMap )
        g_Texture.Set( 1, vram_GetSurface( *m_pEnvironmentMap ) );
}

// One distorted draw: the Xbox's SetupDistortion + SetupDistortionConsts.
void pipeline_mgr::DrawDistortion( vs::desc& VSFlags, ps::desc& PSFlags )
{
    if( !s_bDistortReady )
        return;                         // no copy this frame: not drawn (as before R8b)

    // SetupDistortion: position + distortion UVs only
    const u32 oPos = VSFlags.oPos;
    VSFlags.clear();
    VSFlags.oPos           = oPos;
    VSFlags.oT0_Distortion = true;
    PSFlags.MaterialID     = false;
    PSFlags.xfc_Fog        = false;
    PSFlags.xfc_Std        = true;
    g_pShaderMgr->Link( VSFlags, PSFlags );

    g_Texture.Set( 0, s_DistortID );
    g_TextureStageState.Set( 0, D3DTSS_ALPHAKILL, D3DTALPHAKILL_DISABLE );
    g_TextureStageState.Set( 0, D3DTSS_MAGFILTER, D3DTEXF_LINEAR );
    g_TextureStageState.Set( 0, D3DTSS_MINFILTER, D3DTEXF_LINEAR );
    g_RenderState.Set( D3DRS_ALPHABLENDENABLE, FALSE );
    g_RenderState.Set( D3DRS_ALPHATESTENABLE, FALSE );
    g_RenderState.Set( D3DRS_ZENABLE, TRUE );
    g_RenderState.Set( D3DRS_ZWRITEENABLE, TRUE );

    // SetupDistortionConsts
    if( m_pInst->Flags & render::GLOWING )
    {
        g_RenderState.Set( D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_ALL );
        s_bForcedToGlow = TRUE;
    }
    else
        g_RenderState.Set( D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE );

    // c-2: screen 0..1 to texture UV. The Xbox's linear copy took texel
    // coordinates (0..448, 0..336) and pushed them 8 texels per unit of normal
    // (c-1.w); the Vita's are 0..1 in both axes, with one scale for both.
    // 8/448: the Xbox's push scaled to the panel (about 12.9 px on average,
    // its 11.4 px of 480 lines at 544), 17 px across and 9.7 px down.
    const f32 Push = 8.0f / 448.0f;
    // c0.a: the Xbox wrote Inst.Alpha (0..255) into a constant its GPU clamps to 1
    const f32 Alpha = MIN( 1.0f, (f32)m_pInst->Alpha );
    const f32 Ambient[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    const f32 C7[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    const f32 C0[4] = { 0.0f, 0.0f, Ambient[3], Alpha };
    const f32 C2[8] = { 0.0f, 0.0f, 1.0f, 1.0f,   0.5f, 0.0f, 1.0f, Push };
    matrix4 Rot( m_NormalRot );
    matrix4 W2V( vita_RenderView()->GetW2V() * Rot );
    g_pd3dDevice->SetVertexShaderConstant( -5, &W2V, 3 );
    g_pd3dDevice->SetVertexShaderConstant( -2, C2, 2 );
    g_pd3dDevice->SetPixelShaderConstant( 6, Ambient, 1 );
    g_pd3dDevice->SetPixelShaderConstant( 7, C7, 1 );
    g_pd3dDevice->SetPixelShaderConstant( 0, C0, 1 );

    s_DistortStats[1]++;
    g_bVitaKeepDestAlpha = TRUE;        // R8d: the glow mask stays, as on the Xbox
    RenderInstance();
    g_bVitaKeepDestAlpha = FALSE;
}

// config.ini Distortion: 1 = draw (default), 0 = off (distorted meshes not drawn,
// as before R8b), 2 = A/B, off for 600 frames then on for 600. Dev switch.
static xbool vita_DistortionOff( void )
{
    static s32   s_Mode = -1;
    static xbool s_bWasOff = FALSE;
    if( s_Mode < 0 )
    {
        s_Mode = vita_config_Int( "Distortion", 1 );
        vita_log( VB_INFO, "distortion: Distortion = %d (1 draw, 0 off, 2 A/B every 600 frames)", (int)s_Mode );
    }
    const xbool bOff = (s_Mode == 0) || (s_Mode == 2 && ((vita_gxm_frame_number() / 600) & 1) == 0);
    if( s_Mode == 2 && bOff != s_bWasOff )
        vita_log( VB_INFO, "distortion A/B: %s from frame %u", bOff ? "OFF" : "ON", vita_gxm_frame_number() );
    s_bWasOff = bOff;
    return bOff;
}

void platform_BeginDistortion( void )
{
    const u32 Frame = vita_gxm_frame_number();
    static u32 s_StatsFrame;
    if( Frame - s_StatsFrame >= 300 )
    {
        if( s_StatsFrame )
            vita_log( VB_GPU, "distortion: last %u frames: %d copies, %d draws, %d frames without a copy, %d copies reused",
                      Frame - s_StatsFrame, s_DistortStats[0], s_DistortStats[1], s_DistortStats[2], s_DistortStats[3] );
        s_StatsFrame = Frame;
        x_memset( s_DistortStats, 0, sizeof(s_DistortStats) );
    }

    // One copy per frame: a later flush in the same frame draws from it too
    if( Frame == s_DistortFrame )
    {
        if( s_bDistortReady )
            s_DistortStats[3]++;
        return;
    }
    s_DistortFrame  = Frame;
    s_bDistortReady = FALSE;
    if( g_pPipeline->m_bPipActive || vita_DistortionOff() )
        return;                         // the Xbox skips its copy in the PIP view too
    if( s_DistortID == -1 )
    {
        s_DistortID = vita_vram_CreateTarget( VITA_DISTORT_W, VITA_DISTORT_H, FALSE, "distortion" );
        if( !vita_vram_GetTarget( s_DistortID ) )
            s_DistortID = 0;
        vita_log( VB_VMEM, "distortion: frame copy target %dx%d %s", VITA_DISTORT_W, VITA_DISTORT_H,
                  s_DistortID ? "made" : "could not be made: distorted meshes not drawn" );
    }
    vita_gxm_target* pTarget = (s_DistortID > 0) ? vita_vram_GetTarget( s_DistortID ) : NULL;
    if( !pTarget )
        return;

    // Depth must survive the split: asked a frame ahead, so the first frame
    // with a distorted mesh in view has no copy and does not draw it
    vita_gxm_keep_depth_request();
    if( !vita_gxm_keep_depth_active() )
    {
        s_DistortStats[2]++;
        return;
    }
    const f32 Dst[4] = { 0.0f, 0.0f, (f32)VITA_DISTORT_W, (f32)VITA_DISTORT_H };
    const f32 UV [4] = { 0.0f, 0.0f, 1.0f, 1.0f };     // the whole view (single player: full screen)
    vita_gxm_target_begin( pTarget, 0xFF000000 );
    vita_gxm_blit( &vita_FrameTexture(), Dst, UV, NULL );
    vita_gxm_target_end( true );
    s_bDistortReady = TRUE;
    s_DistortStats[0]++;
}

void platform_EndDistortion( void )
{
    // Empty on the Xbox too.
}

// The scope texture: the centre of the frame drawn so far (U 3/8..5/8,
// V 5/14..9/14 of the whole frame, as the Xbox), copied by splitting the
// display scene. Depth and stencil carry over the split only in frames that
// store them, so the first frame that asks keeps the texture's last copy.
//
// PostReuse (config.ini; 1 = default, 0 = as before, 2 = A/B, two timing reports each, so
// that it can run together with RawJobs = 2): every split and every target costs GPU time
// whatever its size. So the glow and distance blur images are made in every second frame
// and shown in two, and the scope copy waits for the split that makes them. The lens shows
// the copy of the frame before anyway: it is drawn before the copy is made.
static xbool vita_PostReuse( void )
{
    static s32 s_Mode = -1, s_Was = -1;
    if( s_Mode < 0 )
    {
        s_Mode = vita_config_Int( "PostReuse", 1 );
        vita_log( VB_INFO, "post effects: PostReuse = %d (1 glow and blur images made every second frame, 0 every frame, "
                  "2 A/B, two timing reports each)", (int)s_Mode );
    }
    if( s_Mode != 2 )
        return s_Mode != 0;
    const s32 bOn = ((vita_gxm_gpu_log_count() >> 1) & 1) ? 1 : 0;
    if( s_Was != bOn )
        vita_log( VB_INFO, "PostReuse A/B: %s from frame %u", bOn ? "ON" : "OFF", vita_gxm_frame_number() );
    s_Was = bOn;
    return bOn;
}

// PainReuse (config.ini; 1 = default, 0 = as before, 2 = A/B per timing report): PostReuse in
// the pain blur too. Its image, with the tint and the shift, is then shown in two frames.
static xbool vita_PainReuse( void )
{
    static s32 s_Mode = -1, s_Was = -1;
    if( s_Mode < 0 )
    {
        s_Mode = vita_config_Int( "PainReuse", 1 );
        vita_log( VB_INFO, "post effects: PainReuse = %d (1 pain blur images made every second frame, 0 every frame, "
                  "2 A/B per timing report)", (int)s_Mode );
    }
    if( s_Mode != 2 )
        return s_Mode != 0;
    const s32 bOn = (vita_gxm_gpu_log_count() & 1) ? 1 : 0;
    if( s_Was != bOn )
        vita_log( VB_INFO, "PainReuse A/B: %s from frame %u", bOn ? "ON" : "OFF", vita_gxm_frame_number() );
    s_Was = bOn;
    return bOn;
}

// TrailReuse (config.ini; 1 = default, 0 = as before, 2 = A/B per timing report): PostReuse in
// mutant vision too. Its trail fades by the time that passed, not by frames, so the speed stays.
static xbool vita_TrailReuse( void )
{
    static s32 s_Mode = -1, s_Was = -1;
    if( s_Mode < 0 )
    {
        s_Mode = vita_config_Int( "TrailReuse", 1 );
        vita_log( VB_INFO, "post effects: TrailReuse = %d (1 mutant vision images made every second frame, 0 every frame, "
                  "2 A/B per timing report)", (int)s_Mode );
    }
    if( s_Mode != 2 )
        return s_Mode != 0;
    const s32 bOn = (vita_gxm_gpu_log_count() & 1) ? 1 : 0;
    if( s_Was != bOn )
        vita_log( VB_INFO, "TrailReuse A/B: %s from frame %u", bOn ? "ON" : "OFF", vita_gxm_frame_number() );
    s_Was = bOn;
    return bOn;
}

static s32   s_ScopeID;                 // the texture a scope copy was asked for
static xbool s_bScopeWanted;            // asked for, and the post effects have not looked at it yet
static xbool s_bScopeAimed;             // the player looks through the lens: a copy every frame

// The copy itself, into the scope's target, which stays open: the caller goes on to
// another target or back to the screen.
static xbool vita_ScopeCopyOpen( void )
{
    vita_gxm_target* pTarget = vita_vram_GetTarget( s_ScopeID );
    s32 W = 0, H = 0;
    if( !pTarget || !vita_vram_GetTexture( s_ScopeID, &W, &H ) )
        return FALSE;
    const f32 Dst[4] = { 0.0f, 0.0f, (f32)W, (f32)H };
    const f32 UV [4] = { 3.0f / 8.0f, 5.0f / 14.0f, 5.0f / 8.0f, 9.0f / 14.0f };
    vita_gxm_target_begin( pTarget, 0xFF000000 );
    vita_gxm_blit( &vita_FrameTexture(), Dst, UV, NULL );
    return TRUE;
}

static void vita_FrameCopyJob( const void* pData )
{
    const s32 VRAMID = *(const s32*)pData;
    vita_gxm_target* pTarget = vita_vram_GetTarget( VRAMID );
    s32 W = 0, H = 0;
    if( !pTarget || !vita_vram_GetTexture( VRAMID, &W, &H ) )
        return;
    vita_gxm_keep_depth_request();
    if( !vita_gxm_keep_depth_active() )
        return;
    const SceGxmTexture& s_Frame = vita_FrameTexture();
    const f32 Dst[4] = { 0.0f, 0.0f, (f32)W, (f32)H };
    const f32 UV [4] = { 3.0f / 8.0f, 5.0f / 14.0f, 5.0f / 8.0f, 9.0f / 14.0f };
    vita_gxm_target_begin( pTarget, 0xFF000000 );
    vita_gxm_blit( &s_Frame, Dst, UV, NULL );
    vita_gxm_target_end( true );
    static s32 s_nLogged;
    if( s_nLogged < 3 )
    {
        s_nLogged++;
        vita_log( VB_INFO, "render: scope frame copy into #%d (%dx%d)", VRAMID, W, H );
    }
}

void xbox_FrameCopy( s32 VRAMID )
{
    vita_queue_push( vita_FrameCopyJob, &VRAMID, sizeof(VRAMID) );
}

struct vita_scope_job { s32 VRAMID; xbool bAimed; };

static void vita_ScopeFrameCopyJob( const void* pData )
{
    const vita_scope_job& J = *(const vita_scope_job*)pData;
    const xbool bNobodyLooked = s_bScopeWanted;     // no post effects ran since the last one: copy here
    s_bScopeWanted = vita_PostReuse();
    s_ScopeID      = J.VRAMID;
    s_bScopeAimed  = J.bAimed;
    if( !s_bScopeWanted || bNobodyLooked )
        vita_FrameCopyJob( &J.VRAMID );
    else if( J.bAimed )
        vita_gxm_keep_depth_request();              // may split in a frame that makes no images
}

void vita_ScopeFrameCopy( s32 VRAMID, xbool bAimed )
{
    vita_scope_job J;
    J.VRAMID = VRAMID;
    J.bAimed = bAimed;
    vita_queue_push( vita_ScopeFrameCopyJob, &J, sizeof(J) );
}

// Sniper scope blur (Xbox: geom_mgr.inl xbox_ApplyScopeBlur, BlurScopeCentre,
// BlurScopeRemains). The Xbox samples kSAMPLE1, the frame shrunk to about a
// third and blurred by its glow chain; the Vita splits the scene once to make
// the same from the frame drawn so far (320x184, 4 averaged bilinear taps).
// Outside the lens (the mask's alpha, mirrored into four quarters around the
// view's centre, plus the rest of the view) it draws that copy, darkened by
// the Xbox's 32/255 constant-alpha pass, and marks it in the stencil, so the
// scan lines drawn next (vita_gxm_scope_mask) stay outside the lens too.
// View is in game pixels. FALSE when nothing was drawn.
xbool vita_ApplyScopeBlur( const xbitmap& Mask, const rect& View )
{
    static s32 s_BlurID = -1;
    if( s_BlurID == -1 )
        s_BlurID = vita_gxm_scope_ready() ? vita_vram_CreateTarget( 320, 184, FALSE, "scope blur" ) : 0;
    vita_gxm_target* pTarget = vita_vram_GetTarget( s_BlurID );
    s32 MW = 0, MH = 0;
    const SceGxmTexture* pBlur = vita_vram_GetTexture( s_BlurID );
    const SceGxmTexture* pMaskTex = vita_vram_GetTexture( Mask.GetVRAMID(), &MW, &MH );
    if( !pTarget || !pBlur || !pMaskTex )
        return FALSE;

    // 1. The blurred copy (one split; depth is not needed after the HUD).
    const f32 Off[4] = { 1.5f / VITA_SCREEN_W, 1.5f / VITA_SCREEN_H, -1.5f / VITA_SCREEN_W, 1.5f / VITA_SCREEN_H };
    const f32 BDst[4] = { 0.0f, 0.0f, 320.0f, 184.0f };
    const f32 BUV [4] = { 0.0f, 0.0f, 1.0f, 1.0f };
    vita_gxm_target_begin( pTarget, 0xFF000000 );
    vita_gxm_blit( &vita_FrameTexture(), BDst, BUV, Off );
    vita_gxm_target_end( false );

    // 2. The outside of the lens, in game pixels as the Xbox.
    SceGxmTexture MaskTex = *pMaskTex;
    sceGxmTextureSetUAddrMode( &MaskTex, SCE_GXM_TEXTURE_ADDR_CLAMP );
    sceGxmTextureSetVAddrMode( &MaskTex, SCE_GXM_TEXTURE_ADDR_CLAMP );
    sceGxmTextureSetMinFilter( &MaskTex, SCE_GXM_TEXTURE_FILTER_LINEAR );
    sceGxmTextureSetMagFilter( &MaskTex, SCE_GXM_TEXTURE_FILTER_LINEAR );
    const f32 Dx = View.Min.X, Dy = View.Min.Y, Wd = View.GetWidth(), Hd = View.GetHeight();
    const f32 Ox = Dx + Wd * 0.5f, Oy = Dy + Hd * 0.5f;
    f32 W0 = (f32)MW, H0 = (f32)MH;
    const f32 Scale = MIN( (W0 * 2.0f < Wd) ? 1.0f : Wd / (W0 * 2.0f), (H0 * 2.0f < Hd) ? 1.0f : Hd / (H0 * 2.0f) );
    W0 *= Scale;
    H0 *= Scale;
    const f32 sx = (f32)VITA_SCREEN_W / (f32)g_PhysW, sy = (f32)VITA_SCREEN_H / (f32)g_PhysH;
    const f32 Dark = 1.0f - 32.0f / 255.0f;
    struct quad { f32 X0, Y0, X1, Y1, U0, V0, U1, V1; };
    const quad Q[8] =
    {
        // the four mirrored quarters of the mask (Xbox UVs 0..-1 with wrap)
        { Ox - W0, Oy - H0, Ox,      Oy,      0, 0, 1, 1 },
        { Ox,      Oy - H0, Ox + W0, Oy,      1, 0, 0, 1 },
        { Ox - W0, Oy,      Ox,      Oy + H0, 0, 1, 1, 0 },
        { Ox,      Oy,      Ox + W0, Oy + H0, 1, 1, 0, 0 },
        // the rest of the view: above, left, right, below
        { Dx,      Dy,      Dx + Wd, Oy - H0, 0, 0, 0, 0 },
        { Dx,      Oy - H0, Ox - W0, Oy + H0, 0, 0, 0, 0 },
        { Ox + W0, Oy - H0, Dx + Wd, Oy + H0, 0, 0, 0, 0 },
        { Dx,      Oy + H0, Dx + Wd, Dy + Hd, 0, 0, 0, 0 },
    };
    for( s32 i = 0; i < 8; i++ )
    {
        const quad& q = Q[i];
        if( q.X1 <= q.X0 || q.Y1 <= q.Y0 )
            continue;
        const f32 Dst[4] = { q.X0 * sx, q.Y0 * sy, q.X1 * sx, q.Y1 * sy };
        const f32 UV0[4] = { q.U0, q.V0, q.U1, q.V1 };
        const f32 UV1[4] = { q.X0 / g_PhysW, q.Y0 / g_PhysH, q.X1 / g_PhysW, q.Y1 / g_PhysH };
        vita_gxm_scope_quad( i < 4 ? &MaskTex : NULL, pBlur, Dst, UV0, UV1, Dark );
    }
    vita_gxm_scope_mask( true );
    static s32 s_nLogged;
    if( s_nLogged < 3 )
    {
        s_nLogged++;
        vita_log( VB_INFO, "render: sniper scope blur (mask %dx%d, view %.0fx%.0f)", MW, MH, Wd, Hd );
    }
    return TRUE;
}

void vita_EndScopeBlur( void )
{
    vita_gxm_scope_mask( false );
}

//==============================================================================
//  Dynamic shadows (R8c). Port of the Xbox shadow pass (geom_mgr.inl
//  AddDirShadowProjector, SkinCastShadow, RenderToShadows, EndShadowPass).
//  Cast, as on the Xbox: each skinned caster is drawn from its light into one
//  colour channel of a texture, four casters to a texture.
//  Receive, not as on the Xbox: it wrote a mask into the frame's alpha before
//  its light-map pass read it. The Vita lights and textures in one pass, whose
//  opaque draws would overwrite that mask, so the receivers are queued here and
//  drawn once more after the opaque scene, multiplying the frame by the shadow.
//  Where two casters' shadows overlap, both multiply (the Xbox has one level).
//==============================================================================

enum
{
    VITA_SHADOW_W       = 320,          // drawn area; Xbox: half its 640x480 frame
    VITA_SHADOW_H       = 256,
    VITA_SHADOW_BORDER  = 32,           // stays white, so clamped reads are lit; one GXM tile,
                                        // because the region clip works in whole tiles
    VITA_SHADOW_TEX_W   = VITA_SHADOW_W + 2 * VITA_SHADOW_BORDER,
    VITA_SHADOW_TEX_H   = VITA_SHADOW_H + 2 * VITA_SHADOW_BORDER,
    VITA_SHADOW_TARGETS = 2,
    VITA_SHADOW_CASTERS = 4 * VITA_SHADOW_TARGETS,      // the Xbox's MAX_SHADOWBUFFER = 8
    VITA_SHADOW_QUEUE   = 256,
};

struct vita_shadow_draw
{
    matrix4         L2W;                // receivers: a copy
    render_instance Inst;
    geom*           pGeom;
    s32             iSubMesh;
    s32             iProj;
};

static matrix4          s_ShadowW2C[VITA_SHADOW_CASTERS];
static matrix4          s_ShadowW2V[VITA_SHADOW_CASTERS];
static s32              s_ShadowID[VITA_SHADOW_TARGETS] = { -1, -1 };   // -1 not tried, 0 failed
static vita_shadow_draw s_ShadowRecv[VITA_SHADOW_QUEUE];
static s32              s_nShadowRecv;
static vita_shadow_draw s_ShadowLate[VITA_SHADOW_QUEUE];    // casters 4-7: their own scene
static s32              s_nShadowLate;
static u32              s_ShadowCastMask;                   // projectors drawn this frame
static s32              s_ShadowTarget = -1;                // cast target open now
static xbool            s_bShadowsOn;
static geom*            s_pShadowGeom;
static s32              s_ShadowSubMesh;
static s32              s_ShadowStats[5];       // casters, cast draws, receive draws, scenes, draws over a limit

// EndShadowPass adds 0.85 * 192/255 to the mask: the light left in full shadow
static const f32 s_ShadowFloor = 0.85f * 192.0f / 255.0f;

// config.ini Shadows: 1 = on (default), 0 = off (as before R8c), 2 = A/B every 600 frames
static xbool vita_ShadowsOff( void )
{
    static s32   s_Mode = -1;
    static xbool s_bWasOff = FALSE;
    if( s_Mode < 0 )
    {
        s_Mode = vita_config_Int( "Shadows", 1 );
        vita_log( VB_INFO, "shadows: Shadows = %d (1 on, 0 off, 2 A/B every 600 frames)", (int)s_Mode );
    }
    const xbool bOff = (s_Mode == 0) || (s_Mode == 2 && ((vita_gxm_frame_number() / 600) & 1) == 0);
    if( s_Mode == 2 && bOff != s_bWasOff )
        vita_log( VB_INFO, "shadows A/B: %s from frame %u", bOff ? "OFF" : "ON", vita_gxm_frame_number() );
    s_bWasOff = bOff;
    return bOff;
}

static vita_gxm_target* vita_ShadowTarget( s32 i )
{
    if( s_ShadowID[i] == -1 )
    {
        s_ShadowID[i] = vita_vram_CreateTarget( VITA_SHADOW_TEX_W, VITA_SHADOW_TEX_H, FALSE, "shadow" );
        if( !vita_vram_GetTarget( s_ShadowID[i] ) )
            s_ShadowID[i] = 0;
        if( !s_ShadowID[i] )
            vita_log( VB_VMEM, "shadows: target %d could not be made: casters %d-%d have no shadow", (int)i, (int)(i * 4), (int)(i * 4 + 3) );
    }
    return (s_ShadowID[i] > 0) ? vita_vram_GetTarget( s_ShadowID[i] ) : NULL;
}

// AddDirShadowProjector; s_nDynamicShadows is this projector's index (Render.cpp counts after the call)
void platform_AddDirShadowProjection( const matrix4& L2W, f32 Width, f32 Height, f32 NearZ, f32 FarZ )
{
    if( s_nDynamicShadows >= VITA_SHADOW_CASTERS )
        return;
    matrix4 W2Proj = L2W;
    W2Proj.InvertRT();
    matrix4 Proj2Clip;
    Proj2Clip.Identity();
    Proj2Clip(0,0) =  2.0f / Width;
    Proj2Clip(1,1) = -2.0f / Height;
    Proj2Clip(2,2) =  1.0f / (FarZ - NearZ);
    Proj2Clip(3,2) = NearZ / (FarZ - NearZ);
    s_ShadowW2C[ s_nDynamicShadows ] = Proj2Clip * W2Proj;
    W2Proj.ClearTranslation();
    s_ShadowW2V[ s_nDynamicShadows ] = W2Proj;
}

// Xbox: BeginShadowPass also flips the frame and clears it; the Vita's frame has begun
void platform_BeginShadowShaders( void )
{
    const u32 Frame = vita_gxm_frame_number();
    static u32 s_StatsFrame;
    if( Frame - s_StatsFrame >= 300 )
    {
        if( s_StatsFrame && (s_ShadowStats[1] || s_ShadowStats[4]) )
            vita_log( VB_GPU, "shadows: last %u frames: %d casters, %d cast draws, %d receive draws, %d cast scenes, %d draws over a limit",
                      Frame - s_StatsFrame, s_ShadowStats[0], s_ShadowStats[1], s_ShadowStats[2], s_ShadowStats[3], s_ShadowStats[4] );
        s_StatsFrame = Frame;
        x_memset( s_ShadowStats, 0, sizeof(s_ShadowStats) );
    }
    s_nShadowRecv    = 0;
    s_nShadowLate    = 0;
    s_ShadowCastMask = 0;
    s_ShadowTarget   = -1;
    s_bShadowsOn     = !g_pPipeline->m_bPipActive && !vita_ShadowsOff();
}

void platform_EndShadowShaders ( void ) {}
void platform_StartShadowCast  ( void ) {}

void platform_BeginShadowCastSkin( geom* pGeom, s32 iSubMesh )
{
    s_pShadowGeom   = pGeom;
    s_ShadowSubMesh = iSubMesh;
}

static void vita_DrawShadowCaster( render_instance& Inst, geom* pGeom, s32 iSubMesh, s32 iProj )
{
    const s32 iTarget = iProj / 4;
    if( s_ShadowTarget != iTarget )
    {
        // Cleared to white. Depth is not kept: nothing is in the frame yet but its clear.
        vita_gxm_target_begin( vita_ShadowTarget( iTarget ), 0xFFFFFFFF, true );
        s_ShadowTarget = iTarget;
        s_ShadowStats[3]++;
    }

    static const u32 Channel[4] = { D3DCOLORWRITEENABLE_RED, D3DCOLORWRITEENABLE_GREEN, D3DCOLORWRITEENABLE_BLUE, D3DCOLORWRITEENABLE_ALPHA };
    const vita_texture_stages Textures = g_Texture;
    g_RenderState.Push();
    g_RenderState.Set( D3DRS_ALPHATESTENABLE, FALSE );
    g_RenderState.Set( D3DRS_ALPHABLENDENABLE, FALSE );     // one level, so overlapping limbs do not add up
    g_RenderState.Set( D3DRS_COLORWRITEENABLE, Channel[iProj & 3] );
    g_RenderState.Set( D3DRS_CULLMODE, D3DCULL_NONE );
    g_RenderState.Set( D3DRS_ZENABLE, FALSE );
    g_RenderState.Set( D3DRS_ZWRITEENABLE, FALSE );
    for( s32 i = 0; i < 4; i++ )
    {
        g_Texture.Clear( i );
        g_TextureStageState.Set( i, D3DTSS_ALPHAKILL, D3DTALPHAKILL_DISABLE );
    }

    g_pPipeline->BeginSkin( pGeom, iSubMesh );
    g_pPipeline->m_pInst = &Inst;
    vs::desc VSFlags; VSFlags.clear(); VSFlags.oSt_CastShadowSkin = true;
    ps::desc PSFlags; PSFlags.clear(); PSFlags.bShadow = true;
    g_pShaderMgr->Link( VSFlags, PSFlags );
    const f32 Shade[4] = { s_ShadowFloor, s_ShadowFloor, s_ShadowFloor, s_ShadowFloor };
    g_pd3dDevice->SetPixelShaderConstant( 0, Shade, 1 );
    g_pd3dDevice->SetVertexShaderConstant( -31, &s_ShadowW2C[iProj], 4 );
    vita_d3d_SetTargetRect( VITA_SHADOW_BORDER, VITA_SHADOW_BORDER, VITA_SHADOW_W, VITA_SHADOW_H );
    g_pPipeline->RenderInstance();
    vita_d3d_SetTargetRect( 0, 0, 0, 0 );
    g_pPipeline->End();
    g_Texture = Textures;
    g_RenderState.Pop();

    if( !(s_ShadowCastMask & (1u << iProj)) )
        s_ShadowStats[0]++;
    s_ShadowCastMask |= 1u << iProj;
    s_ShadowStats[1]++;
}

void platform_RenderShadowCastSkin( render_instance& Inst, s32 iProj )
{
    if( !s_bShadowsOn )
        return;
    if( iProj >= VITA_SHADOW_CASTERS )
    {
        s_ShadowStats[4]++;
        return;
    }
    if( !vita_ShadowTarget( iProj / 4 ) )
        return;
    if( iProj < 4 )
    {
        vita_DrawShadowCaster( Inst, s_pShadowGeom, s_ShadowSubMesh, iProj );
        return;
    }
    // The sort puts projectors last, so switching targets here would restart
    // (and clear) a scene per draw: casters 4-7 wait for EndShadowCast
    if( s_nShadowLate == VITA_SHADOW_QUEUE )
    {
        s_ShadowStats[4]++;
        return;
    }
    vita_shadow_draw& D = s_ShadowLate[s_nShadowLate++];
    D.Inst     = Inst;
    D.pGeom    = s_pShadowGeom;
    D.iSubMesh = s_ShadowSubMesh;
    D.iProj    = iProj;
}

void platform_EndShadowCastSkin( void ) {}

void platform_EndShadowCast( void )
{
    for( s32 i = 0; i < s_nShadowLate; i++ )
        vita_DrawShadowCaster( s_ShadowLate[i].Inst, s_ShadowLate[i].pGeom, s_ShadowLate[i].iSubMesh, s_ShadowLate[i].iProj );
    s_nShadowLate = 0;
    if( s_ShadowTarget >= 0 )
        vita_gxm_target_end( false );
    s_ShadowTarget = -1;
}

void platform_StartShadowReceive( void ) {}
void platform_EndShadowReceive  ( void ) {}

void platform_BeginShadowReceiveRigid( geom* pGeom, s32 iSubMesh )
{
    s_pShadowGeom   = pGeom;
    s_ShadowSubMesh = iSubMesh;
}

void platform_RenderShadowReceiveRigid( render_instance& Inst, s32 iProj )
{
    if( !s_bShadowsOn || iProj >= VITA_SHADOW_CASTERS || !(s_ShadowCastMask & (1u << iProj)) )
        return;
    // Alpha materials that fill depth receive on the Xbox. Here they are drawn
    // after the shadows, which would land on what is behind them.
    const geom::material& Mat = s_pShadowGeom->m_pMaterial[ s_pShadowGeom->m_pSubMesh[s_ShadowSubMesh].iMaterial ];
    if( IsAlphaMaterial( (material_type)Mat.Type ) )
        return;
    if( s_nShadowRecv == VITA_SHADOW_QUEUE )
    {
        s_ShadowStats[4]++;
        return;
    }
    vita_shadow_draw& D = s_ShadowRecv[s_nShadowRecv++];
    D.Inst     = Inst;
    D.L2W      = Inst.Data.Rigid.pL2W[0];
    D.pGeom    = s_pShadowGeom;
    D.iSubMesh = s_ShadowSubMesh;
    D.iProj    = iProj;
    D.Inst.Data.Rigid.pL2W = &D.L2W;
}

void platform_EndShadowReceiveRigid( void ) {}

static xbool vita_ShadowsPending( void ) { return s_nShadowRecv && !g_pPipeline->m_bPipActive; }

// RenderToShadows, pass two, on the frame's colour. Render.cpp calls this in the
// normal render between the opaque and the alpha materials.
static void vita_RenderShadowReceivers( void )
{
    if( !vita_ShadowsPending() )
        return;
    VITA_SPLIT_TIME( RecvUS );
    const vita_texture_stages      Textures = g_Texture;
    const vita_texture_stage_state Stages   = g_TextureStageState;
    g_RenderState.Push();
    g_RenderState.Set( D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE );
    g_RenderState.Set( D3DRS_ALPHATESTENABLE, FALSE );
    g_RenderState.Set( D3DRS_ALPHABLENDENABLE, TRUE );
    g_RenderState.Set( D3DRS_SRCBLEND, D3DBLEND_ZERO );
    g_RenderState.Set( D3DRS_DESTBLEND, D3DBLEND_SRCALPHA );
    g_RenderState.Set( D3DRS_BLENDOP, D3DBLENDOP_ADD );
    g_RenderState.Set( D3DRS_CULLMODE, D3DCULL_CW );
    g_RenderState.Set( D3DRS_ZFUNC, D3DCMP_LESSEQUAL );
    g_RenderState.Set( D3DRS_ZENABLE, TRUE );
    g_RenderState.Set( D3DRS_ZWRITEENABLE, FALSE );
    for( s32 i = 0; i < 4; i++ )
    {
        g_Texture.Clear( i );
        g_TextureStageState.Set( i, D3DTSS_ALPHAKILL, D3DTALPHAKILL_DISABLE );
    }
    g_TextureStageState.Set( 0, D3DTSS_VITA_LODBIAS, 0 );
    g_TextureStageState.Set( 0, D3DTSS_MAGFILTER, D3DTEXF_LINEAR );     // Xbox: GAUSSIANCUBIC, a little softer
    g_TextureStageState.Set( 0, D3DTSS_MINFILTER, D3DTEXF_LINEAR );
    g_TextureStageState.Set( 0, D3DTSS_MIPFILTER, D3DTEXF_NONE );
    g_TextureStageState.Set( 0, D3DTSS_ADDRESSU, D3DTADDRESS_CLAMP );
    g_TextureStageState.Set( 0, D3DTSS_ADDRESSV, D3DTADDRESS_CLAMP );

    // This vertex program need not give the depth of the one that drew the
    // surface to the last bit: pull the shadow a little toward the eye.
    static s32 s_Bias = -1;
    if( s_Bias < 0 )
    {
        s_Bias = vita_config_Int( "ShadowBias", 4 );
        s_Bias = MIN( 16, MAX( 0, s_Bias ) );
        vita_log( VB_INFO, "shadows: depth bias ShadowBias = %d", (int)s_Bias );
    }
    sceGxmSetFrontDepthBias( vita_gxm_context(), s_Bias ? -1 : 0, -s_Bias );

    for( s32 i = 0; i < s_nShadowRecv; i++ )
    {
        vita_shadow_draw& D = s_ShadowRecv[i];
        g_pPipeline->BeginRigid( D.pGeom, D.iSubMesh );
        vs::desc VSFlags;
        ps::desc PSFlags;
        g_pPipeline->SetupL2W( D.Inst, VSFlags, PSFlags );
        matrix4 L2C( vita_RenderView()->GetW2C() );
        L2C *= D.L2W;

        matrix4 L2W( D.L2W );
        matrix4 L2S( s_ShadowW2C[D.iProj] * L2W );
        L2S.Scale    ( vector3( 0.5f, -0.5f, 1.0f ) );
        L2S.Translate( vector3( 0.5f,  0.5f, 0.0f ) );
        L2W.ClearTranslation();
        matrix4 L2V( s_ShadowW2V[D.iProj] * L2W );

        VSFlags.clear();
        VSFlags.oPos_Rigid       = true;
        VSFlags.oT0_ShadowCreate = true;
        PSFlags.clear();
        PSFlags.oT0Shadow        = true;
        PSFlags.xfc_Std          = true;
        g_Texture.Set( 0, s_ShadowID[D.iProj / 4] );
        g_pShaderMgr->Link( 1, &L2C, VSFlags, NULL, PSFlags );

        const s32 c = D.iProj & 3;
        const f32 Channel[4] = { f32(c == 0), f32(c == 1), f32(c == 2), f32(c == 3) };
        // c-27, c-26: the drawn area in the texture (Xbox: in texels of a linear texture)
        const f32 Cst[8] =
        {
            0.0f, 0.0f, 0.0f, 0.0f,
            f32(VITA_SHADOW_BORDER) / VITA_SHADOW_TEX_W, f32(VITA_SHADOW_BORDER) / VITA_SHADOW_TEX_H,
            f32(VITA_SHADOW_W)      / VITA_SHADOW_TEX_W, f32(VITA_SHADOW_H)      / VITA_SHADOW_TEX_H,
        };
        g_pd3dDevice->SetVertexShaderConstant( -27, Cst, 2 );
        g_pd3dDevice->SetVertexShaderConstant( -31, &L2S, 4 );
        g_pd3dDevice->SetVertexShaderConstant(  80, &L2V, 4 );
        g_pd3dDevice->SetPixelShaderConstant( 0, Channel, 1 );
        g_pPipeline->RenderInstance();
        g_pPipeline->End();
    }
    s_ShadowStats[2] += s_nShadowRecv;
    s_nShadowRecv = 0;

    sceGxmSetFrontDepthBias( vita_gxm_context(), 0, 0 );
    g_Texture           = Textures;
    g_TextureStageState = Stages;
    g_RenderState.Pop();
}

//------------------------------------------------------------------------------
// R8d post effects (Xbox: geom_mgr.inl PostEffect, BloomFilter, JitterGlows,
// ApplyGlow, SetupDepthOfField, BlendEffects): glow, pain blur, distance blur. The
// Xbox composes the frame from an off-screen copy; the Vita splits the scene once,
// builds small images and blends them over the display frame. All through the
// scope and blit programs, or the cheaper ones made during play (FastPost).
//
// Every extra scene costs GPU time whatever its size, so the glow (left) and the
// plain frame (right) are shrunk side by side in one target:
//    QUARTER 240x136 each   the frame's 4x4 block averages (Xbox 256x192, gaussian)
//    SMALL   120x68  each   glow blurred across | frame for the distance blur (Xbox 64x48 | 128x96)
//    FINAL   120x68         glow blurred down
//------------------------------------------------------------------------------

#define VITA_POST_QW    240
#define VITA_POST_QH    136
#define VITA_POST_QX    256             // the right image's left edge
#define VITA_POST_SW    120
#define VITA_POST_SH    68
#define VITA_POST_SX    128             // 8 texels apart: the blur's shifted copies reach 6 over

enum { POST_QUARTER, POST_SMALL, POST_FINAL, POST_TRAIL0, POST_TRAIL1, POST_PAIN, POST_TARGETS };
static s32 s_PostID[POST_TARGETS];
static s32 s_PostMade = -1;             // -1 not tried, 0 failed, 1 ready
static u32 s_PostStats[5];              // frames with: glow, mutant trail, pain blur, distance blur, images used again

static xbool vita_PostInit( void )
{
    if( s_PostMade < 0 )
    {
        static const s32 Size[POST_TARGETS][2] =
        {
            { VITA_POST_QX + VITA_POST_QW, VITA_POST_QH }, { VITA_POST_SX + VITA_POST_SW, VITA_POST_SH },
            { VITA_POST_SW, VITA_POST_SH }, { VITA_POST_SW, VITA_POST_SH }, { VITA_POST_SW, VITA_POST_SH },
            { VITA_POST_QW, VITA_POST_QH },
        };
        s_PostMade = vita_gxm_post_ready() ? 1 : 0;
        for( s32 i = 0; i < POST_TARGETS && s_PostMade; i++ )
        {
            s_PostID[i] = vita_vram_CreateTarget( Size[i][0], Size[i][1], FALSE, "post effect" );
            if( s_PostID[i] <= 0 || !vita_vram_GetTarget( s_PostID[i] ) )
                s_PostMade = 0;
        }
        vita_log( VB_VMEM, "post effects: targets %s", s_PostMade ? "made" : "could not be made: no glow or blur" );
    }
    return s_PostMade == 1;
}

static vita_gxm_target*     PostTarget( s32 i ) { return vita_vram_GetTarget ( s_PostID[i] ); }
static const SceGxmTexture* PostTex   ( s32 i ) { return vita_vram_GetTexture( s_PostID[i] ); }

// config.ini Glow, PainBlur, FarBlur: 1 = on (default), 0 = off (as before R8d), 2 = A/B. Dev
// switches. The periods differ (10 and 20 s), so two effects in A/B show all four pairs; in
// seconds, not frames, so that slow levels still switch.
struct post_switch { const char* pKey; u32 Period; s32 Mode; xbool bWasOff; };
static xbool vita_PostOff( post_switch& S )
{
    if( S.Mode < 0 )
    {
        S.Mode = vita_config_Int( S.pKey, 1 );
        vita_log( VB_INFO, "post effects: %s = %d (1 on, 0 off, 2 A/B every %u s)", S.pKey, (int)S.Mode, S.Period );
    }
    const xbool bOff = (S.Mode == 0) || (S.Mode == 2 && (((u32)(sceKernelGetProcessTimeWide() / 1000000) / S.Period) & 1) == 0);
    if( S.Mode == 2 && bOff != S.bWasOff )
        vita_log( VB_INFO, "%s A/B: %s from frame %u", S.pKey, bOff ? "OFF" : "ON", vita_gxm_frame_number() );
    S.bWasOff = bOff;
    return bOff;
}

// One direction of JitterGlows: nine copies, one step apart, added with the Xbox's weights
// (n / 255). A step is one texel of its 64x48 target: 120 / 64 * 3/4 (4:3 to 16:9) = 68 / 48.
static void vita_GlowJitter( const SceGxmTexture* pSrc, const f32* pUV, xbool bVertical )
{
    static const f32 Horz[5] = { 24.0f, 20.0f, 16.0f, 10.0f,  8.0f };
    static const f32 Vert[5] = { 96.0f, 40.0f, 32.0f, 20.0f, 16.0f };
    const f32  Step = (f32)VITA_POST_SH / 48.0f;
    const f32* pW   = bVertical ? Vert : Horz;
    for( s32 i = -4; i <= 4; i++ )
    {
        const f32 X = bVertical ? 0.0f : i * Step;
        const f32 Y = bVertical ? i * Step : 0.0f;
        const f32 Quad[4] = { X, Y, X + VITA_POST_SW, Y + VITA_POST_SH };
        vita_gxm_post_quad( pSrc, Quad, pUV, pW[ABS(i)] / 255.0f, false, VITA_POST_ADD );
    }
}

static void vita_PostStats( u32 Frame )
{
    static u32 s_StatsFrame;
    if( Frame - s_StatsFrame < 300 )
        return;
    if( s_StatsFrame && (s_PostStats[0] | s_PostStats[2] | s_PostStats[3]) )
        vita_log( VB_GPU, "post effects: last %u frames: glow %u, mutant trail %u, pain blur %u, distance blur %u, images used again %u",
                  Frame - s_StatsFrame, s_PostStats[0], s_PostStats[1], s_PostStats[2], s_PostStats[3], s_PostStats[4] );
    s_StatsFrame = Frame;
    x_memset( s_PostStats, 0, sizeof(s_PostStats) );
}

// config.ini FastPost: 1 = the full-screen quads read their image once (default), 0 = with
// the blit and scope programs, which read it four times and twice, 2 = A/B per timing report.
// The nine glow copies stay as they are: one draw with nine reads was 0.5 ms slower per pass.
static xbool vita_FastPost( void )
{
    static s32 s_Mode = -1, s_Was = -1;
    if( s_Mode < 0 )
    {
        s_Mode = vita_config_Int( "FastPost", 1 );
        vita_log( VB_INFO, "post effects: FastPost = %d (1 one read per pixel, 0 as before, 2 A/B per timing report)", (int)s_Mode );
    }
    if( s_Mode == 0 || !vita_gxm_fast_ready() )
        return FALSE;
    if( s_Mode == 1 )
        return TRUE;
    const xbool bOn = (vita_gxm_gpu_log_count() & 1) != 0;
    if( s_Was != bOn )
        vita_log( VB_INFO, "FastPost A/B: %s from frame %u", bOn ? "ON" : "OFF", vita_gxm_frame_number() );
    s_Was = bOn;
    return bOn;
}

// bGlowDrawn: something wrote the glow mask before the post effects of this frame
static void vita_ApplyPostEffects( const vita_post& Post, xbool bGlowDrawn )
{
    static post_switch s_GlowSwitch = { "Glow",     10, -1, FALSE };
    static post_switch s_PainSwitch = { "PainBlur", 10, -1, FALSE };
    static post_switch s_FarSwitch  = { "FarBlur",  20, -1, FALSE };

    const u32 Frame = vita_gxm_frame_number();
    vita_PostStats( Frame );
    if( g_pPipeline->m_bPipActive )
        return;

    // 1. What this frame needs ------------------------------------------------
    // Mutant vision (forced glows) leaves a trail, which outlives the glow by some frames
    static u32 s_ForcedFrame;           // last frame with a forced glow
    if( s_bForcedToGlow )
        s_ForcedFrame = Frame;
    xbool bGlowOff = vita_PostOff( s_GlowSwitch );
    const xbool bPainOff = vita_PostOff( s_PainSwitch );
    xbool bFarOff  = vita_PostOff( s_FarSwitch );
#if !defined(X_RETAIL)
    if( vita_GpuProbe() & VITA_PROBE_GLOW ) bGlowOff = TRUE;
    if( vita_GpuProbe() & VITA_PROBE_BLUR ) bFarOff  = TRUE;
#endif
    const xbool bTrail = !bGlowOff && s_ForcedFrame && (Frame - s_ForcedFrame < 30);
    xbool       bGlow  = !bGlowOff && (bGlowDrawn || bTrail);
    const xbool bPain  = !bPainOff && Post.bMip && Post.MipOffset > 0.0f;
    xbool       bFar   = !bFarOff  && Post.bMip && Post.MipOffset <= 0.0f;
    const xbool bScope = s_bScopeWanted;            // PostReuse: a scope copy waits for a split
    s_bScopeWanted = FALSE;
    if( !(bGlow || bPain || bFar) || !vita_PostInit() )
    {
        if( bScope && (s_bScopeAimed || (Frame & 1)) && vita_ScopeCopyOpen() )
            vita_gxm_target_end_last( false );
        return;
    }

    // PostReuse: the last frame made the images, so this one shows them again and needs no
    // split. A glow that starts in this frame shows in the next. The depth the distance blur
    // tests is still there; only a frame that makes images has to store it.
    static u32   s_MadeFrame;           // last frame that made images for this
    static xbool s_bMadeGlow, s_bMadeFar, s_bMadePain;
    static s32   s_iMadeGlow;           // the target with the glow to show: with a trail not POST_FINAL
    const xbool bReuseOn = vita_PostReuse();
    const xbool bPainReuse = vita_PainReuse();
    const xbool bEachTrail = bTrail && !vita_TrailReuse();      // the trail's images in every frame
    const xbool bReuse   = bReuseOn && !bEachTrail && s_MadeFrame && Frame - s_MadeFrame == 1
                           && (!bPain || (bPainReuse && s_bMadePain))
                           && (s_bMadeFar || !bFar) && (s_bMadeGlow || s_bMadeFar || s_bMadePain);
#if !defined(X_RETAIL)
    if( bPain )
        vita_gxm_mark_pain();
#endif
    if( bFar && !bReuse )
        bFar = vita_gxm_keep_depth_active();
    if( Post.bMip && Post.MipOffset <= 0.0f && !bFarOff )
    {
        if( !bReuseOn )
            vita_gxm_keep_depth_request();          // from the next frame on
        else if( bReuse || !bFar || bEachTrail )
            vita_gxm_keep_depth_next();             // the next frame makes images
    }
    if( bReuse )
        bGlow = bGlow && s_bMadeGlow;
    if( !(bGlow || bPain || bFar) )
    {
        if( bScope && s_bScopeAimed && vita_ScopeCopyOpen() )
            vita_gxm_target_end_last( false );
        return;
    }
    if( !bReuse )
    {
        s_MadeFrame = ((bPain && !bPainReuse) || bEachTrail) ? 0 : Frame;
        s_bMadeGlow = bGlow;
        s_bMadeFar  = bFar;
        s_bMadePain = bPain;
    }
    s_PostStats[4] += bReuse;
    s_PostStats[0] += bGlow;
    s_PostStats[2] += bPain;
    s_PostStats[3] += bFar;

    const f32 Full[4]   = { 0.0f, 0.0f, 1.0f, 1.0f };
    const f32 QLeft[4]  = { 0.0f, 0.0f, (f32)VITA_POST_QW, (f32)VITA_POST_QH };
    const f32 QRight[4] = { (f32)VITA_POST_QX, 0.0f, (f32)(VITA_POST_QX + VITA_POST_QW), (f32)VITA_POST_QH };
    const f32 SRight[4] = { (f32)VITA_POST_SX, 0.0f, (f32)(VITA_POST_SX + VITA_POST_SW), (f32)VITA_POST_SH };
    const f32 SLeft[4]  = { 0.0f, 0.0f, (f32)VITA_POST_SW, (f32)VITA_POST_SH };
    const f32 QWide = (f32)(VITA_POST_QX + VITA_POST_QW), SWide = (f32)(VITA_POST_SX + VITA_POST_SW);
    const f32 PX = 1.0f / VITA_SCREEN_W, PY = 1.0f / VITA_SCREEN_H;

    // Distance blur weight per layer: four layers of 41/255 reach the Xbox's one half
    const f32 LayerAlpha = 41.0f / 255.0f;
    s32 Glow = bReuse ? s_iMadeGlow : POST_FINAL;
    if( !bReuse )
    {
    if( bScope )
        vita_ScopeCopyOpen();                       // its own small target, before the split's others

    // 2. The frame at a quarter: BloomFilter's masked pixels | everything -------
    // The alpha of a blurred image is its weight when blended; the clears set it.
    const u32 PainAlpha = Post.MipColor.A / 2;    // Xbox: halved, "so the following blits show more colour"
    vita_gxm_target_begin( PostTarget( POST_QUARTER ), PainAlpha << 24 );
    if( bGlow )
        for( s32 i = 0; i < 4; i++ )                // 4 taps of 2x2 pixels, the glow mask tested in each
        {
            const f32 X = (i & 1) ? PX : -PX, Y = (i & 2) ? PY : -PY;
            const f32 UV[4] = { X, Y, 1.0f + X, 1.0f + Y };
            vita_gxm_post_quad( &vita_FrameTexture(), QLeft, UV, 0.25f, true, VITA_POST_ADD );
        }
    if( bPain || bFar )
    {
        const f32 Off[4] = { PX, PY, -PX, PY };
        vita_gxm_blit( &vita_FrameTexture(), QRight, Full, Off );
    }

    // 3. Pain blur (SetupDepthOfField): the frame tinted red, with four copies shifted
    // diagonally blended over it; half of that goes over the frame -------------
    // UVs half a texel in, so the filter does not reach the other image
    const f32 QRightUV[4] = { (VITA_POST_QX + 0.5f) / QWide, 0.5f / VITA_POST_QH,
                              (QWide - 0.5f) / QWide, (VITA_POST_QH - 0.5f) / VITA_POST_QH };
    if( bPain )
    {
        const xcolor C = Post.MipColor;
        vita_gxm_target_begin( PostTarget( POST_PAIN ), 0x80000000u | ((u32)C.B << 16) | ((u32)C.G << 8) | C.R );
        vita_gxm_post_quad( PostTex( POST_QUARTER ), QLeft, QRightUV, 1.0f, false, VITA_POST_MUL );
        const f32 SX = Post.MipOffset * (VITA_POST_QW / 256.0f);     // Xbox: texels of 256x192
        const f32 SY = Post.MipOffset * (VITA_POST_QH / 192.0f);
        for( s32 i = 0; i < 4; i++ )
        {
            const f32 X = (i == 1 || i == 2) ? SX : -SX, Y = (i >= 2) ? SY : -SY;
            const f32 Quad[4] = { X, Y, X + VITA_POST_QW, Y + VITA_POST_QH };
            vita_gxm_blend_quad( PostTex( POST_QUARTER ), Quad, QRightUV, -1.0f );
        }
    }

    // 4. Glow across | the frame for the distance blur --------------------------
    if( bGlow || bFar )
    {
        vita_gxm_target_begin( PostTarget( POST_SMALL ), 41u << 24 );
        if( bGlow )
        {
            const f32 UV[4] = { 0.0f, 0.0f, VITA_POST_QW / QWide, 1.0f };
            vita_GlowJitter( PostTex( POST_QUARTER ), UV, FALSE );
        }
        if( bFar )
        {
            const f32 UV[4] = { VITA_POST_QX / QWide, 0.0f, 1.0f, 1.0f };
            vita_gxm_blit( PostTex( POST_QUARTER ), SRight, UV, NULL );
        }
    }

    // 5. Glow down, and the mutant trail (ApplyGlow) ----------------------------
    if( bGlow )
    {
        const f32 UV[4] = { 0.0f, 0.0f, VITA_POST_SW / SWide, 1.0f };
        vita_gxm_target_begin( PostTarget( POST_FINAL ), 0 );
        vita_GlowJitter( PostTex( POST_SMALL ), UV, TRUE );
    }
    // Without forced glows the Xbox's accumulator keeps 1/80 of the last frame: left
    // out. With them it keeps 68-75 % per frame, pulsing. Its frames were 1/30 s:
    // Keep is that rate for this frame's time, Gain gives the same final level.
    if( bTrail )
    {
        static u32      s_TrailFrame;   // last frame the trail was drawn
        static s32      s_iTrail;
        static f32      s_GlowScale = 0.75f, s_GlowInc = -0.0050f;
        static SceInt64 s_LastUS;
        s_PostStats[1]++;
        const SceInt64 Now = sceKernelGetProcessTimeWide();
        const f32 Frames30 = MINMAX( 0.25f, (f32)(Now - s_LastUS) * (30.0f / 1000000.0f), 3.0f );
        s_LastUS = Now;
        s_GlowScale += s_GlowInc * Frames30;
        if( s_GlowScale >= 0.75f ) { s_GlowScale = 0.75f; s_GlowInc = -0.0050f; }
        if( s_GlowScale <= 0.68f ) { s_GlowScale = 0.68f; s_GlowInc =  0.0050f; }
        const f32 Keep = x_pow( s_GlowScale, Frames30 );
        const f32 Gain = (1.0f - Keep) / (1.0f - s_GlowScale);
        const s32 Last = POST_TRAIL0 + s_iTrail;
        s_iTrail ^= 1;
        Glow = POST_TRAIL0 + s_iTrail;
        vita_gxm_target_begin( PostTarget( Glow ), 0 );
        vita_gxm_post_quad( PostTex( POST_FINAL ), SLeft, Full, Gain, false, VITA_POST_ADD );
        if( s_TrailFrame && Frame - s_TrailFrame <= 2 )
            vita_gxm_post_quad( PostTex( Last ), SLeft, Full, Keep, false, VITA_POST_ADD );
        s_TrailFrame = Frame;
    }
    s_iMadeGlow = Glow;

    // 6. Over the frame (BlendEffects): the blur first, then the glow -----------
    vita_gxm_target_end_last( bFar );   // only the HUD and the fade follow
    }
    else if( bScope && s_bScopeAimed && (!bFar || vita_gxm_keep_depth_active()) && vita_ScopeCopyOpen() )
        vita_gxm_target_end_last( bFar );
    const f32 Screen[4] = { 0.0f, 0.0f, (f32)VITA_SCREEN_W, (f32)VITA_SCREEN_H };
    const xbool bFast = vita_FastPost();
    if( bPain )
        vita_gxm_blend_quad( PostTex( POST_PAIN ), Screen, Full, -1.0f );
    if( bFar )
    {
        // The Xbox's weight comes from its z-buffer's bytes: none below 255/256 of the depth
        // range, from there a ramp of 0 to 1/2. Four depth-tested layers follow the ramp;
        // each starts where it is halfway between two steps.
        const f32 UV[4] = { (VITA_POST_SX + 0.5f) / SWide, 0.5f / VITA_POST_SH,
                            (SWide - 0.5f) / SWide, (VITA_POST_SH - 0.5f) / VITA_POST_SH };
        f32 NearZ, FarZ, Below = 0.0f;
        vita_RenderView()->GetZLimits( NearZ, FarZ );
        static s32 s_nLogged;
        for( s32 i = 0; i < 4; i++ )
        {
            const f32 Above = 1.0f - (1.0f - Below) * (1.0f - LayerAlpha);
            const f32 Depth = (255.0f + (Below + Above)) / 256.0f;      // ramp: weight = 1/2 * fraction
            if( bFast )
                vita_gxm_fast_quad( VITA_FAST_OVER, PostTex( POST_SMALL ), Screen, UV, MIN( Depth, 1.0f ) );
            else
                vita_gxm_blend_quad( PostTex( POST_SMALL ), Screen, UV, MIN( Depth, 1.0f ) );
            if( s_nLogged < 4 )
            {
                s_nLogged++;
                vita_log( VB_INFO, "distance blur: %.0f %% from depth %.5f = %.0f units (near %.0f, far %.0f)", Above * 100.0f,
                          Depth, 2.0f * NearZ * FarZ / (FarZ + NearZ - Depth * (FarZ - NearZ)), NearZ, FarZ );
            }
            Below = Above;
        }
    }
    // The cutoff (mutant vision: 64) keeps the glow off what glows itself (mask above
    // cutoff / 255), so it shows as a halo; 255 = everywhere. The Vita weighs it by 1 - mask.
    if( bGlow && bFast )
        vita_gxm_fast_quad( Post.GlowCutoff < 255 ? VITA_FAST_ADD_UNMASKED : VITA_FAST_ADD, PostTex( Glow ), Screen, Full, -1.0f );
    else if( bGlow )
        vita_gxm_post_quad( PostTex( Glow ), Screen, Full, 1.0f, false,
                            Post.GlowCutoff < 255 ? VITA_POST_ADD_UNMASKED : VITA_POST_ADD );
}

struct vita_post_job
{
    view        View;
    vita_post   Post;
    xbool       bRawGlow;       // glow sprites were drawn; the passes' own flag is read when the job runs
};

static void vita_RunPostJob( const void* pData )
{
    const vita_post_job& J = *(const vita_post_job*)pData;
    g_pVitaJobView = &J.View;
    vita_ApplyPostEffects( J.Post, J.bRawGlow || s_GlowFrame == vita_gxm_frame_number() );
    g_pVitaJobView = NULL;
}

void platform_EndPostEffects( void )
{
    if( s_Post.bGlow )                  // Xbox: its glow call runs the whole chain
    {
        vita_post_job J;
        J.View     = *eng_GetView();
        J.Post     = s_Post;
        J.bRawGlow = (s_RawGlowFrame == vita_gxm_frame_number());
        vita_queue_push( vita_RunPostJob, &J, sizeof(J) );
    }
    if( s_Post.bFade )
    {
        // One pixel past the edges: 2D vertices are shifted half a pixel (vita_draw.cpp Emit)
        draw_Rect( irect( -1, -1, (s32)g_PhysW + 1, (s32)g_PhysH + 1 ), s_Post.FadeColor, FALSE );
        static xbool s_bLogged;
        if( !s_bLogged )
        {
            s_bLogged = TRUE;
            vita_log( VB_INFO, "screen fade: first one drawn (alpha %d)", (int)s_Post.FadeColor.A );
        }
    }
    s_Post.bGlow = s_Post.bMip = s_Post.bFade = FALSE;
}
