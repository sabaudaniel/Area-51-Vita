// vita_gxm.cpp -- see vita_gxm.hpp.
#include "vita_gxm.hpp"
#include "vita_log.hpp"
#include "vita_sys.hpp"
#include "vita_shader.hpp"
#include "vita_queue.hpp"
#include <stdlib.h>
#include <stdio.h>

#include <psp2/display.h>
#include <psp2/gxm.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/io/fcntl.h>
#include <string.h>

#define ALIGN(x, a) (((x) + ((a) - 1)) & ~((a) - 1))
// CDRAM blocks must be allocated in 256 KiB units.
#define CDRAM_ALIGN (256 * 1024)

struct display_data { void* address; int released; };    // released: the buffer this one replaces

static SceUID            s_fb_uid[VITA_DISPLAY_BUFS];
static void*             s_fb[VITA_DISPLAY_BUFS];
static SceGxmSyncObject* s_fb_sync[VITA_DISPLAY_BUFS];
static int               s_back;        // index the CPU/GPU draws into next
static int               s_front;       // index currently queued for display
static volatile int      s_vblanks = 2;     // screen refreshes per frame; vita_gxm_set_fps_cap changes it while the game runs
static volatile SceInt64 s_buf_free_us[VITA_DISPLAY_BUFS];      // when each buffer last left the screen (GPU times)

// Runs on GXM's display thread once the GPU has finished the buffer: flip to
// it, then wait out the vblanks for the cap. Waiting here (not in the game
// loop) keeps the main thread free to build the next frame meanwhile.
static void display_callback( const void* data )
{
    const display_data* d = (const display_data*)data;
    SceDisplayFrameBuf fb;
    memset( &fb, 0, sizeof(fb) );
    fb.size        = sizeof(fb);
    fb.base        = d->address;
    fb.pitch       = VITA_SCREEN_W;
    fb.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
    fb.width       = VITA_SCREEN_W;
    fb.height      = VITA_SCREEN_H;
    sceDisplaySetFrameBuf( &fb, SCE_DISPLAY_SETBUF_NEXTFRAME );
    sceDisplayWaitVblankStartMulti( s_vblanks );
    s_buf_free_us[d->released] = sceKernelGetProcessTimeWide();     // the GPU may draw into it from here on
}

void vita_gxm_set_fps_cap( int fps_cap )
{
    s_vblanks = (fps_cap == 60) ? 1 : 2;
}

bool vita_gxm_init( int fps_cap, vita_gxm_info& out )
{
    if( fps_cap != 30 && fps_cap != 60 )
    {
        vita_log( VB_INFO, "GXM: refusing fps cap %d: only a locked 30 or 60 is supported", fps_cap );
        return false;
    }
    vita_gxm_set_fps_cap( fps_cap );
    out.vblanks = s_vblanks;

    // The parameter buffer (16 MiB default) comes out of CDRAM. It holds the
    // binned geometry for a frame; if it fills, the GPU has to flush tiles
    // mid-frame. Left at the default until we measure the game's real use.
    SceGxmInitializeParams params;
    memset( &params, 0, sizeof(params) );
    params.flags                        = 0;
    params.displayQueueMaxPendingCount  = VITA_DISPLAY_BUFS - 1;
    params.displayQueueCallback         = display_callback;
    params.displayQueueCallbackDataSize = sizeof(display_data);
    params.parameterBufferSize          = SCE_GXM_DEFAULT_PARAMETER_BUFFER_SIZE;
    int ret = sceGxmInitialize( &params );
    if( ret < 0 )
    {
        vita_log( VB_VMEM, "sceGxmInitialize failed (0x%08X): parameter buffer (%d MiB of CDRAM) could not be "
                  "allocated", ret, SCE_GXM_DEFAULT_PARAMETER_BUFFER_SIZE >> 20 );
        return false;
    }

    // Display buffers live in CDRAM: the display controller and GPU read them
    // at full speed there, and the CPU only writes them during the skeleton.
    const int fb_bytes = ALIGN( VITA_SCREEN_W * VITA_SCREEN_H * 4, CDRAM_ALIGN );
    size_t cdram_before = vita_free_cdram();
    for( int i = 0; i < VITA_DISPLAY_BUFS; i++ )
    {
        s_fb_uid[i] = sceKernelAllocMemBlock( "display", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, fb_bytes, NULL );
        if( s_fb_uid[i] < 0 )
        {
            vita_log( VB_VMEM, "display buffer %d: sceKernelAllocMemBlock(%d KiB CDRAM) failed (0x%08X): "
                      "VMEM exhaustion, %u KiB CDRAM free", i, fb_bytes >> 10, s_fb_uid[i],
                      (unsigned)(vita_free_cdram() >> 10) );
            return false;
        }
        sceKernelGetMemBlockBase( s_fb_uid[i], &s_fb[i] );
        sceGxmMapMemory( s_fb[i], fb_bytes, (SceGxmMemoryAttribFlags)(SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE) );
        memset( s_fb[i], 0, fb_bytes );
        sceGxmSyncObjectCreate( &s_fb_sync[i] );
    }
    out.cdram_bytes = fb_bytes * VITA_DISPLAY_BUFS;
    s_front = 0;
    s_back  = 1;

    vita_log( VB_INFO, "GXM up: %d x %dx%d display buffers, %.1f MiB CDRAM (free %u -> %u MiB), "
              "parameter buffer %d MiB, locked %d FPS cap (%d vblank%s/frame)",
              VITA_DISPLAY_BUFS, VITA_SCREEN_W, VITA_SCREEN_H, out.cdram_bytes / 1048576.0,
              (unsigned)(cdram_before >> 20), (unsigned)(vita_free_cdram() >> 20),
              SCE_GXM_DEFAULT_PARAMETER_BUFFER_SIZE >> 20, fps_cap, s_vblanks, s_vblanks > 1 ? "s" : "" );
    return true;
}

uint32_t* vita_gxm_back_buffer( void )
{
    return (uint32_t*)s_fb[s_back];
}

void vita_gxm_present( void )
{
    display_data d = { s_fb[s_back], s_front };
    sceGxmDisplayQueueAddEntry( s_fb_sync[s_front], s_fb_sync[s_back], &d );
    s_front = s_back;
    s_back  = (s_back + 1) % VITA_DISPLAY_BUFS;
}

//==============================================================================
//  GPU path (renderer stage R1)
//==============================================================================

static SceGxmContext*               s_ctx;
static SceGxmRenderTarget*          s_rt;
static void end_split_scene( const struct vita_gxm_target* next );   // GPU times per scene (below)
static SceGxmShaderPatcher*         s_patcher;
static SceGxmColorSurface           s_color[VITA_DISPLAY_BUFS];
static SceGxmDepthStencilSurface    s_depth;
static SceGxmMultisampleMode        s_msaa = SCE_GXM_MULTISAMPLE_NONE;

void vita_gxm_set_msaa( int samples )
{
    s_msaa = (samples >= 4) ? SCE_GXM_MULTISAMPLE_4X : (samples == 2) ? SCE_GXM_MULTISAMPLE_2X : SCE_GXM_MULTISAMPLE_NONE;
}
SceGxmMultisampleMode vita_gxm_msaa( void ) { return s_msaa; }
static SceGxmVertexProgram*         s_clear_vp;
static SceGxmFragmentProgram*       s_clear_fp;
static SceGxmShaderPatcherId        s_clear_fid;        // for vita_gxm_lowres_init
static const SceGxmProgram*         s_clear_vprog;
static void*                        s_depth_mem;        // the one s_depth uses now
static void*                        s_depth_mems[2];    // main memory, video memory (DepthVram)
static int                          s_depth_vram;
void vita_gxm_set_depth_vram( int mode ) { s_depth_vram = mode; }
static const SceGxmProgramParameter* s_clear_color;
static float*                       s_clear_verts;
static uint16_t*                    s_clear_index;
static int                          s_lpddr_bytes;
static bool                         s_scene_error_logged;

// Render-to-texture (R7): blit program (4 averaged taps; zero offsets = a copy),
// an alpha-only fill, and the scene state when a frame is split into scenes.
static SceGxmVertexProgram*          s_blit_vp;
static SceGxmFragmentProgram*        s_blit_fp;
static SceGxmFragmentProgram*        s_alpha_fp;
static const SceGxmProgramParameter* s_blit_dst;
static const SceGxmProgramParameter* s_blit_src;
static const SceGxmProgramParameter* s_blit_off;
static unsigned                      s_blit_tex_unit;
static uint32_t                      s_frame = 1;    // frame being built (see vita_gxm_frame_number)
static SceGxmVertexProgram*          s_scope_vp;     // R7c sniper scope: mask + blurred frame
static SceGxmFragmentProgram*        s_scope_fp;
static SceGxmFragmentProgram*        s_post_fp[VITA_POST_BLENDS];   // R8d: the scope program with a blend each
static SceGxmFragmentProgram*        s_blend_fp;     // R8d: the blit program, alpha blended
static SceGxmFragmentProgram*        s_bright_fp;    // R8d: the clear program, blended 2 * colour * frame
static SceGxmFragmentProgram*        s_floor_fp;     // the clear program, blended frame - colour
static const SceGxmProgramParameter* s_scope_dst;
static const SceGxmProgramParameter* s_scope_uv0;
static const SceGxmProgramParameter* s_scope_uv1;
static const SceGxmProgramParameter* s_scope_par;
static unsigned                      s_scope_mask_unit, s_scope_blur_unit;
static float*                        s_blit_verts;
static const SceGxmProgram*          s_scope_vprog;  // the scope vertex program, for linking (fast_ready)
static uint16_t*                     s_blit_index;

struct vita_gxm_target
{
    SceGxmRenderTarget*         rt;
    SceGxmColorSurface          color;
    SceGxmDepthStencilSurface   depth;
    bool                        has_depth;
    int                         w, h;
    const char*                 what;           // a literal: named in the GPU time log
};
static vita_gxm_target* s_cur_target;           // the open scene draws into it; NULL = display buffer
static bool             s_display_open;         // a display-buffer scene is open
// Late screen: a frame's first display scene opens at the first draw into it, not at the
// frame's start. The shadows are drawn first, so that scene held only the clear, and the
// GPU wrote the whole picture and its depth to memory for nothing.
static bool             s_display_pending;      // the frame's first display scene is still to open
static uint32_t         s_pending_clear;
static int              s_late_mode = 1;        // config.ini LateScreen: 1 on, 0 off, 2 A/B per timing report
static bool             s_late = true;
static bool             s_display_stores;       // this frame's display scenes store depth/stencil
static uint32_t         s_keep_depth_frame;     // last frame that asked to keep depth across a split
static uint32_t         s_keep_depth_only;      // the one frame that keeps it (vita_gxm_keep_depth_next)
static uint32_t         s_extra_scenes;         // scenes beyond one per frame, since the last report
static int              s_surface_w = VITA_SCREEN_W, s_surface_h = VITA_SCREEN_H;

