//==============================================================================
//  vita_private.hpp -- Vita engine internals the game code reaches into.
//
//  The Xbox build includes Entropy/Xbox/xbox_private.hpp from Entropy.hpp; the
//  game's Xbox render path (kept on the Vita, see vita/branch_decisions.txt)
//  uses a few of its types. This header gives the Vita the same interfaces.
//==============================================================================
#ifndef VITA_PRIVATE_HPP
#define VITA_PRIVATE_HPP

#ifndef TARGET_VITA
#error This is not for this target platform. Check dependancy rules.
#endif

#include "x_types.hpp"
#include "x_debug.hpp"
#include "x_math.hpp"
#include "x_color.hpp"

//------------------------------------------------------------------------------
//  heap::basic -- pool statistics (the debug screens read GetFree/GetSize).
//------------------------------------------------------------------------------
namespace heap
{
    struct basic
    {
        basic( void ) : m_Size( 0 ), m_Used( 0 ) {}
        u32 GetFree( void ) const { return m_Size > m_Used ? m_Size - m_Used : 0; }
        u32 GetSize( void ) const { return m_Size; }

        u32 m_Size;
        u32 m_Used;
    };
}

//------------------------------------------------------------------------------
//  vert_factory -- vertex data the GPU reads (Xbox: Entropy/Xbox/VertexMgr).
//  Create() allocates nBytes and copies pRaw in (when given); delete a handle
//  to free it. TODO(vita R4): allocate from a GPU-mapped heap (sceGxmMapMemory);
//  until then the data lives in the engine heap.
//------------------------------------------------------------------------------
struct vert_factory
{
    struct buffer
    {
        buffer ( void ) : m_Len( 0 ), m_Ptr( NULL ) {}
       ~buffer ( void );

        u32 m_Len;
        u8* m_Ptr;
    };
    typedef buffer* handle;

    handle  Create          ( const char* pResourceName, u32 nBytes, void* pRaw );
    void    Init            ( void );
    void    Kill            ( void );

    const heap::basic& GetGeneralPool( void ) const { return m_Allocator; }

    static heap::basic m_Allocator;
};

extern vert_factory g_VertFactory;

//------------------------------------------------------------------------------
//  Screen geometry (Xbox: xbox_private.hpp). The game lays its UI out in the
//  Xbox 640x480 space; the Vita engine sets these and scales to 960x544.
//------------------------------------------------------------------------------
extern u32 g_PhysW, g_PhysH, g_PhysFPS;             // display size the UI lays out for, frame rate
extern u32 g_LEdge, g_TEdge, g_REdge, g_BEdge;       // safe-area edges
extern xbool g_b480P;                               // Xbox widescreen (16:9) mode: TRUE on the Vita (960x544)

//------------------------------------------------------------------------------
//  Immediate 2D sprite (PS2: ps2_misc.hpp). The Vita uses the PS2 button-prompt
//  code in ui_font.cpp, which draws with it. TODO(vita R2): implement in the draw layer.
//------------------------------------------------------------------------------
// R8a: raw-data mode rules for the next draw_Begin only (vita_draw.cpp).
void    vita_draw_SetNextRawState( xbool bMul2x );

// Cloth (Cloth.cpp), for the next draw_Begin only (textured triangles): texture * vertex colour,
// the vertex alpha is the amount of fog (colour pFogRGB, 3 floats), alpha 0 is written (glow
// mask), and pixels where Kill's alpha is 64 of 255 or less are left out (the
// alpha test of the Xbox's first cloth pass; its second leaves out 0 only: holes of a pixel). FALSE: Kill
// is not registered; do not draw. The program compiles in the background at the first use.
xbool   vita_draw_SetNextCloth( const xbitmap& Kill, const f32* pFogRGB );

