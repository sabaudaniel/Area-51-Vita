//==============================================================================
//
//  vita_d3d.hpp -- the Direct3D 8 state the Xbox renderer sets, on GXM
//
//  R4 ports the Xbox pipeline (geom_mgr.inl, shader_mgr.inl) close to line for
//  line, so its material logic stays the Xbox's. That code drives the GPU
//  through Direct3D state: render states, texture stage states, the four
//  texture stages and the shader constant registers. This header gives it the
//  same names; the values only mean something here. Nothing reaches the GPU
//  until a draw (vita_d3d_DrawRigid), which turns the state into GXM calls.
//
//  Direct3D state with no GXM equivalent, and what the Vita does instead:
//    alpha test (GREATER 4)       a pixel-program variant that discards
//    D3DTSS_ALPHAKILL             a pixel-program variant that discards
//    D3DBLEND_CONSTANTALPHA       a pixel-program variant whose output alpha
//                                 is the constant, blended as source alpha
//  The variants are built on first use (vita_shader_mgr.hpp).
//
//==============================================================================
#ifndef VITA_D3D_HPP
#define VITA_D3D_HPP

#include "x_types.hpp"

class xbitmap;
class view;

// The view the pipeline and vita_d3d draw with: a recorded job's copy (vita_queue.hpp),
// else the engine's current one.
extern const view* g_pVitaJobView;
const view* eng_GetView( void );
inline const view* vita_RenderView( void ) { return g_pVitaJobView ? g_pVitaJobView : eng_GetView(); }

//------------------------------------------------------------------------------
//  Render states (D3DRS_*). The first group reaches GXM; the second is stored
//  so the ported code reads as the Xbox's, and has no effect on the Vita.
//------------------------------------------------------------------------------

enum
{
    D3DRS_ZENABLE,
    D3DRS_ZWRITEENABLE,
    D3DRS_ZFUNC,
    D3DRS_ALPHATESTENABLE,
    D3DRS_ALPHAFUNC,
    D3DRS_ALPHAREF,
    D3DRS_ALPHABLENDENABLE,
    D3DRS_SRCBLEND,
    D3DRS_DESTBLEND,
    D3DRS_BLENDOP,
    D3DRS_CULLMODE,
    D3DRS_COLORWRITEENABLE,
    D3DRS_BLENDCOLOR,

    D3DRS_OCCLUSIONCULLENABLE,          // NV2A occlusion culling
    D3DRS_MULTISAMPLERENDERTARGETMODE,  // no multisampling on the Vita's targets
    D3DRS_MULTISAMPLEMODE,
    D3DRS_MULTISAMPLEANTIALIAS,
    D3DRS_SPECULARENABLE,               // fixed function only
    D3DRS_BACKFILLMODE,                 // debug: back faces as points
    D3DRS_SHADEMODE,                    // always Gouraud
    D3DRS_STENCILENABLE,                // TODO(vita R6): shadows
    D3DRS_FOGENABLE,                    // TODO(vita R6): fog

    D3DRS_COUNT
};

// D3DCMP_*
enum { D3DCMP_NEVER = 1, D3DCMP_LESS, D3DCMP_EQUAL, D3DCMP_LESSEQUAL, D3DCMP_GREATER, D3DCMP_NOTEQUAL, D3DCMP_GREATEREQUAL, D3DCMP_ALWAYS };

// D3DBLEND_*
enum
{
    D3DBLEND_ZERO = 1, D3DBLEND_ONE, D3DBLEND_SRCCOLOR, D3DBLEND_INVSRCCOLOR, D3DBLEND_SRCALPHA, D3DBLEND_INVSRCALPHA,
    D3DBLEND_DESTALPHA, D3DBLEND_INVDESTALPHA, D3DBLEND_DESTCOLOR, D3DBLEND_INVDESTCOLOR, D3DBLEND_SRCALPHASAT,
    D3DBLEND_CONSTANTCOLOR, D3DBLEND_INVCONSTANTCOLOR, D3DBLEND_CONSTANTALPHA, D3DBLEND_INVCONSTANTALPHA
};

// D3DBLENDOP_*
enum { D3DBLENDOP_ADD = 1, D3DBLENDOP_SUBTRACT, D3DBLENDOP_REVSUBTRACT, D3DBLENDOP_MIN, D3DBLENDOP_MAX };

// D3DCULL_*: which screen winding is dropped
enum { D3DCULL_NONE = 1, D3DCULL_CW, D3DCULL_CCW };