static const char s_blit_v_src[] =
    "void main( float2 aCorner, uniform float4 uDst, uniform float4 uSrc,\n"
    "           out float4 oPos : POSITION, out float2 vTex : TEXCOORD0 )\n"
    "{\n"
    "    oPos = float4( lerp( uDst.xy, uDst.zw, aCorner ), 1.0f, 1.0f );\n"
    "    vTex = lerp( uSrc.xy, uSrc.zw, aCorner );\n"
    "}\n";
static const char s_scope_v_src[] =
    "void main( float2 aCorner, uniform float4 uDst, uniform float4 uUV0, uniform float4 uUV1,\n"
    "           out float4 oPos : POSITION, out float2 vT0 : TEXCOORD0, out float2 vT1 : TEXCOORD1 )\n"
    "{\n"
    "    oPos = float4( lerp( uDst.xy, uDst.zw, aCorner ), 1.0f, 1.0f );\n"
    "    vT0  = lerp( uUV0.xy, uUV0.zw, aCorner );\n"
    "    vT1  = lerp( uUV1.xy, uUV1.zw, aCorner );\n"
    "}\n";
// uPar.x: 1 = discard where the mask's alpha is 0 (Xbox D3DTALPHAKILL); uPar.y: colour scale.
static const char s_scope_f_src[] =
    "float4 main( float2 vT0 : TEXCOORD0, float2 vT1 : TEXCOORD1, uniform sampler2D uMask,\n"
    "             uniform sampler2D uBlur, uniform float4 uPar ) : COLOR\n"
    "{\n"
    "    if( uPar.x > 0.5f && tex2D( uMask, vT0 ).a < 0.002f )\n"
    "        discard;\n"
    "    return float4( tex2D( uBlur, vT1 ).rgb * uPar.y, 1.0f );\n"
    "}\n";
static const char s_blit_f_src[] =
    "float4 main( float2 vTex : TEXCOORD0, uniform sampler2D uTex, uniform float4 uOff ) : COLOR\n"
    "{\n"
    "    return 0.25f * ( tex2D( uTex, vTex + uOff.xy ) + tex2D( uTex, vTex - uOff.xy ) +\n"
    "                     tex2D( uTex, vTex + uOff.zw ) + tex2D( uTex, vTex - uOff.zw ) );\n"
    "}\n";

// Clear: one triangle that covers the screen, in the colour from the uniform.
static const char s_clear_v_src[] =
    "float4 main( float2 aPosition ) : POSITION\n"
    "{\n"
    "    return float4( aPosition, 1.0f, 1.0f );\n"
    "}\n";
static const char s_clear_f_src[] =
    "float4 main( uniform float4 uClearColor ) : COLOR\n"
    "{\n"
    "    return uClearColor;\n"
    "}\n";

enum gpu_map { MAP_GXM, MAP_VERTEX_USSE, MAP_FRAGMENT_USSE };

// Allocate a memblock and map it for the GPU. LPDDR blocks are 4 KiB units,
// CDRAM 256 KiB.
static void* gpu_alloc( SceKernelMemBlockType type, unsigned size, gpu_map map, const char* what, unsigned* usse_offset = NULL )
{
    bool cdram = (type == SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW);
    size = ALIGN( size, cdram ? CDRAM_ALIGN : 4096 );
    SceUID uid = sceKernelAllocMemBlock( what, type, size, NULL );
    if( uid < 0 )
    {
        if( cdram )
            vita_log( VB_VMEM, "GXM: %s: %u KiB CDRAM not allocated (0x%08X), %u KiB free", what, size >> 10,
                      (unsigned)uid, (unsigned)(vita_free_cdram() >> 10) );
        else
            vita_log( VB_RAM, "GXM: %s: %u KiB uncached main memory not allocated (0x%08X)", what, size >> 10, (unsigned)uid );
        return NULL;
    }
    void* base = NULL;
    sceKernelGetMemBlockBase( uid, &base );
    int ret;
    if( map == MAP_VERTEX_USSE )        ret = sceGxmMapVertexUsseMemory( base, size, usse_offset );
    else if( map == MAP_FRAGMENT_USSE ) ret = sceGxmMapFragmentUsseMemory( base, size, usse_offset );
    else                                ret = sceGxmMapMemory( base, size, (SceGxmMemoryAttribFlags)(SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE) );
    if( ret < 0 )
    {
        vita_log( VB_INFO, "GXM: %s: mapping %u KiB for the GPU failed (0x%08X)", what, size >> 10, (unsigned)ret );
        sceKernelFreeMemBlock( uid );
        return NULL;
    }
    if( !cdram )
        s_lpddr_bytes += size;
    return base;
}

void* vita_gxm_alloc_lpddr( unsigned size, const char* what )
{
    return gpu_alloc( SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, size, MAP_GXM, what );
}

void* vita_gxm_alloc_cdram( unsigned size, const char* what )
{
    return gpu_alloc( SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, size, MAP_GXM, what );
}

static void* patcher_host_alloc( void*, SceSize size ) { return malloc( size ); }
static void  patcher_host_free ( void*, void* mem )    { free( mem ); }

#define CHECK( call, what ) do { int r_ = (call); if( r_ < 0 ) { \
    vita_log( VB_INFO, "GXM: %s failed (0x%08X)", what, (unsigned)r_ ); return false; } } while( 0 )