// Scissor in the game's 640x480 pixels, inside the viewport (Xbox: SetScissors), until
// Clear (Xbox: SetViewport( NULL )) or the end of the frame. An empty one draws nothing.
void    vita_draw_SetScissor  ( s32 L, s32 T, s32 R, s32 B );
void    vita_draw_ClearScissor( void );

// R8a: direct writes into the open draw batch (vita_draw.cpp), for raw-mode
// sprites and decals: the same vertices draw_Color / draw_UV / draw_Vertex make,
// without a call per vertex. Between draw_Begin and draw_End only.
struct vita_draw_vert
{
    f32 X, Y, Z, W;     // clip space: (x, y, z, 1) * M (row vector)
    u8  R, G, B, A;     // halved RGB when bSat, as draw_Color
    f32 U, V;           // times UScale / VScale
};
struct vita_draw_span
{
    vita_draw_vert* pVerts;
    const f32*      pM;             // local to clip, 16 floats
    f32             UScale, VScale;
    xbool           bSat;
};
// Up to nWant vertices (a multiple of Multiple) in the open batch; 0 when none.
s32     vita_draw_Reserve  ( s32 nWant, s32 Multiple, vita_draw_span& Span );
// Gives back the last n vertices of the last Reserve (ones left unwritten).
void    vita_draw_Unreserve( s32 n );

// RawJobs (config.ini; 1 = default, 0 = as before, 2 = A/B per timing report): decal and
// sprite vertices are built by the render thread (vita_queue.hpp), and the per-NPC dev
// timers and the off-screen count run in some frames only.
xbool   vita_RawJobsOn( void );

// Between draw_Begin and draw_End, instead of Reserve: the batch's state and room in the
// vertex ring, for a job that writes the vertices and then calls RunDeferred. nIndices 0:
// quads (4 vertices each). FALSE: no room, or too many quads; build the batch at once.
struct vita_draw_deferred
{
    vita_draw_vert* pVerts;
    u16*            pIndex;
    f32             M[16];          // local to clip
    f32             UScale, VScale;
    xbool           bSat;
    u32             State[32];      // vita_draw.cpp's flush_job
};
xbool   vita_draw_Defer      ( s32 nVerts, s32 nIndices, vita_draw_deferred& D );
void    vita_draw_RunDeferred( const vita_draw_deferred& D, u32 nIndices );     // in the job only
// Into the open half size layer (vita_gxm_lowres_begin): normal and added sprites. In the job only.
xbool   vita_draw_LowReady   ( void );          // its programs are there
void    vita_draw_RunLow     ( const vita_draw_deferred& D, u32 nIndices );

void    draw_SpriteImmediate( const vector2& Position,  // 2D left-top, pixels
                              const vector2& WH,        // 2D width and height, pixels
                              const vector2& UV0,       // upper-left UV  [0.0 - 1.0]
                              const vector2& UV1,       // lower-right UV [0.0 - 1.0]
                              const xcolor & Color );

//------------------------------------------------------------------------------
//  Xbox dashboard launch -- stand-in. The Xbox storage dialogs (kept on the Vita)
//  offer "go to the dashboard to free space", which reboots into the Xbox
//  dashboard. The Vita has none: the call logs and returns, the popup closes
//  and the player stays in the menu. TODO(vita): popup text without that choice.
//------------------------------------------------------------------------------
typedef u32 DWORD;
struct LD_LAUNCH_DASHBOARD { DWORD dwReason, dwContext, dwParameter1, dwParameter2; };
typedef void* PLAUNCH_DATA;
#define XLD_LAUNCH_DASHBOARD_MEMORY 2
inline DWORD XLaunchNewImage( const char* pImagePath, PLAUNCH_DATA pData )
{
    (void)pImagePath;
    x_DebugMsg( "dashboard launch requested (free %u blocks): no dashboard on the Vita, ignored\n",
                (unsigned)((LD_LAUNCH_DASHBOARD*)pData)->dwParameter2 );
    return 0;
}

#endif // VITA_PRIVATE_HPP