// D3DCOLORWRITEENABLE_*
enum
{
    D3DCOLORWRITEENABLE_RED   = 1,
    D3DCOLORWRITEENABLE_GREEN = 2,
    D3DCOLORWRITEENABLE_BLUE  = 4,
    D3DCOLORWRITEENABLE_ALPHA = 8,
    D3DCOLORWRITEENABLE_ALL   = 15
};

// values of the states that have no Vita effect
enum { D3DMULTISAMPLEMODE_1X = 0, D3DFILL_POINT = 1, D3DSHADE_GOURAUD = 2 };

#define D3DCOLOR_RGBA( r, g, b, a ) ((u32)((((a) & 0xFF) << 24) | (((r) & 0xFF) << 16) | (((g) & 0xFF) << 8) | ((b) & 0xFF)))

//------------------------------------------------------------------------------
//  Texture stage states (D3DTSS_*)
//------------------------------------------------------------------------------

enum
{
    D3DTSS_ALPHAKILL,
    D3DTSS_MINFILTER,
    D3DTSS_MAGFILTER,
    D3DTSS_MIPFILTER,
    D3DTSS_ADDRESSU,
    D3DTSS_ADDRESSV,
    D3DTSS_ADDRESSW,
    D3DTSS_MIPMAPLODBIAS,       // f32 bits; applied only with D3DTSS_VITA_LODBIAS (the Xbox default -1.5 is not)
    D3DTSS_TEXCOORDINDEX,       // no effect: the Xbox programs always pass through
    D3DTSS_VITA_LODBIAS,        // Vita only: nonzero = apply MIPMAPLODBIAS on this stage (R6b detail map)

    D3DTSS_COUNT
};

enum { D3DTALPHAKILL_DISABLE = 0, D3DTALPHAKILL_ENABLE = 1 };
enum { D3DTEXF_NONE = 0, D3DTEXF_POINT, D3DTEXF_LINEAR, D3DTEXF_ANISOTROPIC };
enum { D3DTADDRESS_WRAP = 1, D3DTADDRESS_MIRROR, D3DTADDRESS_CLAMP };
enum { D3DTSS_TCI_PASSTHRU = 0 };

//------------------------------------------------------------------------------
//  The state objects, with the Xbox renderer's names
//------------------------------------------------------------------------------

struct vita_render_state
{
    void    Set     ( u32 State, u32 Value )    { m_V[State] = Value; }
    u32     Get     ( u32 State ) const         { return m_V[State]; }
    void    Push    ( void );                   // save all states (4 deep)
    void    Pop     ( void );

    u32     m_V[D3DRS_COUNT];
    u32     m_Stack[4][D3DRS_COUNT];
    s32     m_Depth;
};

struct vita_texture_stage_state
{
    void    Set     ( s32 Stage, u32 State, u32 Value )     { m_V[Stage][State] = Value; }
    u32     Get     ( s32 Stage, u32 State ) const          { return m_V[Stage][State]; }

    u32     m_V[4][D3DTSS_COUNT];
};

// The texture on each stage, as a VRAM ID (vita_vram.hpp); 0 = none.
struct vita_texture_stages
{
    void    Set     ( s32 Stage, s32 VRAMID )   { m_ID[Stage] = VRAMID; }
    void    Clear   ( s32 Stage )               { m_ID[Stage] = 0; }

    s32     m_ID[4];
};

// The shader constant registers. Vertex: c-96..c95 (the Xbox's 192-constant
// mode); pixel: c0..c15, and c16..c21 for point lights per pixel (not on the
// Xbox; vita_xsh_cg.hpp). Values stay until overwritten, as on the NV2A.
struct vita_d3d_device
{
    void    SetVertexShaderConstant ( s32 Register, const void* pData, s32 Count );
    void    SetPixelShaderConstant  ( s32 Register, const void* pData, s32 Count );
};

extern vita_render_state        g_RenderState;
extern vita_texture_stage_state g_TextureStageState;
extern vita_texture_stages      g_Texture;
extern vita_d3d_device*         g_pd3dDevice;
extern xbool                    g_bVitaKeepDestAlpha;   // R8d: an opaque draw leaves the glow mask as it is

// Xbox vram_GetSurface: the texture of a bitmap, here its VRAM ID.
s32 vram_GetSurface( const xbitmap& Bitmap );

//------------------------------------------------------------------------------
//  Geometry and drawing
//------------------------------------------------------------------------------