bool vita_gxm_init_gpu( vita_gxm_gpu_info& out )
{
    s_lpddr_bytes = 0;

    // Context: the command ring buffers live in uncached main memory, as in
    // the SDK's own setup; the fragment USSE ring is mapped for shader code.
    SceGxmContextParams cp;
    memset( &cp, 0, sizeof(cp) );
    cp.hostMem                       = malloc( SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE );
    cp.hostMemSize                   = SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE;
    cp.vdmRingBufferMem              = vita_gxm_alloc_lpddr( SCE_GXM_DEFAULT_VDM_RING_BUFFER_SIZE, "gxm_vdm_ring" );
    cp.vdmRingBufferMemSize          = SCE_GXM_DEFAULT_VDM_RING_BUFFER_SIZE;
    cp.vertexRingBufferMem           = vita_gxm_alloc_lpddr( SCE_GXM_DEFAULT_VERTEX_RING_BUFFER_SIZE, "gxm_vertex_ring" );
    cp.vertexRingBufferMemSize       = SCE_GXM_DEFAULT_VERTEX_RING_BUFFER_SIZE;
    cp.fragmentRingBufferMem         = vita_gxm_alloc_lpddr( SCE_GXM_DEFAULT_FRAGMENT_RING_BUFFER_SIZE, "gxm_fragment_ring" );
    cp.fragmentRingBufferMemSize     = SCE_GXM_DEFAULT_FRAGMENT_RING_BUFFER_SIZE;
    cp.fragmentUsseRingBufferMem     = gpu_alloc( SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, SCE_GXM_DEFAULT_FRAGMENT_USSE_RING_BUFFER_SIZE,
                                                  MAP_FRAGMENT_USSE, "gxm_fragment_usse_ring", &cp.fragmentUsseRingBufferOffset );
    cp.fragmentUsseRingBufferMemSize = SCE_GXM_DEFAULT_FRAGMENT_USSE_RING_BUFFER_SIZE;
    if( !cp.hostMem || !cp.vdmRingBufferMem || !cp.vertexRingBufferMem || !cp.fragmentRingBufferMem || !cp.fragmentUsseRingBufferMem )
        return false;
    CHECK( sceGxmCreateContext( &cp, &s_ctx ), "sceGxmCreateContext" );

    // One render target for the whole screen, one scene per frame.
    SceGxmRenderTargetParams rp;
    memset( &rp, 0, sizeof(rp) );
    rp.width           = VITA_SCREEN_W;
    rp.height          = VITA_SCREEN_H;
    rp.scenesPerFrame  = 6;             // splits: PIP (R7), shadows (R8c), distortion (R8b), scope, low resolution sprites
    rp.multisampleMode = s_msaa;
    rp.driverMemBlock  = -1;            // let GXM allocate its own
    CHECK( sceGxmCreateRenderTarget( &rp, &s_rt ), "sceGxmCreateRenderTarget" );

    for( int i = 0; i < VITA_DISPLAY_BUFS; i++ )
        CHECK( sceGxmColorSurfaceInit( &s_color[i], SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR,
                                       s_msaa == SCE_GXM_MULTISAMPLE_NONE ? SCE_GXM_COLOR_SURFACE_SCALE_NONE
                                                                          : SCE_GXM_COLOR_SURFACE_SCALE_MSAA_DOWNSCALE,
                                       SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT,
                                       VITA_SCREEN_W, VITA_SCREEN_H, VITA_SCREEN_W, s_fb[i] ), "sceGxmColorSurfaceInit" );

    // Depth/stencil: D24S8, tiled, sized in whole 32x32 tiles. It is never
    // loaded from memory, so each scene starts at the background depth (1.0).
    // With MSAA it holds every sample: 2 or 4 per pixel, and with 4 the row
    // stride counts 2 samples per pixel (vitaGL gxm.c, init_depth_stencil_buffer).
    const unsigned dw = ALIGN( VITA_SCREEN_W, SCE_GXM_TILE_SIZEX );
    // The low resolution sprite layer loads this buffer with 2 x 2 samples per pixel and in whole tiles of
    // its own: 288 rows of pixels, 576 of samples. Without the extra rows the GPU reads past the end and crashes.
    unsigned dh = ALIGN( VITA_SCREEN_H, SCE_GXM_TILE_SIZEY );
    const unsigned low_dh = 2 * ALIGN( VITA_LOWRES_H, SCE_GXM_TILE_SIZEY );
    if( s_msaa == SCE_GXM_MULTISAMPLE_NONE && dh < low_dh )
        dh = low_dh;
    const unsigned samples = (s_msaa == SCE_GXM_MULTISAMPLE_4X) ? 4 : (s_msaa == SCE_GXM_MULTISAMPLE_2X) ? 2 : 1;
    // A frame that is split stores and loads the depth: in video memory (DepthVram) a frame with
    // the low resolution sprite layer takes about 1.4 ms less (dr_cray, 2026-12-25); others take the same.
    if( s_depth_vram )
        s_depth_mems[1] = vita_gxm_alloc_cdram( 4 * dw * dh * samples, "gxm_depth_vram" );
    if( s_depth_vram != 1 || !s_depth_mems[1] )
        s_depth_mems[0] = vita_gxm_alloc_lpddr( 4 * dw * dh * samples, "gxm_depth" );
    void* depth = s_depth_mems[0] ? s_depth_mems[0] : s_depth_mems[1];
    if( !depth )
        return false;
    s_depth_mem = depth;
    CHECK( sceGxmDepthStencilSurfaceInit( &s_depth, SCE_GXM_DEPTH_STENCIL_FORMAT_S8D24, SCE_GXM_DEPTH_STENCIL_SURFACE_TILED,
                                          s_msaa == SCE_GXM_MULTISAMPLE_4X ? dw * 2 : dw, depth, NULL ),
           "sceGxmDepthStencilSurfaceInit" );
    vita_log( VB_INFO, "GXM: DepthVram = %d: depth buffer in %s memory", s_depth_vram,
              s_depth_mems[0] && s_depth_mems[1] ? "main and video (32 frames each)" : s_depth_mems[1] ? "video" : "main" );
    vita_log( VB_INFO, "GXM: %u sample%s per pixel%s, depth buffer %u KiB", samples, samples > 1 ? "s" : "",
              samples > 1 ? " (MSAA, resolved per tile)" : "", (4 * dw * dh * samples) >> 10 );

    // Shader patcher: links registered programs to vertex formats and blend
    // states, and holds the patched USSE code.
    const unsigned patcher_bytes = 64 * 1024, usse_bytes = 64 * 1024;
    SceGxmShaderPatcherParams pp;
    memset( &pp, 0, sizeof(pp) );
    pp.hostAllocCallback  = patcher_host_alloc;
    pp.hostFreeCallback   = patcher_host_free;
    pp.bufferMem          = vita_gxm_alloc_lpddr( patcher_bytes, "gxm_patcher" );
    pp.bufferMemSize      = patcher_bytes;
    pp.vertexUsseMem      = gpu_alloc( SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, usse_bytes, MAP_VERTEX_USSE, "gxm_patcher_vusse", &pp.vertexUsseOffset );
    pp.vertexUsseMemSize  = usse_bytes;
    pp.fragmentUsseMem    = gpu_alloc( SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, usse_bytes, MAP_FRAGMENT_USSE, "gxm_patcher_fusse", &pp.fragmentUsseOffset );
    pp.fragmentUsseMemSize = usse_bytes;
    if( !pp.bufferMem || !pp.vertexUsseMem || !pp.fragmentUsseMem )
        return false;
    CHECK( sceGxmShaderPatcherCreate( &pp, &s_patcher ), "sceGxmShaderPatcherCreate" );

    // Clear shaders, compiled on the console (or read from the card cache).
    vita_shader_init();
    const SceGxmProgram* vp = vita_shader_get( "clear_v", s_clear_v_src, false );
    const SceGxmProgram* fp = vita_shader_get( "clear_f", s_clear_f_src, true );
    if( !vp || !fp )
        return false;
    SceGxmShaderPatcherId vid, fid;
    CHECK( sceGxmShaderPatcherRegisterProgram( s_patcher, vp, &vid ), "register clear_v" );
    CHECK( sceGxmShaderPatcherRegisterProgram( s_patcher, fp, &fid ), "register clear_f" );
    const SceGxmProgramParameter* pos = sceGxmProgramFindParameterByName( vp, "aPosition" );
    s_clear_color                     = sceGxmProgramFindParameterByName( fp, "uClearColor" );
    if( !pos || !s_clear_color )
    {
        vita_log( VB_INFO, "GXM: clear shaders lack aPosition / uClearColor" );
        return false;
    }
    SceGxmVertexAttribute attr;
    attr.streamIndex    = 0;
    attr.offset         = 0;
    attr.format         = SCE_GXM_ATTRIBUTE_FORMAT_F32;
    attr.componentCount = 2;
    attr.regIndex       = (uint16_t)sceGxmProgramParameterGetResourceIndex( pos );
    SceGxmVertexStream stream;
    stream.stride       = 2 * sizeof(float);
    stream.indexSource  = SCE_GXM_INDEX_SOURCE_INDEX_16BIT;
    CHECK( sceGxmShaderPatcherCreateVertexProgram( s_patcher, vid, &attr, 1, &stream, 1, &s_clear_vp ), "clear vertex program" );
    CHECK( sceGxmShaderPatcherCreateFragmentProgram( s_patcher, fid, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                     s_msaa, NULL, vp, &s_clear_fp ), "clear fragment program" );
    s_clear_fid   = fid;
    s_clear_vprog = vp;
    // R8d brightness: 2 * uniform colour * frame (0.5 = unchanged). Optional.
    {
        SceGxmBlendInfo m;
        memset( &m, 0, sizeof(m) );
        m.colorMask = SCE_GXM_COLOR_MASK_R | SCE_GXM_COLOR_MASK_G | SCE_GXM_COLOR_MASK_B;
        m.colorFunc = m.alphaFunc = SCE_GXM_BLEND_FUNC_ADD;
        m.colorSrc  = SCE_GXM_BLEND_FACTOR_DST_COLOR;
        m.colorDst  = SCE_GXM_BLEND_FACTOR_SRC_COLOR;
        m.alphaSrc  = SCE_GXM_BLEND_FACTOR_ZERO;
        m.alphaDst  = SCE_GXM_BLEND_FACTOR_ONE;
        if( sceGxmShaderPatcherCreateFragmentProgram( s_patcher, fid, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                      s_msaa, &m, vp, &s_bright_fp ) < 0 )
        {
            s_bright_fp = NULL;
            vita_log( VB_INFO, "GXM: brightness program not made: the slider has no effect" );
        }
        // The contrast curve's black level: frame - uniform colour. Optional.
        m.colorFunc = SCE_GXM_BLEND_FUNC_REVERSE_SUBTRACT;
        m.colorSrc  = SCE_GXM_BLEND_FACTOR_ONE;
        m.colorDst  = SCE_GXM_BLEND_FACTOR_ONE;
        if( sceGxmShaderPatcherCreateFragmentProgram( s_patcher, fid, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                      s_msaa, &m, vp, &s_floor_fp ) < 0 )
        {
            s_floor_fp = NULL;
            vita_log( VB_INFO, "GXM: contrast program not made: black is not lowered" );
        }
    }

    // Clear mesh: a triangle past the screen corners, so its inside is the screen.
    s_clear_verts = (float*)vita_gxm_alloc_lpddr( 4096, "gxm_clear_mesh" );
    if( !s_clear_verts )
        return false;
    static const float v[6] = { -1.0f, -1.0f,   3.0f, -1.0f,   -1.0f, 3.0f };
    memcpy( s_clear_verts, v, sizeof(v) );
    s_clear_index = (uint16_t*)(s_clear_verts + 8);
    s_clear_index[0] = 0; s_clear_index[1] = 1; s_clear_index[2] = 2;

    // Render-to-texture (R7): blit and alpha-fill programs. Optional: without
    // them the game's render targets stay untextured, as before R7.
    {
        const SceGxmProgram* bvp = vita_shader_get( "blit_v", s_blit_v_src, false );
        const SceGxmProgram* bfp = vita_shader_get( "blit_f", s_blit_f_src, true );
        SceGxmShaderPatcherId bvid, bfid;
        const SceGxmProgramParameter* corner = NULL;
        const SceGxmProgramParameter* tex    = NULL;
        SceGxmBlendInfo a, over;
        bool ok = bvp && bfp && s_msaa == SCE_GXM_MULTISAMPLE_NONE
               && sceGxmShaderPatcherRegisterProgram( s_patcher, bvp, &bvid ) >= 0
               && sceGxmShaderPatcherRegisterProgram( s_patcher, bfp, &bfid ) >= 0;
        if( ok )
        {
            corner     = sceGxmProgramFindParameterByName( bvp, "aCorner" );
            s_blit_dst = sceGxmProgramFindParameterByName( bvp, "uDst" );
            s_blit_src = sceGxmProgramFindParameterByName( bvp, "uSrc" );
            s_blit_off = sceGxmProgramFindParameterByName( bfp, "uOff" );
            tex        = sceGxmProgramFindParameterByName( bfp, "uTex" );
            ok = corner && s_blit_dst && s_blit_src && s_blit_off && tex;
        }
        if( ok )
        {
            s_blit_tex_unit = sceGxmProgramParameterGetResourceIndex( tex );
            SceGxmVertexAttribute ba;
            ba.streamIndex    = 0;
            ba.offset         = 0;
            ba.format         = SCE_GXM_ATTRIBUTE_FORMAT_F32;
            ba.componentCount = 2;
            ba.regIndex       = (uint16_t)sceGxmProgramParameterGetResourceIndex( corner );
            memset( &a, 0, sizeof(a) );
            a.colorMask = SCE_GXM_COLOR_MASK_A;
            a.colorFunc = SCE_GXM_BLEND_FUNC_NONE;
            a.alphaFunc = SCE_GXM_BLEND_FUNC_NONE;
            a.colorSrc  = SCE_GXM_BLEND_FACTOR_ONE;
            a.colorDst  = SCE_GXM_BLEND_FACTOR_ZERO;
            a.alphaSrc  = SCE_GXM_BLEND_FACTOR_ONE;
            a.alphaDst  = SCE_GXM_BLEND_FACTOR_ZERO;
            // Copies keep the target's cleared alpha (1.0): the frame's own alpha is the glow mask (R8d).
            SceGxmBlendInfo rgb = a;
            rgb.colorMask = SCE_GXM_COLOR_MASK_R | SCE_GXM_COLOR_MASK_G | SCE_GXM_COLOR_MASK_B;
            over = rgb;         // R8d: blur over the frame, by the texture's alpha
            over.colorFunc = over.alphaFunc = SCE_GXM_BLEND_FUNC_ADD;
            over.colorSrc  = SCE_GXM_BLEND_FACTOR_SRC_ALPHA;
            over.colorDst  = SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            over.alphaSrc  = SCE_GXM_BLEND_FACTOR_ZERO;
            over.alphaDst  = SCE_GXM_BLEND_FACTOR_ONE;
            s_blit_verts = (float*)vita_gxm_alloc_lpddr( 4096, "gxm_blit_mesh" );
            ok = s_blit_verts
              && sceGxmShaderPatcherCreateVertexProgram( s_patcher, bvid, &ba, 1, &stream, 1, &s_blit_vp ) >= 0
              && sceGxmShaderPatcherCreateFragmentProgram( s_patcher, bfid, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                           SCE_GXM_MULTISAMPLE_NONE, &rgb, bvp, &s_blit_fp ) >= 0
              && sceGxmShaderPatcherCreateFragmentProgram( s_patcher, fid, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                           SCE_GXM_MULTISAMPLE_NONE, &a, vp, &s_alpha_fp ) >= 0;
        }
        if( ok )
        {
            // Sniper scope program (optional: without it the scope stays unblurred).
            if( sceGxmShaderPatcherCreateFragmentProgram( s_patcher, bfid, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                          SCE_GXM_MULTISAMPLE_NONE, &over, bvp, &s_blend_fp ) < 0 )
            {
                s_blend_fp = NULL;
                vita_log( VB_INFO, "GXM: blend program not made: no pain or distance blur" );
            }
            const SceGxmProgram* svp = vita_shader_get( "scope_v", s_scope_v_src, false );
            const SceGxmProgram* sfp = vita_shader_get( "scope_f", s_scope_f_src, true );
            SceGxmShaderPatcherId svid, sfid;
            bool sok = svp && sfp
                    && sceGxmShaderPatcherRegisterProgram( s_patcher, svp, &svid ) >= 0
                    && sceGxmShaderPatcherRegisterProgram( s_patcher, sfp, &sfid ) >= 0;
            const SceGxmProgramParameter* sc = sok ? sceGxmProgramFindParameterByName( svp, "aCorner" ) : NULL;
            const SceGxmProgramParameter* sm = sok ? sceGxmProgramFindParameterByName( sfp, "uMask" ) : NULL;
            const SceGxmProgramParameter* sb = sok ? sceGxmProgramFindParameterByName( sfp, "uBlur" ) : NULL;
            if( sok )
            {
                s_scope_dst = sceGxmProgramFindParameterByName( svp, "uDst" );
                s_scope_uv0 = sceGxmProgramFindParameterByName( svp, "uUV0" );
                s_scope_uv1 = sceGxmProgramFindParameterByName( svp, "uUV1" );
                s_scope_par = sceGxmProgramFindParameterByName( sfp, "uPar" );
                s_scope_vprog = svp;
                sok = sc && sm && sb && s_scope_dst && s_scope_uv0 && s_scope_uv1 && s_scope_par;
            }
            if( sok )
            {
                s_scope_mask_unit = sceGxmProgramParameterGetResourceIndex( sm );
                s_scope_blur_unit = sceGxmProgramParameterGetResourceIndex( sb );
                SceGxmVertexAttribute sa;
                sa.streamIndex    = 0;
                sa.offset         = 0;
                sa.format         = SCE_GXM_ATTRIBUTE_FORMAT_F32;
                sa.componentCount = 2;
                sa.regIndex       = (uint16_t)sceGxmProgramParameterGetResourceIndex( sc );
                sok = sceGxmShaderPatcherCreateVertexProgram( s_patcher, svid, &sa, 1, &stream, 1, &s_scope_vp ) >= 0
                   && sceGxmShaderPatcherCreateFragmentProgram( s_patcher, sfid, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                                SCE_GXM_MULTISAMPLE_NONE, NULL, svp, &s_scope_fp ) >= 0;
            }
            if( !sok )
            {
                s_scope_vp = NULL;
                vita_log( VB_INFO, "GXM: sniper scope program not made: the scope stays unblurred" );
            }
            // R8d post effects: the same program with other blends (patched, nothing compiled).
            for( int i = 0; sok && i < VITA_POST_BLENDS; i++ )
            {
                SceGxmBlendInfo b;
                memset( &b, 0, sizeof(b) );
                b.colorMask = SCE_GXM_COLOR_MASK_R | SCE_GXM_COLOR_MASK_G | SCE_GXM_COLOR_MASK_B;
                b.colorFunc = b.alphaFunc = SCE_GXM_BLEND_FUNC_ADD;
                b.colorSrc  = (i == VITA_POST_ADD_UNMASKED) ? SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_ALPHA : SCE_GXM_BLEND_FACTOR_ONE;
                b.colorDst  = SCE_GXM_BLEND_FACTOR_ONE;
                b.alphaSrc  = SCE_GXM_BLEND_FACTOR_ZERO;
                b.alphaDst  = SCE_GXM_BLEND_FACTOR_ONE;
                if( i == VITA_POST_MUL )
                {
                    b.colorSrc = SCE_GXM_BLEND_FACTOR_DST_COLOR;
                    b.colorDst = SCE_GXM_BLEND_FACTOR_ZERO;
                }
                if( sceGxmShaderPatcherCreateFragmentProgram( s_patcher, sfid, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                              SCE_GXM_MULTISAMPLE_NONE, i == VITA_POST_COPY ? NULL : &b,
                                                              svp, &s_post_fp[i] ) < 0 )
                {
                    s_post_fp[i] = NULL;
                    vita_log( VB_INFO, "GXM: post effect program %d not made", i );
                }
            }

            static const float c[8] = { 0.0f, 0.0f,   1.0f, 0.0f,   0.0f, 1.0f,   1.0f, 1.0f };
            memcpy( s_blit_verts, c, sizeof(c) );
            s_blit_index = (uint16_t*)(s_blit_verts + 8);
            s_blit_index[0] = 0; s_blit_index[1] = 1; s_blit_index[2] = 2; s_blit_index[3] = 3;
        }
        else
        {
            s_blit_vp = NULL;
            vita_log( VB_INFO, "GXM: render-to-texture off (blit programs not made%s)",
                      s_msaa != SCE_GXM_MULTISAMPLE_NONE ? ", MSAA on" : "" );
        }
    }

    out.lpddr_bytes = s_lpddr_bytes;
    vita_log( VB_INFO, "GXM GPU path up: context, %dx%d render target, D24S8 depth, shader patcher, clear shaders; "
              "%d KiB uncached main memory mapped", VITA_SCREEN_W, VITA_SCREEN_H, s_lpddr_bytes >> 10 );
    return true;
}

// Whole-surface state for the clear and blit draws (the draw layers set their
// own viewport, cull and depth state on every draw).
uint32_t vita_gxm_state_epoch = 1;

static void open_pending_scene( void );
static void full_surface_state( void )
{
    vita_queue_sync( "a full-screen quad" );
    open_pending_scene();               // every quad drawn in this file starts here
    vita_gxm_state_epoch++;
    const float w = (float)s_surface_w, h = (float)s_surface_h;
    sceGxmSetViewport( s_ctx, w * 0.5f, w * 0.5f, h * 0.5f, -h * 0.5f, 0.0f, 1.0f );
    sceGxmSetRegionClip( s_ctx, SCE_GXM_REGION_CLIP_OUTSIDE, 0, 0, s_surface_w - 1, s_surface_h - 1 );
    sceGxmSetCullMode( s_ctx, SCE_GXM_CULL_NONE );
    sceGxmSetFrontPolygonMode( s_ctx, SCE_GXM_POLYGON_MODE_TRIANGLE_FILL );
    sceGxmSetFrontDepthFunc( s_ctx, SCE_GXM_DEPTH_FUNC_ALWAYS );
    sceGxmSetFrontDepthWriteEnable( s_ctx, SCE_GXM_DEPTH_WRITE_DISABLED );
}

static void draw_clear( uint32_t abgr, SceGxmFragmentProgram* fp )
{
    float c[4] = { (abgr & 0xFF) / 255.0f, ((abgr >> 8) & 0xFF) / 255.0f,
                   ((abgr >> 16) & 0xFF) / 255.0f, ((abgr >> 24) & 0xFF) / 255.0f };
    full_surface_state();
    sceGxmSetVertexProgram( s_ctx, s_clear_vp );
    sceGxmSetFragmentProgram( s_ctx, fp );
    void* uniforms;
    sceGxmReserveFragmentDefaultUniformBuffer( s_ctx, &uniforms );
    sceGxmSetUniformDataF( uniforms, s_clear_color, 0, 4, c );
    sceGxmSetVertexStream( s_ctx, 0, s_clear_verts );
    sceGxmDraw( s_ctx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, s_clear_index, 3 );
}

static void begin_display_scene( bool load_depth )
{
    vita_gxm_state_epoch++;
    sceGxmDepthStencilSurfaceSetForceLoadMode ( &s_depth, load_depth ? SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_ENABLED
                                                                     : SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_DISABLED );
    sceGxmDepthStencilSurfaceSetForceStoreMode( &s_depth, s_display_stores ? SCE_GXM_DEPTH_STENCIL_FORCE_STORE_ENABLED
                                                                           : SCE_GXM_DEPTH_STENCIL_FORCE_STORE_DISABLED );
    int r = sceGxmBeginScene( s_ctx, 0, s_rt, NULL, NULL, s_fb_sync[s_back], &s_color[s_back], &s_depth );
    if( r < 0 && !s_scene_error_logged )
    {
        s_scene_error_logged = true;
        vita_log( VB_INFO, "GXM: sceGxmBeginScene failed (0x%08X)", (unsigned)r );
    }
    s_display_open = r >= 0;
    s_cur_target   = NULL;
    s_surface_w    = VITA_SCREEN_W;
    s_surface_h    = VITA_SCREEN_H;
}

static void open_pending_scene( void )
{
    if( !s_display_pending || s_cur_target )
        return;
    s_display_pending = false;
    begin_display_scene( false );
    draw_clear( s_pending_clear, s_clear_fp );
}

// DepthVram 2: the other depth buffer. Between frames only: nothing is loaded from the last frame.
static void swap_depth_mem( void );

void vita_gxm_begin_frame( uint32_t abgr )
{
    if( s_depth_mems[0] && s_depth_mems[1] )
        swap_depth_mem();
    // Depth and stencil are stored (and loaded after a split) only in frames
    // that may split: asked for in one of the last two frames.
    s_display_stores = s_blit_vp && ((s_keep_depth_frame && (s_frame - s_keep_depth_frame) <= 2) || s_keep_depth_only == s_frame);
    s_pending_clear   = abgr;
    s_display_pending = true;
    s_display_open    = false;
    s_cur_target      = NULL;
    s_surface_w       = VITA_SCREEN_W;
    s_surface_h       = VITA_SCREEN_H;
    vita_gxm_state_epoch++;
    if( !s_late )
        open_pending_scene();
}

void vita_gxm_set_late_screen( int mode )
{
    s_late_mode = mode;
    s_late      = mode != 0;
}

//------------------------------------------------------------------------------
//  Render-to-texture (R7)
//------------------------------------------------------------------------------

vita_gxm_target* vita_gxm_target_create( void* color, int w, int h, bool depth, const char* what )
{
    if( !s_blit_vp || !color || (w & 7) )
    {
        vita_log( VB_INFO, "GXM: render target %s %dx%d not made (%s)", what, w, h,
                  !s_blit_vp ? "render-to-texture off" : !color ? "no memory" : "width not a multiple of 8" );
        return NULL;
    }
    vita_gxm_target* t = (vita_gxm_target*)calloc( 1, sizeof(vita_gxm_target) );
    if( !t )
        return NULL;
    t->w = w;
    t->h = h;
    t->what = what;
    SceGxmRenderTargetParams rp;
    memset( &rp, 0, sizeof(rp) );
    rp.width           = w;
    rp.height          = h;
    rp.scenesPerFrame  = 1;
    rp.multisampleMode = SCE_GXM_MULTISAMPLE_NONE;
    rp.driverMemBlock  = -1;
    int r = sceGxmCreateRenderTarget( &rp, &t->rt );
    if( r >= 0 )
        r = sceGxmColorSurfaceInit( &t->color, SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR,
                                    SCE_GXM_COLOR_SURFACE_SCALE_NONE, SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT,
                                    w, h, w, color );
    if( r >= 0 && depth )
    {
        const unsigned dw = ALIGN( w, SCE_GXM_TILE_SIZEX ), dh = ALIGN( h, SCE_GXM_TILE_SIZEY );
        void* mem = vita_gxm_alloc_lpddr( 4 * dw * dh, what );
        r = mem ? sceGxmDepthStencilSurfaceInit( &t->depth, SCE_GXM_DEPTH_STENCIL_FORMAT_S8D24,
                                                 SCE_GXM_DEPTH_STENCIL_SURFACE_TILED, dw, mem, NULL ) : -1;
        t->has_depth = r >= 0;
    }
    if( r < 0 )
    {
        vita_log( VB_INFO, "GXM: render target %s %dx%d failed (0x%08X)", what, w, h, (unsigned)r );
        free( t );      // a failed render target or depth block is not given back: a one-off at load
        return NULL;
    }
    vita_log( VB_INFO, "GXM: render target %s %dx%d%s", what, w, h, depth ? " with depth" : "" );
    return t;
}