// A rigid display list's GPU copy (made at load, vita_Render.cpp): vertices in
// the stream-0 layout the vertex programs are built for, and the triangle-list
// indices. Lives in CDRAM, which the CPU writes uncached.
struct vita_rigid_vert
{
    f32     Pos[3];         // v0  FLOAT3
    s8      Normal[4];      // v1  S8N x4 (the Xbox's 11:11:10 NORMPACKED3, w = 1)
    f32     UV[2];          // v2  FLOAT2
};

// R5: a skinned vertex, as shader_mgr.inl's skin declaration reads it.
// Bones are palette slots: slot n's matrix is vertex constants c[4n..4n+3].
struct vita_skin_vert
{
    f32     Pos[3];         // v0  FLOAT3
    s8      Normal[4];      // v1  S8N x4
    f32     UVW[4];         // v2  FLOAT4: u, v, weight 0, weight 1
    f32     Bones[2];       // v3  FLOAT2: palette slots
};

struct vita_gpu_dlist
{
    vita_rigid_vert*    pVert;          // vita_skin_vert* when bSkin
    void*               hVert;
    u16*                pIndex;
    void*               hIndex;
    s32                 nVerts;
    s32                 nIndices;
    s32                 bSkin;
};

// R5: a skinned display list's commands, in the Xbox's order: upload a bone
// matrix to a palette slot, or draw a range of the triangle-list indices.
struct vita_skin_cmd
{
    enum { NOTHING, UPLOAD, DRAW };
    u16     Type;
    u16     Bone;               // UPLOAD: bone ID (index into the instance's bones)
    u32     Slot;               // UPLOAD: palette slot (constants c[4*Slot])
    u32     First, Count;       // DRAW: range of the triangle-list indices
};

struct vita_gpu_skin
{
    vita_gpu_dlist      DList;          // bSkin = 1
    s32                 nCmds;
    vita_skin_cmd*      pCmd;
};

// The shader flag masks the next draws use (shader_mgr::Link).
void vita_d3d_SetShaders( u32 VSMask, u64 PSMask );
// After SetShaders, for a vertex mask with oD0_PointLight: light the next draws per pixel
// (c16..c21) once those programs are ready, per vertex (c84..c89) until then.
// nLights: how many (1..3) the piece has.
void vita_d3d_SetPointLit( s32 nLights );
// A repeated piece: the same setup, maybe another number of lights.
void vita_d3d_SetPointCount( s32 nLights );

// Draw a rigid display list with the current state. pColours: the
// instance's baked vertex colours (D3DCOLOR, one per vertex) for stream 1, or
// NULL (stream 1 then reads (0,0,0,0), as an unset stream would supply
// nothing the shaders that do not light from it use).
// bRepeat: only the vertex constants changed since the last draw (the caller knows).
void vita_d3d_DrawRigid( const vita_gpu_dlist& DList, const u32* pColours, xbool bRepeat = FALSE );

void vita_d3d_SetTiming( xbool bOn );       // time the next draws (vita_d3d_SubmitUS)
#if !defined(X_RETAIL)
u32  vita_d3d_StateHash( void );            // everything a draw reads
#endif

// R5: draw Count indices of a skinned display list from FirstIndex, with the
// vertex constants (bone palette included) as they are now.
void vita_d3d_DrawSkin( const vita_gpu_dlist& DList, s32 FirstIndex, s32 Count );

// From the end of each 3D pass (it can end more than once a frame): log
// draw counts and costs per frame
// every 5 seconds.
void vita_d3d_EndFrame( void );

// Draws use this area of the open surface, in its pixels, not the view's
// viewport (R8c: the shadow targets); W = 0 goes back to the view's.
u32  vita_d3d_SubmitUS( void );     // running CPU time inside draws (reset by the 5 s log)
void vita_d3d_SetTargetRect( s32 X, s32 Y, s32 W, s32 H );

// TRUE (default): a draw sends only the GXM state that changed since the last one.
// FALSE: everything on every draw, as before (config.ini DrawState, vita_pipeline.inl).
void vita_d3d_SetStateCache( xbool bOn );

// Seam pick (dev builds): "PickX = 0" and "PickY = 0" in config.ini (any
// values >= 0) turn it on. Every 2 s one frame gets a CPU depth map of the
// whole screen; its thin bright lines are classified as gaps between meshes
// or thin bright surfaces and tallied by the meshes around them (see
// vita_d3d.cpp). PickActive is TRUE only during that frame, so callers build
// tags (vita_d3d_SetPickTag) only then.
xbool vita_d3d_PickActive( void );
void  vita_d3d_SetPickTag( const char* pMesh, const char* pTexture, s32 MaterialType, s32 Pass );

#endif