void vita_gxm_target_begin( vita_gxm_target* t, uint32_t clear_abgr, bool before_screen )
{
    vita_queue_sync( "a render target begins" );
    if( !before_screen )
        open_pending_scene();           // the caller may read the frame drawn so far
    vita_gxm_state_epoch++;
    if( s_cur_target || s_display_open )
        end_split_scene( t );
    s_display_open = false;
    int r = sceGxmBeginScene( s_ctx, 0, t->rt, NULL, NULL, NULL, &t->color, t->has_depth ? &t->depth : NULL );
    if( r < 0 && !s_scene_error_logged )
    {
        s_scene_error_logged = true;
        vita_log( VB_INFO, "GXM: sceGxmBeginScene (render target) failed (0x%08X)", (unsigned)r );
    }
    s_cur_target = t;
    s_surface_w  = t->w;
    s_surface_h  = t->h;
    s_extra_scenes++;
    draw_clear( clear_abgr, s_clear_fp );
}

void vita_gxm_target_fill_alpha( uint8_t a )
{
    if( s_cur_target )
        draw_clear( (uint32_t)a << 24, s_alpha_fp );
}

void vita_gxm_target_end( bool load_depth )
{
    vita_queue_sync( "a render target ends" );
    if( !s_cur_target )
        return;
    end_split_scene( NULL );
    if( s_display_pending )             // nothing on the screen yet: its scene opens at the first draw
    {
        vita_gxm_state_epoch++;
        s_cur_target = NULL;
        s_surface_w  = VITA_SCREEN_W;
        s_surface_h  = VITA_SCREEN_H;
        return;
    }
    begin_display_scene( load_depth && s_display_stores );
    s_extra_scenes++;
}

bool vita_gxm_in_target( void ) { return s_cur_target != NULL; }
void vita_gxm_surface_size( int* w, int* h ) { *w = s_surface_w; *h = s_surface_h; }

void vita_gxm_keep_depth_request( void ) { s_keep_depth_frame = s_frame; }
void vita_gxm_keep_depth_next   ( void ) { s_keep_depth_only  = s_frame + 1; }
bool vita_gxm_keep_depth_active ( void ) { return s_display_stores && !s_cur_target; }

void* vita_gxm_display_buffer( void ) { return s_fb[s_back]; }

bool vita_gxm_scope_ready( void ) { return s_scope_vp != NULL; }

void vita_gxm_scope_quad( const SceGxmTexture* mask, const SceGxmTexture* blur, const float dst[4],
                          const float uv0[4], const float uv1[4], float scale )
{
    if( !s_scope_vp || !blur )
        return;
    const float d[4] = { dst[0] / s_surface_w * 2.0f - 1.0f, 1.0f - dst[1] / s_surface_h * 2.0f,
                         dst[2] / s_surface_w * 2.0f - 1.0f, 1.0f - dst[3] / s_surface_h * 2.0f };
    const float par[4] = { mask ? 1.0f : 0.0f, scale, 0.0f, 0.0f };
    full_surface_state();
    // Mark what it draws (the outside of the lens) in the stencil.
    sceGxmSetFrontStencilRef( s_ctx, 1 );
    sceGxmSetFrontStencilFunc( s_ctx, SCE_GXM_STENCIL_FUNC_ALWAYS, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_REPLACE,
                               SCE_GXM_STENCIL_OP_REPLACE, 0xFF, 0xFF );
    sceGxmSetVertexProgram( s_ctx, s_scope_vp );
    sceGxmSetFragmentProgram( s_ctx, s_scope_fp );
    void* u;
    sceGxmReserveVertexDefaultUniformBuffer( s_ctx, &u );
    sceGxmSetUniformDataF( u, s_scope_dst, 0, 4, d );
    sceGxmSetUniformDataF( u, s_scope_uv0, 0, 4, uv0 );
    sceGxmSetUniformDataF( u, s_scope_uv1, 0, 4, uv1 );
    sceGxmReserveFragmentDefaultUniformBuffer( s_ctx, &u );
    sceGxmSetUniformDataF( u, s_scope_par, 0, 4, par );
    sceGxmSetFragmentTexture( s_ctx, s_scope_mask_unit, mask ? mask : blur );
    sceGxmSetFragmentTexture( s_ctx, s_scope_blur_unit, blur );
    sceGxmSetVertexStream( s_ctx, 0, s_blit_verts );
    sceGxmDraw( s_ctx, SCE_GXM_PRIMITIVE_TRIANGLE_STRIP, SCE_GXM_INDEX_FORMAT_U16, s_blit_index, 4 );
    sceGxmSetFrontStencilFunc( s_ctx, SCE_GXM_STENCIL_FUNC_ALWAYS, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP,
                               SCE_GXM_STENCIL_OP_KEEP, 0xFF, 0xFF );
}

bool vita_gxm_post_ready( void )
{
    for( int i = 0; i < VITA_POST_BLENDS; i++ )
        if( !s_post_fp[i] )
            return false;
    return s_scope_vp != NULL && s_blend_fp != NULL;
}

void vita_gxm_blend_quad( const SceGxmTexture* src, const float dst[4], const float uv[4], float depth )
{
    if( !s_blend_fp || !src )
        return;
    const float d[4] = { dst[0] / s_surface_w * 2.0f - 1.0f, 1.0f - dst[1] / s_surface_h * 2.0f,
                         dst[2] / s_surface_w * 2.0f - 1.0f, 1.0f - dst[3] / s_surface_h * 2.0f };
    static const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    full_surface_state();
    if( depth >= 0.0f )
    {
        // the whole quad at one depth, through the viewport (the program writes z = 1)
        const float w = (float)s_surface_w, h = (float)s_surface_h;
        sceGxmSetViewport( s_ctx, w * 0.5f, w * 0.5f, h * 0.5f, -h * 0.5f, depth, 0.0f );
        sceGxmSetFrontDepthFunc( s_ctx, SCE_GXM_DEPTH_FUNC_LESS_EQUAL );
    }
    sceGxmSetVertexProgram( s_ctx, s_blit_vp );
    sceGxmSetFragmentProgram( s_ctx, s_blend_fp );
    void* u;
    sceGxmReserveVertexDefaultUniformBuffer( s_ctx, &u );
    sceGxmSetUniformDataF( u, s_blit_dst, 0, 4, d );
    sceGxmSetUniformDataF( u, s_blit_src, 0, 4, uv );
    sceGxmReserveFragmentDefaultUniformBuffer( s_ctx, &u );
    sceGxmSetUniformDataF( u, s_blit_off, 0, 4, zero );
    sceGxmSetFragmentTexture( s_ctx, s_blit_tex_unit, src );
    sceGxmSetVertexStream( s_ctx, 0, s_blit_verts );
    sceGxmDraw( s_ctx, SCE_GXM_PRIMITIVE_TRIANGLE_STRIP, SCE_GXM_INDEX_FORMAT_U16, s_blit_index, 4 );
}

void vita_gxm_target_end_last( bool load_depth )
{
    vita_queue_sync( "a render target ends" );
    if( !s_cur_target )
        return;
    const bool load = load_depth && s_display_stores;
    s_display_stores = false;
    end_split_scene( NULL );
    begin_display_scene( load );
    s_extra_scenes++;
}

void vita_gxm_post_quad( const SceGxmTexture* src, const float dst[4], const float uv[4], float scale,
                         bool skip_alpha0, vita_post_blend blend )
{
    if( !s_scope_vp || !src || !s_post_fp[blend] )
        return;
    const float d[4] = { dst[0] / s_surface_w * 2.0f - 1.0f, 1.0f - dst[1] / s_surface_h * 2.0f,
                         dst[2] / s_surface_w * 2.0f - 1.0f, 1.0f - dst[3] / s_surface_h * 2.0f };
    const float par[4] = { skip_alpha0 ? 1.0f : 0.0f, scale, 0.0f, 0.0f };
    full_surface_state();
    sceGxmSetVertexProgram( s_ctx, s_scope_vp );
    sceGxmSetFragmentProgram( s_ctx, s_post_fp[blend] );
    void* u;
    sceGxmReserveVertexDefaultUniformBuffer( s_ctx, &u );
    sceGxmSetUniformDataF( u, s_scope_dst, 0, 4, d );
    sceGxmSetUniformDataF( u, s_scope_uv0, 0, 4, uv );
    sceGxmSetUniformDataF( u, s_scope_uv1, 0, 4, uv );
    sceGxmReserveFragmentDefaultUniformBuffer( s_ctx, &u );
    sceGxmSetUniformDataF( u, s_scope_par, 0, 4, par );
    sceGxmSetFragmentTexture( s_ctx, s_scope_mask_unit, src );
    sceGxmSetFragmentTexture( s_ctx, s_scope_blur_unit, src );
    sceGxmSetVertexStream( s_ctx, 0, s_blit_verts );
    sceGxmDraw( s_ctx, SCE_GXM_PRIMITIVE_TRIANGLE_STRIP, SCE_GXM_INDEX_FORMAT_U16, s_blit_index, 4 );
}

// Full-screen quads with one read per pixel (vita_gxm.hpp).
static const char s_fast_f_src[] =
    "float4 main( float2 vT0 : TEXCOORD0, uniform sampler2D uTex, uniform float4 uPar ) : COLOR\n"
    "{\n"
    "    float4 c = tex2D( uTex, vT0 );\n"
    "    return float4( c.rgb * uPar.x, c.a );\n"
    "}\n";
static SceGxmFragmentProgram*        s_fast_fp[VITA_FAST_PROGRAMS];
static const SceGxmProgramParameter* s_fast_par;
static unsigned                      s_fast_unit;
static int                           s_fast_state;      // 0 not there yet, 1 ready, -1 failed
static int                           s_fast_ticket;

static bool make_fast( const SceGxmProgram* prog )
{
    SceGxmShaderPatcherId id;
    if( !prog || sceGxmShaderPatcherRegisterProgram( s_patcher, prog, &id ) < 0 )
        return false;
    const SceGxmProgramParameter* tex = sceGxmProgramFindParameterByName( prog, "uTex" );
    s_fast_par = sceGxmProgramFindParameterByName( prog, "uPar" );
    if( !tex || !s_fast_par )
        return false;
    s_fast_unit = sceGxmProgramParameterGetResourceIndex( tex );
    for( int i = 0; i < VITA_FAST_PROGRAMS; i++ )
    {
        SceGxmBlendInfo b;              // colour only: the target's alpha stays
        memset( &b, 0, sizeof(b) );
        b.colorMask = SCE_GXM_COLOR_MASK_R | SCE_GXM_COLOR_MASK_G | SCE_GXM_COLOR_MASK_B;
        b.colorFunc = b.alphaFunc = SCE_GXM_BLEND_FUNC_ADD;
        b.colorSrc  = (i == VITA_FAST_OVER)         ? SCE_GXM_BLEND_FACTOR_SRC_ALPHA :
                      (i == VITA_FAST_ADD_UNMASKED) ? SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_ALPHA : SCE_GXM_BLEND_FACTOR_ONE;
        b.colorDst  = (i == VITA_FAST_OVER)  ? SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA :
                      (i == VITA_FAST_LAYER) ? SCE_GXM_BLEND_FACTOR_SRC_ALPHA : SCE_GXM_BLEND_FACTOR_ONE;
        b.alphaSrc  = SCE_GXM_BLEND_FACTOR_ZERO;
        b.alphaDst  = SCE_GXM_BLEND_FACTOR_ONE;
        if( sceGxmShaderPatcherCreateFragmentProgram( s_patcher, id, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                      SCE_GXM_MULTISAMPLE_NONE, &b, s_scope_vprog, &s_fast_fp[i] ) < 0 )
            return false;
    }
    return true;
}

bool vita_gxm_fast_ready( void )
{
    if( s_fast_state )
        return s_fast_state > 0;
    if( !s_scope_vp || !s_scope_vprog )
        return false;
    const SceGxmProgram* prog = NULL;
    if( s_fast_ticket )
    {
        if( vita_shader_poll( s_fast_ticket, &prog ) )
            return false;
    }
    else
    {
        if( vita_shader_pending() )     // a full queue would compile here and now
            return false;
        s_fast_ticket = vita_shader_request( "post1_f", s_fast_f_src, true, &prog );
        if( s_fast_ticket )
            return false;
    }
    s_fast_state = make_fast( prog ) ? 1 : -1;
    vita_log( VB_INFO, "GXM: fast post effect programs %s", s_fast_state > 0 ? "ready" : "could not be made: the old ones stay" );
    return s_fast_state > 0;
}

void vita_gxm_fast_quad( vita_fast_program p, const SceGxmTexture* src, const float dst[4], const float uv[4], float depth )
{
    if( s_fast_state <= 0 || !src )
        return;
    const float d[4] = { dst[0] / s_surface_w * 2.0f - 1.0f, 1.0f - dst[1] / s_surface_h * 2.0f,
                         dst[2] / s_surface_w * 2.0f - 1.0f, 1.0f - dst[3] / s_surface_h * 2.0f };
    static const float par[4] = { 1.0f, 0.0f, 0.0f, 0.0f };
    full_surface_state();
    if( depth >= 0.0f )                 // as vita_gxm_blend_quad
    {
        const float w = (float)s_surface_w, h = (float)s_surface_h;
        sceGxmSetViewport( s_ctx, w * 0.5f, w * 0.5f, h * 0.5f, -h * 0.5f, depth, 0.0f );
        sceGxmSetFrontDepthFunc( s_ctx, SCE_GXM_DEPTH_FUNC_LESS_EQUAL );
    }
    sceGxmSetVertexProgram( s_ctx, s_scope_vp );
    sceGxmSetFragmentProgram( s_ctx, s_fast_fp[p] );
    void* u;
    sceGxmReserveVertexDefaultUniformBuffer( s_ctx, &u );
    sceGxmSetUniformDataF( u, s_scope_dst, 0, 4, d );
    sceGxmSetUniformDataF( u, s_scope_uv0, 0, 4, uv );
    sceGxmSetUniformDataF( u, s_scope_uv1, 0, 4, uv );
    sceGxmReserveFragmentDefaultUniformBuffer( s_ctx, &u );
    sceGxmSetUniformDataF( u, s_fast_par, 0, 4, par );
    sceGxmSetFragmentTexture( s_ctx, s_fast_unit, src );
    sceGxmSetVertexStream( s_ctx, 0, s_blit_verts );
    sceGxmDraw( s_ctx, SCE_GXM_PRIMITIVE_TRIANGLE_STRIP, SCE_GXM_INDEX_FORMAT_U16, s_blit_index, 4 );
}

// Low resolution sprites (vita_gxm.hpp).
static vita_gxm_target          s_low;
static SceGxmTexture            s_low_tex;
static SceGxmFragmentProgram*   s_low_clear_fp;
static int                      s_low_state;    // 0 not made, 1 ready, -1 failed

// The screen's depth: 2 x 2 samples per pixel here, so the row stride in samples is the same.
static int lowres_depth_init( void )
{
    const int r = sceGxmDepthStencilSurfaceInit( &s_low.depth, SCE_GXM_DEPTH_STENCIL_FORMAT_S8D24, SCE_GXM_DEPTH_STENCIL_SURFACE_TILED,
                                                 ALIGN( VITA_SCREEN_W, SCE_GXM_TILE_SIZEX ), s_depth_mem, NULL );
    if( r >= 0 )
    {
        sceGxmDepthStencilSurfaceSetForceLoadMode ( &s_low.depth, SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_ENABLED );
        sceGxmDepthStencilSurfaceSetForceStoreMode( &s_low.depth, SCE_GXM_DEPTH_STENCIL_FORCE_STORE_DISABLED );
    }
    return r;
}

static void swap_depth_mem( void )
{
    void* mem = s_depth_mems[(s_frame >> 5) & 1];
    if( mem == s_depth_mem )
        return;
    s_depth_mem = mem;
    int r = sceGxmDepthStencilSurfaceInit( &s_depth, SCE_GXM_DEPTH_STENCIL_FORMAT_S8D24, SCE_GXM_DEPTH_STENCIL_SURFACE_TILED,
                                           ALIGN( VITA_SCREEN_W, SCE_GXM_TILE_SIZEX ) * (s_msaa == SCE_GXM_MULTISAMPLE_4X ? 2 : 1), mem, NULL );
    if( r >= 0 && s_low_state > 0 )
        r = lowres_depth_init();
    if( r < 0 )
        vita_log( VB_INFO, "GXM: DepthVram: depth surface failed (0x%08X)", (unsigned)r );
}

bool vita_gxm_lowres_init( void* color )
{
    if( s_low_state )
        return s_low_state > 0;
    s_low_state = -1;
    if( !color || !s_depth_mem || !s_blit_vp || s_msaa != SCE_GXM_MULTISAMPLE_NONE )
    {
        vita_log( VB_INFO, "GXM: no low resolution sprites (%s)", !color ? "no memory" : "multisampling on or render-to-texture off" );
        return false;
    }
    s_low.w    = VITA_LOWRES_W;
    s_low.h    = VITA_LOWRES_H;
    s_low.what = "low sprites";
    SceGxmRenderTargetParams rp;
    memset( &rp, 0, sizeof(rp) );
    rp.width           = s_low.w;
    rp.height          = s_low.h;
    rp.scenesPerFrame  = 1;
    rp.multisampleMode = SCE_GXM_MULTISAMPLE_4X;
    rp.driverMemBlock  = -1;
    int r = sceGxmCreateRenderTarget( &rp, &s_low.rt );
    if( r >= 0 )
        r = sceGxmColorSurfaceInit( &s_low.color, SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR,
                                    SCE_GXM_COLOR_SURFACE_SCALE_MSAA_DOWNSCALE, SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT,
                                    s_low.w, s_low.h, s_low.w, color );
    if( r >= 0 )
        r = lowres_depth_init();
    if( r >= 0 )
    {
        r = sceGxmShaderPatcherCreateFragmentProgram( s_patcher, s_clear_fid, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                      SCE_GXM_MULTISAMPLE_4X, NULL, s_clear_vprog, &s_low_clear_fp );
    }
    if( r >= 0 )
        r = sceGxmTextureInitLinear( &s_low_tex, color, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, s_low.w, s_low.h, 0 );
    if( r >= 0 )
    {
        sceGxmTextureSetMinFilter( &s_low_tex, SCE_GXM_TEXTURE_FILTER_LINEAR );
        sceGxmTextureSetMagFilter( &s_low_tex, SCE_GXM_TEXTURE_FILTER_LINEAR );
        sceGxmTextureSetUAddrMode( &s_low_tex, SCE_GXM_TEXTURE_ADDR_CLAMP );
        sceGxmTextureSetVAddrMode( &s_low_tex, SCE_GXM_TEXTURE_ADDR_CLAMP );
        s_low.has_depth = true;
        s_low_state     = 1;
    }
    vita_log( VB_INFO, "GXM: low resolution sprite layer %dx%d, 4 samples: %s (0x%08X)", s_low.w, s_low.h,
              r >= 0 ? "ready" : "failed, sprites stay at full resolution", (unsigned)r );
    return s_low_state > 0;
}

bool vita_gxm_lowres_ready( void ) { return s_low_state > 0 && vita_gxm_fast_ready(); }

bool vita_gxm_lowres_begin( void )
{
    if( !vita_gxm_lowres_ready() || !s_display_open || s_cur_target || !s_display_stores )
        return false;
    vita_gxm_state_epoch++;
    end_split_scene( &s_low );
    s_display_open = false;
    s_extra_scenes++;
    const int r = sceGxmBeginScene( s_ctx, 0, s_low.rt, NULL, NULL, NULL, &s_low.color, &s_low.depth );
    if( r < 0 )
    {
        s_low_state = -1;
        vita_log( VB_INFO, "GXM: the low resolution sprite scene failed (0x%08X): sprites stay at full resolution", (unsigned)r );
        begin_display_scene( true );
        return false;
    }
    s_cur_target = &s_low;
    s_surface_w  = s_low.w;
    s_surface_h  = s_low.h;
    draw_clear( 0xFF000000, s_low_clear_fp );       // no colour, all of the frame shows through
    return true;
}

void vita_gxm_lowres_end( void )
{
    if( s_cur_target != &s_low )
        return;
    end_split_scene( NULL );
    begin_display_scene( true );
    s_extra_scenes++;
    static const float dst[4] = { 0.0f, 0.0f, (float)VITA_SCREEN_W, (float)VITA_SCREEN_H };
    static const float uv[4]  = { 0.0f, 0.0f, 1.0f, 1.0f };
    vita_gxm_fast_quad( VITA_FAST_LAYER, &s_low_tex, dst, uv, -1.0f );
}

// Brightness (R8d) and contrast, drawn as the frame ends.
static float    s_bright_gain = 1.0f;
static unsigned s_bright_floor;
void vita_gxm_set_brightness( float gain, unsigned floor )
{
    s_bright_floor = floor > 255 ? 255 : floor;
    s_bright_gain = gain < 0.0f ? 0.0f : gain > 2.0f ? 2.0f : gain;
}

void vita_gxm_scope_mask( bool outside_only )
{
    vita_queue_sync( "scope mask" );
    if( outside_only )
    {
        sceGxmSetFrontStencilRef( s_ctx, 0 );
        sceGxmSetFrontStencilFunc( s_ctx, SCE_GXM_STENCIL_FUNC_NOT_EQUAL, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP,
                                   SCE_GXM_STENCIL_OP_KEEP, 0xFF, 0x00 );
    }
    else
        sceGxmSetFrontStencilFunc( s_ctx, SCE_GXM_STENCIL_FUNC_ALWAYS, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP,
                                   SCE_GXM_STENCIL_OP_KEEP, 0xFF, 0xFF );
}

void vita_gxm_blit( const SceGxmTexture* src, const float dst[4], const float uv[4], const float off[4] )
{
    if( !s_blit_vp || !src )
        return;
    // dst in surface pixels (x0, y0, x1, y1) to clip space, y up.
    const float d[4] = { dst[0] / s_surface_w * 2.0f - 1.0f, 1.0f - dst[1] / s_surface_h * 2.0f,
                         dst[2] / s_surface_w * 2.0f - 1.0f, 1.0f - dst[3] / s_surface_h * 2.0f };
    static const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    full_surface_state();
    sceGxmSetVertexProgram( s_ctx, s_blit_vp );
    sceGxmSetFragmentProgram( s_ctx, s_blit_fp );
    void* u;
    sceGxmReserveVertexDefaultUniformBuffer( s_ctx, &u );
    sceGxmSetUniformDataF( u, s_blit_dst, 0, 4, d );
    sceGxmSetUniformDataF( u, s_blit_src, 0, 4, uv );
    sceGxmReserveFragmentDefaultUniformBuffer( s_ctx, &u );
    sceGxmSetUniformDataF( u, s_blit_off, 0, 4, off ? off : zero );
    sceGxmSetFragmentTexture( s_ctx, s_blit_tex_unit, src );
    sceGxmSetVertexStream( s_ctx, 0, s_blit_verts );
    sceGxmDraw( s_ctx, SCE_GXM_PRIMITIVE_TRIANGLE_STRIP, SCE_GXM_INDEX_FORMAT_U16, s_blit_index, 4 );
}

// Frame fence: the GPU writes the frame's number here when its fragment work
// is done (slot 0 of the notification region; nothing else uses it).
static volatile unsigned int* s_done_word;

uint32_t vita_gxm_frame_number( void )
{
    if( vita_queue_flip_pending )       // RenderOverlap: the render thread is about to count on
        vita_queue_sync( "the frame number" );
    return s_frame;
}
uint32_t vita_gxm_frames_done ( void ) { return s_done_word ? *s_done_word : s_frame - 1; }

uint32_t vita_gxm_wait_frame_done( uint32_t n )
{
    if( vita_gxm_frames_done() >= n )
        return 0;
    SceInt64 t0 = sceKernelGetProcessTimeWide();
    while( vita_gxm_frames_done() < n )
        sceKernelDelayThread( 100 );
    return (uint32_t)(sceKernelGetProcessTimeWide() - t0);
}

// GPU timing (vita_gxm_gpu_times): submit times by frame number, and a
// thread that watches the done word.
static volatile SceInt64 s_submit_us[16];
static volatile uint32_t s_gpu_sum_us, s_gpu_max_us, s_gpu_frames;

// GPU busy time (vita_gxm_gpu_busy): every scene has a number and a submit time. The
// GPU writes the number of a split scene to slot 1 when it is done; a frame's last
// scene is known from the frame number. A scene counts from its submit, from the end of
// the one before it, or from when its display buffer left the screen, whichever is last:
// waiting in the queue, for the display and idle gaps are left out.
// Per scene (vita_gxm_gpu_log_scenes) the two halves are timed apart: slot 2 gets the
// scene's number when its vertex work is done; its pixels start after that.
static volatile SceInt64 s_scene_us[128];
struct scene_tag
{
    int         kind;           // 0: into a target, 1: screen, before a target, 2: screen, to the frame's end
    const char* what;           // the target
    int         w, h, buf;      // buf: display buffer, -1 for a target
    uint32_t    frame;
};
struct scene_stat { scene_tag tag; volatile uint32_t vertex_us, pixel_us, n; };
static scene_tag         s_tag[128];
static SceInt64          s_vertex_done_us[128];         // timer thread only
static scene_stat        s_scene_stat[24];
static volatile int      s_scene_stats;

static void tag_scene( uint32_t n, const vita_gxm_target* next )
{
    const vita_gxm_target* t = s_cur_target ? s_cur_target : next;
    scene_tag& g = s_tag[n & 127];
    g.kind = s_cur_target ? 0 : next ? 1 : 2;
    g.what = t ? t->what : "";
    g.w    = t ? t->w : 0;
    g.h    = t ? t->h : 0;
    g.buf  = s_cur_target ? -1 : s_back;
    g.frame = s_frame;
}

static void add_scene( const scene_tag& g, SceInt64 vertex_us, SceInt64 pixel_us )
{
    int i = 0;
    while( i < s_scene_stats && !(s_scene_stat[i].tag.kind == g.kind && s_scene_stat[i].tag.what == g.what &&
                                  s_scene_stat[i].tag.w == g.w && s_scene_stat[i].tag.h == g.h) )
        i++;
    if( i == 24 )
        return;
    if( i == s_scene_stats )
    {
        s_scene_stat[i].tag = g;
        s_scene_stats = i + 1;
    }
    if( vertex_us > 0 && vertex_us < 1000000 ) s_scene_stat[i].vertex_us += (uint32_t)vertex_us;
    if( pixel_us  > 0 && pixel_us  < 1000000 ) s_scene_stat[i].pixel_us  += (uint32_t)pixel_us;
    s_scene_stat[i].n++;
}

#if !defined(X_RETAIL)
static vita_gpu_frame    s_fcost[16];                   // timer thread; the cover part by the thread that runs the jobs
static uint32_t          s_fpain[16];
void vita_gxm_mark_pain( void ) { s_fpain[s_frame & 15] = s_frame; }
static uint32_t          s_fcover_frame[16], s_fcover[16][6], s_fsprites[16];
static vita_gpu_frame    s_costly[8], s_class[4];
static volatile uint32_t s_costly_in, s_costly_out;
bool vita_gxm_every_frame = false;                      // report all frames (PointLightOne = 2)

void vita_gxm_cover( int what, uint32_t milliscreens, uint32_t sprites )
{
    const uint32_t i = s_frame & 15;
    if( s_fcover_frame[i] != s_frame )
    {
        s_fcover_frame[i] = s_frame;
        s_fsprites[i]     = 0;
        memset( s_fcover[i], 0, sizeof(s_fcover[i]) );
    }
    s_fcover[i][what] += milliscreens;
    s_fsprites[i]     += sprites;
}

static void add_cost( vita_gpu_frame& a, const vita_gpu_frame& b )
{
    a.frames  += b.frames;
    a.busy_us += b.busy_us;
    a.sprites += b.sprites;
    for( int k = 0; k < 5; k++ ) { a.pass_n[k] += b.pass_n[k]; a.vertex_us[k] += b.vertex_us[k]; a.pixel_us[k] += b.pixel_us[k]; }
    for( int k = 0; k < 6; k++ ) a.cover[k] += b.cover[k];
}

// Timer thread: a scene is done. The frame is, too, with its last scene.
static void add_frame_cost( const scene_tag& g, SceInt64 vertex_us, SceInt64 pixel_us, SceInt64 busy_us )
{
    const uint32_t i = g.frame & 15;
    vita_gpu_frame& f = s_fcost[i];
    if( f.frame != g.frame )
    {
        memset( &f, 0, sizeof(f) );
        f.frame = g.frame;
    }
    const int k = g.kind == 2 ? 4 : g.kind == 1 ? 3 : g.what[0] == 's' ? 0 : g.what[0] == 'd' ? 2 : 1;
    f.pass_n[k]++;
    if( vertex_us > 0 && vertex_us < 1000000 ) f.vertex_us[k] += (uint32_t)vertex_us;
    if( pixel_us  > 0 && pixel_us  < 1000000 ) f.pixel_us[k]  += (uint32_t)pixel_us;
    if( busy_us   > 0 && busy_us   < 1000000 ) f.busy_us      += (uint32_t)busy_us;
    if( g.kind != 2 )
        return;
    f.frames = 1;
    if( s_fcover_frame[i] == g.frame )
    {
        memcpy( f.cover, s_fcover[i], sizeof(f.cover) );
        f.sprites = s_fsprites[i];
    }
    add_cost( s_class[f.busy_us <= 17000 ? 0 : f.busy_us <= 22000 ? 1 : 2], f );
    if( s_fpain[i] == g.frame )
        add_cost( s_class[3], f );
    // Frames with 3 screens or more of big sprites too: to compare SpriteLowRes in lighter smoke.
    if( (vita_gxm_every_frame || f.busy_us > 20000 || f.cover[VITA_COVER_BIG] >= 3000) && s_costly_in - s_costly_out < 8 )
    {
        s_costly[s_costly_in & 7] = f;
        __sync_synchronize();
        s_costly_in = s_costly_in + 1;
    }
}

bool vita_gxm_costly_frame( vita_gpu_frame* out )
{
    if( s_costly_out == s_costly_in )
        return false;
    __sync_synchronize();
    *out = s_costly[s_costly_out & 7];
    __sync_synchronize();
    s_costly_out = s_costly_out + 1;
    return true;
}

// Read while the timer thread may add: a frame can be lost or counted twice, good enough here.
void vita_gxm_frame_classes( vita_gpu_frame out[4] )
{
    memcpy( out, s_class, sizeof(s_class) );
    memset( s_class, 0, sizeof(s_class) );
}
#endif

#if !defined(X_RETAIL)
// How late the timer thread woke: a scene that ends in a gap is timed at its end.
static volatile uint32_t s_gap_max_us, s_gap_long;
#endif

static uint32_t s_log_count;
uint32_t vita_gxm_gpu_log_count( void ) { return s_log_count; }

void vita_gxm_gpu_log_scenes( uint32_t frames )
{
    if( !frames )
        return;
    char line[400];
    int  len = 0;
    uint32_t vertex = 0, pixel = 0;
    line[0] = 0;
    for( int i = 0; i < s_scene_stats; i++ )
    {
        scene_stat& s = s_scene_stat[i];
        const uint32_t v = s.vertex_us, p = s.pixel_us, n = s.n;
        s.vertex_us = s.pixel_us = s.n = 0;
        vertex += v;
        pixel  += p;
        if( !n )
            continue;
        if( len > (int)sizeof(line) - 100 )      // vita_log cuts a line at 512
        {
            vita_log( VB_INFO, "GPU scenes: %s", line );
            len = 0;
        }
        char name[48];
        if( s.tag.kind == 2 ) snprintf( name, sizeof(name), "screen to the end" );
        else                  snprintf( name, sizeof(name), "%s%s %dx%d", s.tag.kind ? "screen before " : "", s.tag.what, s.tag.w, s.tag.h );
        len += snprintf( line + len, sizeof(line) - len, "%s%s %.2f+%.2f (%.1f)", len ? ", " : "", name,
                         v / 1000.0f / frames, p / 1000.0f / frames, (float)n / frames );
    }
    if( len )
        vita_log( VB_INFO, "GPU scenes: %s", line );
    vita_log( VB_INFO, "GPU scenes total: vertex %.2f, pixel %.2f ms per frame, LateScreen %s (lines above: vertex+pixel (scenes per frame))",
              vertex / 1000.0f / frames, pixel / 1000.0f / frames, s_late ? "on" : "off" );
#if !defined(X_RETAIL)
    vita_log( VB_INFO, "GPU timer: longest gap between looks %.2f ms, %u over 1 ms", s_gap_max_us / 1000.0f, (unsigned)s_gap_long );
    s_gap_max_us = s_gap_long = 0;
#endif
    s_log_count++;
    if( s_late_mode == 2 )
        s_late = !s_late;               // from the next frame on: one report per mode
}
static volatile uint32_t s_scene, s_frame_scene[16];        // last scene submitted; a frame's last one
static volatile uint32_t s_busy_sum_us, s_busy_scenes, s_busy_total_us;
uint32_t vita_gxm_gpu_busy_total( void ) { return s_busy_total_us; }

static void end_split_scene( const vita_gxm_target* next )
{
    if( !s_done_word )                  // before the first frame ends: not counted
    {
        sceGxmEndScene( s_ctx, NULL, NULL );
        return;
    }
    const uint32_t n = s_scene + 1;
    tag_scene( n, next );
    s_scene_us[n & 127] = sceKernelGetProcessTimeWide();
    s_scene = n;
    SceGxmNotification vertex, done;
    vertex.address = s_done_word + 2;
    vertex.value   = n;
    done.address   = s_done_word + 1;
    done.value     = n;
    sceGxmEndScene( s_ctx, &vertex, &done );
}

void vita_gxm_gpu_busy( uint32_t* sum_us, uint32_t* scenes )
{
    *sum_us = s_busy_sum_us;
    *scenes = s_busy_scenes;
    s_busy_sum_us = s_busy_scenes = 0;
}

static int gpu_timer_thread( SceSize, void* )
{
#if !defined(X_RETAIL)
    SceInt64 woke = sceKernelGetProcessTimeWide();
#endif
    uint32_t last = vita_gxm_frames_done();
    uint32_t last_scene = 0, last_vertex = 0;
    SceInt64 last_scene_us = 0, last_vertex_us = 0;
    static uint32_t vertex_us[128];         // not on this 4 KiB stack
    for( ;; )
    {
        sceKernelDelayThread( 100 );
#if !defined(X_RETAIL)
        const SceInt64 wake = sceKernelGetProcessTimeWide();
        const uint32_t gap  = (uint32_t)(wake - woke);
        woke = wake;
        if( gap > s_gap_max_us ) s_gap_max_us = gap;
        if( gap > 1000 )         s_gap_long = s_gap_long + 1;
#endif
        const uint32_t done = vita_gxm_frames_done();
        uint32_t scene = s_done_word[1];
        uint32_t vertex = s_done_word[2];
        if( vertex < scene )
            vertex = scene;             // read just before both were written
        if( done && s_frame_scene[done & 15] > scene )
            scene = s_frame_scene[done & 15];
        if( vertex < scene )
            vertex = scene;
        if( vertex > last_vertex )
        {
            const SceInt64 now = sceKernelGetProcessTimeWide();
            while( last_vertex < vertex )
            {
                last_vertex++;
                const SceInt64 t0 = s_scene_us[last_vertex & 127];
                const SceInt64 t  = now - (t0 > last_vertex_us ? t0 : last_vertex_us);
                vertex_us[last_vertex & 127]        = t > 0 ? (uint32_t)t : 0;
                s_vertex_done_us[last_vertex & 127] = now;
                last_vertex_us = now;
            }
        }
        if( scene > last_scene )
        {
            const SceInt64 now = sceKernelGetProcessTimeWide();
            while( last_scene < scene )
            {
                last_scene++;
                const scene_tag& g = s_tag[last_scene & 127];
                SceInt64 from = last_scene_us;
                if( g.buf >= 0 && s_buf_free_us[g.buf] > from )
                    from = s_buf_free_us[g.buf];
                const SceInt64 t0 = s_scene_us[last_scene & 127];
                const SceInt64 tv = s_vertex_done_us[last_scene & 127];
                const SceInt64 t  = now - (t0 > from ? t0 : from);
                add_scene( g, vertex_us[last_scene & 127], now - (tv > from ? tv : from) );
#if !defined(X_RETAIL)
                add_frame_cost( g, vertex_us[last_scene & 127], now - (tv > from ? tv : from), t );
#endif
                if( t > 0 && t < 1000000 )
                {
                    s_busy_sum_us   += (uint32_t)t;
                    s_busy_total_us += (uint32_t)t;
                }
                last_scene_us = now;
                s_busy_scenes++;
            }
        }
        if( done == last )
            continue;
        const SceInt64 now = sceKernelGetProcessTimeWide();
        while( last < done )
        {
            last++;
            const SceInt64 t = now - s_submit_us[last & 15];
            if( t > 0 && t < 1000000 )
            {
                s_gpu_sum_us += (uint32_t)t;
                if( (uint32_t)t > s_gpu_max_us ) s_gpu_max_us = (uint32_t)t;
                s_gpu_frames++;
            }
        }
    }
    return 0;
}

void vita_gxm_gpu_times( uint32_t* avg_us, uint32_t* max_us, uint32_t* frames )
{
    const uint32_t n = s_gpu_frames;
    *frames = n;
    *avg_us = n ? s_gpu_sum_us / n : 0;
    *max_us = s_gpu_max_us;
    s_gpu_sum_us = s_gpu_max_us = s_gpu_frames = 0;
}

void vita_gxm_end_frame( void )
{
    vita_queue_end_frame();             // normally done by eng_PageFlip
    if( !s_done_word )
    {
        s_done_word  = sceGxmGetNotificationRegion();
        s_done_word[0] = 0;
        s_done_word[1] = 0;
        s_done_word[2] = 0;
#if !defined(X_RETAIL)      // its times are only logged, and it wakes 10,000 times a second
        // Dev: must see a scene's end at once, or the times per pass are wrong. High priority, on
        // the core that the game and render threads use least.
        SceUID t = sceKernelCreateThread( "gpu_timer", gpu_timer_thread, 70, 4096, 0, SCE_KERNEL_CPU_MASK_USER_0, NULL );
        if( t >= 0 )
        {
            sceKernelStartThread( t, 0, NULL );
            vita_thread_Register( t, NULL );   // dev thread-time report (vita_engine.cpp)
        }
        else
            vita_log( VB_INFO, "GXM: GPU timing thread not started (0x%08X)", (unsigned)t );
#endif
    }
    if( s_cur_target )
        vita_gxm_target_end( false );
    open_pending_scene();               // a frame without a draw still gets its clear
    if( s_floor_fp && s_bright_floor )  // before the gain, so that white stays white
    {
        const uint32_t f = s_bright_floor;
        draw_clear( 0xFF000000u | (f << 16) | (f << 8) | f, s_floor_fp );
    }
    if( s_bright_fp && (s_bright_gain < 0.995f || s_bright_gain > 1.005f) )
    {
        const uint32_t g = (uint32_t)(s_bright_gain * 127.5f + 0.5f);
        draw_clear( 0xFF000000u | (g << 16) | (g << 8) | g, s_bright_fp );
    }
    if( (s_frame % 300) == 0 && s_extra_scenes )
    {
        vita_log( VB_GPU, "render-to-texture: %u extra scenes in the last 300 frames, depth kept across splits: %s",
                  (unsigned)s_extra_scenes, s_display_stores ? "yes" : "no" );
        s_extra_scenes = 0;
    }
    s_submit_us[s_frame & 15] = sceKernelGetProcessTimeWide();
    tag_scene( s_scene + 1, NULL );
    s_scene_us[(s_scene + 1) & 127] = s_submit_us[s_frame & 15];
    s_scene = s_scene + 1;
    s_frame_scene[s_frame & 15] = s_scene;
    SceGxmNotification vertex, done;
    vertex.address = s_done_word + 2;
    vertex.value   = s_scene;
    done.address   = s_done_word;
    done.value     = s_frame++;
    sceGxmEndScene( s_ctx, &vertex, &done );
    sceGxmPadHeartbeat( &s_color[s_back], s_fb_sync[s_back] );
    vita_gxm_present();
}

int vita_gxm_capture( const char* Path )
{
    if( !s_done_word || s_frame < 2 )
        return -1;
    SceInt64 t0 = sceKernelGetProcessTimeWide();
    // s_front is the buffer of the last ended scene (frame s_frame-1).
    vita_gxm_wait_frame_done( s_frame - 1 );
    SceUID fd = sceIoOpen( Path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666 );
    if( fd < 0 )
        return -1;
    const int n  = VITA_SCREEN_W * VITA_SCREEN_H * 4;
    const int wr = sceIoWrite( fd, s_fb[s_front], n );
    sceIoClose( fd );
    if( wr != n )
        return -1;
    return (int)(sceKernelGetProcessTimeWide() - t0);
}

const uint32_t* vita_gxm_last_frame_pixels( void )
{
    if( !s_done_word || s_frame < 2 )
        return NULL;
    vita_gxm_wait_frame_done( s_frame - 1 );     // s_front holds frame s_frame-1, as in vita_gxm_capture
    return (const uint32_t*)s_fb[s_front];
}

// Every draw outside this file gets the context here first, before it sets any state.
SceGxmContext*       vita_gxm_context( void )
{
    vita_queue_sync( "a draw outside the queue" );
    if( s_display_pending )
        open_pending_scene();
    return s_ctx;
}
SceGxmShaderPatcher* vita_gxm_patcher( void ) { return s_patcher; }
SceGxmFragmentProgram* vita_gxm_clear_program( void ) { return s_clear_fp; }

void vita_gxm_shutdown( void )
{
    sceGxmDisplayQueueFinish();
    for( int i = 0; i < VITA_DISPLAY_BUFS; i++ )
    {
        if( s_fb_uid[i] > 0 )
        {
            sceGxmSyncObjectDestroy( s_fb_sync[i] );
            sceGxmUnmapMemory( s_fb[i] );
            sceKernelFreeMemBlock( s_fb_uid[i] );
        }
    }
    sceGxmTerminate();
}
