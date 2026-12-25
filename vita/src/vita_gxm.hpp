// vita_gxm.hpp -- sceGxm bring-up and the display queue.
//
// Initialize GXM, allocate the display buffers, present frames with a locked
// frame cap. The GPU path (context, render target, shader patcher, per-frame
// scene with a clear) is renderer stage R1 (vita/docs/RENDERER_PLAN.md).
#pragma once
#include <stdint.h>

#define VITA_SCREEN_W       960
#define VITA_SCREEN_H       544
#define VITA_DISPLAY_BUFS   3       // triple buffering: GPU, display and CPU never wait on one buffer

struct vita_gxm_info
{
    int     cdram_bytes;    // CDRAM used by display buffers
    int     vblanks;        // vblanks per frame: 1 = 60 FPS cap, 2 = 30 FPS cap
};

// fps_cap must be 30 or 60 (locked cap; anything else is refused).
bool vita_gxm_init      ( int fps_cap, vita_gxm_info& out );
void vita_gxm_shutdown  ( void );

// Dev capture: waits for the GPU to finish the frame last presented, then writes
// it to Path as raw 960x544 R,G,B,A bytes (2 MiB). Returns the microseconds it
// took, or -1 on a write error.
int vita_gxm_capture( const char* Path );

// Dev: the pixels of the frame last presented (A8B8G8R8, stride VITA_SCREEN_W),
// after waiting for the GPU to finish it. NULL before the GPU path is up.
const uint32_t* vita_gxm_last_frame_pixels( void );

// Back buffer the CPU may write this frame (A8B8G8R8, stride VITA_SCREEN_W).
uint32_t* vita_gxm_back_buffer( void );

// Queue the back buffer for display. The display callback waits the vblanks
// that make the cap, so the frame rate is locked rather than free-running.
// CPU path (the test app): the CPU wrote the back buffer, no GPU scene.
void vita_gxm_present   ( void );

//------------------------------------------------------------------------------
// GPU path (the game, renderer stage R1 onward): each frame is one GXM scene
// on the back buffer, begun with a clear and ended by vita_gxm_end_frame,
// which queues it for display like vita_gxm_present.
//------------------------------------------------------------------------------
#include <psp2/gxm.h>

struct vita_gxm_gpu_info
{
    int     lpddr_bytes;    // GPU-mapped main memory: ring buffers, patcher, depth, clear mesh
};

// After vita_gxm_init: context, render target, depth buffer, shader patcher and
// the clear shaders (vita_shader). False if any of them fails (logged).
// Anti-aliasing for the screen render target: 0 (off), 2 or 4 samples per
// pixel, resolved to the 960x544 display buffer as each tile is written
// (SCE_GXM_COLOR_SURFACE_SCALE_MSAA_DOWNSCALE, as vitaGL's gxm.c does). Set
// before vita_gxm_init_gpu. Every fragment program must be patched with
// vita_gxm_msaa(), the mode the render target was created with.
void                  vita_gxm_set_msaa( int samples );

// Locked frame rate, 30 or 60, any time: the display thread reads it at each flip.
void                  vita_gxm_set_fps_cap( int fps_cap );
SceGxmMultisampleMode vita_gxm_msaa    ( void );

bool vita_gxm_init_gpu  ( vita_gxm_gpu_info& out );

// Begin the scene on the back buffer and clear it to abgr (0xAABBGGRR: R in
// the low byte, the framebuffer's order). Depth starts at its background (1.0).
void vita_gxm_begin_frame( uint32_t abgr );

// 1: the frame's display scene opens at its first draw (default), 0: at the frame's start,
// 2: A/B, switched at each vita_gxm_gpu_log_scenes.
void vita_gxm_set_late_screen( int mode );
// End the scene and queue the buffer for display.
void vita_gxm_end_frame ( void );

// Render-to-texture (R7). A target is a linear A8B8G8R8 surface in memory the
// game samples as a texture (vita_vram). target_begin ends the open scene and
// starts one on the target, cleared to clear_abgr; target_end goes back to the
// display buffer, whose colour carries over. Its depth and stencil carry over
// only with load_depth in a frame that stores them: keep_depth_request asks for
// that from the next frame on, keep_depth_active says whether this one does.
struct vita_gxm_target;
vita_gxm_target* vita_gxm_target_create( void* color, int w, int h, bool depth, const char* what );
// before_screen: the target does not read the frame, so it may come before the frame's first
// display scene (see vita_gxm_set_late_screen).
void  vita_gxm_target_begin      ( vita_gxm_target* t, uint32_t clear_abgr, bool before_screen = false );
void  vita_gxm_target_fill_alpha ( uint8_t a );     // the open target's alpha channel only
void  vita_gxm_target_end        ( bool load_depth );
bool  vita_gxm_in_target         ( void );
void  vita_gxm_surface_size      ( int* w, int* h ); // the surface draws land on now
void  vita_gxm_keep_depth_request( void );
bool  vita_gxm_keep_depth_active ( void );
void  vita_gxm_keep_depth_next   ( void );         // for the next frame only (request: the next two)
void* vita_gxm_display_buffer    ( void );          // back buffer being drawn (stride VITA_SCREEN_W)
// Textured quad on the open surface: dst = x0,y0,x1,y1 in its pixels, uv =
// u0,v0,u1,v1; off = two uv offsets, the average of 4 taps (+-xy, +-zw); NULL = a copy.
void  vita_gxm_blit( const SceGxmTexture* src, const float dst[4], const float uv[4], const float off[4] );

// Sniper scope (R7c): a quad of the blurred frame (uv1) where the mask (uv0)
// has alpha (mask NULL: everywhere), colour times scale, marking stencil 1.
// scope_mask( true ): later draws land only there; ( false ): back to normal.
bool  vita_gxm_scope_ready( void );
void  vita_gxm_scope_quad ( const SceGxmTexture* mask, const SceGxmTexture* blur, const float dst[4],
                            const float uv0[4], const float uv1[4], float scale );
void  vita_gxm_scope_mask ( bool outside_only );

// Post effects (R8d): src * scale over dst (pixels of the open surface), through the
// scope program with another blend, so no new shader. skip_alpha0: drop pixels where
// src has alpha 0 (Xbox D3DTALPHAKILL).
enum vita_post_blend
{
    VITA_POST_COPY,             // replace, alpha 1
    VITA_POST_ADD,              // add to the colour, alpha kept
    VITA_POST_ADD_UNMASKED,     // add * (1 - destination alpha), alpha kept
    VITA_POST_MUL,              // multiply the colour, alpha kept
    VITA_POST_BLENDS
};
bool  vita_gxm_post_ready    ( void );
void  vita_gxm_post_quad     ( const SceGxmTexture* src, const float dst[4], const float uv[4], float scale,
                               bool skip_alpha0, vita_post_blend blend );
// src over dst by src's alpha (blit program). depth >= 0: only where the scene's depth is at
// least that far (needs the depth kept across the split); < 0: everywhere.
void  vita_gxm_blend_quad    ( const SceGxmTexture* src, const float dst[4], const float uv[4], float depth );
// As target_end, for the frame's last split: the depth is not stored again (later splits lose it).
void  vita_gxm_target_end_last( bool load_depth );

// Full-screen quads that read their image once per pixel (blend_quad reads it four times,
// post_quad twice). The program is compiled in the background during play, never at boot:
// fast_ready asks for it and is false until it is there.
enum vita_fast_program
{
    VITA_FAST_OVER,             // vita_gxm_blend_quad
    VITA_FAST_ADD,              // VITA_POST_ADD, scale 1
    VITA_FAST_ADD_UNMASKED,     // VITA_POST_ADD_UNMASKED, scale 1
    VITA_FAST_LAYER,            // colour + frame * alpha: a layer whose alpha is what shows through
    VITA_FAST_PROGRAMS
};
bool  vita_gxm_fast_ready    ( void );
// Where the screen's depth buffer is: 0 main memory, 1 video memory (default), 2 test: 32 frames each. Before vita_gxm_init.
void  vita_gxm_set_depth_vram( int mode );
// Low resolution sprites (SpriteLowRes): a half size layer with 4 samples per pixel, tested against
// the frame's own depth buffer, which has as many samples. In the render thread's jobs only.
// begin: ends the screen's scene; needs vita_gxm_keep_depth_active and ready. False: nothing changed for
// the caller, draw on the screen. end: back to the screen with its depth, the layer drawn over it.
#define VITA_LOWRES_W 480
#define VITA_LOWRES_H 272
bool  vita_gxm_lowres_init   ( void* color );      // W * H * 4 bytes the GPU can write and read; once
bool  vita_gxm_lowres_ready  ( void );
bool  vita_gxm_lowres_begin  ( void );
void  vita_gxm_lowres_end    ( void );
void  vita_gxm_fast_quad     ( vita_fast_program p, const SceGxmTexture* src, const float dst[4], const float uv[4], float depth );
// Every finished frame: (colour - floor / 255) times gain (0..2). Gain 1 and floor 0: no pass.
void  vita_gxm_set_brightness( float gain, unsigned floor );

SceGxmContext*       vita_gxm_context( void );
// Bump after changing programs, textures, streams, viewport, cull or depth state on the
// context: vita_d3d.cpp skips state it already set, and sends it all again after a bump.
extern uint32_t      vita_gxm_state_epoch;
SceGxmShaderPatcher* vita_gxm_patcher( void );
// The clear's fragment program: reads no vertex output, so it goes with any vertex program.
SceGxmFragmentProgram* vita_gxm_clear_program( void );

// GPU-mapped main memory (uncached LPDDR), for meshes and uniform data the GPU
// reads. size is rounded up to 4 KiB. NULL on failure (logged).
void* vita_gxm_alloc_lpddr( unsigned size, const char* what );

// GPU-mapped CDRAM (VMEM), for textures. size is rounded up to 256 KiB, the
// CDRAM block unit. NULL on failure (logged [VMEM-bound]).
void* vita_gxm_alloc_cdram( unsigned size, const char* what );

// Frames are numbered from 1. vita_gxm_frame_number() is the frame being
// built; the GPU writes a frame's number to a notification when it has
// finished that frame's fragment work. Per-frame buffers the GPU reads (the
// draw layer's vertex ring) wait on that before the CPU reuses them.
uint32_t vita_gxm_frame_number   ( void );
uint32_t vita_gxm_frames_done    ( void );
// Wait until the GPU has finished frame n. Returns the microseconds waited.
uint32_t vita_gxm_wait_frame_done( uint32_t n );

// GPU time per frame: from sceGxmEndScene to the frame's done notification,
// seen by a polling thread every 200 us. It includes any wait behind the
// previous frame still on the GPU, so it is the GPU's share of the frame when
// the GPU is the bottleneck. Averages and maximum since the last call, then
// resets; frames = 0 when none finished.
void vita_gxm_gpu_times( uint32_t* avg_us, uint32_t* max_us, uint32_t* frames );

// GPU time spent on scenes since the last call, without queueing or idle gaps.
void vita_gxm_gpu_busy( uint32_t* sum_us, uint32_t* scenes );
uint32_t vita_gxm_gpu_busy_total( void );       // us ever, never reset

#if !defined(X_RETAIL)
// Dev: GPU cost of single frames, and how much of the screen the raw-mode effects covered in them.
struct vita_gpu_frame
{
    uint32_t    frame, frames, busy_us;     // frames: summed up in here (1 for a single frame)
    uint32_t    pass_n[5], vertex_us[5], pixel_us[5];   // shadow | small targets | distortion | screen before a target | last pass
    uint32_t    cover[6];                   // 1/1000 screens: VITA_COVER_*
    uint32_t    sprites;
};
enum { VITA_COVER_NORMAL, VITA_COVER_ADD, VITA_COVER_SUB,   // sprites by blend
       VITA_COVER_FAINT,                    // sprites with alpha under 4 of 255; not in the others if SkipFaint
       VITA_COVER_BIG,                      // ... of these: sprites over 1/8 of the screen each
       VITA_COVER_DECAL };                  // decal triangles
void vita_gxm_cover        ( int what, uint32_t milliscreens, uint32_t sprites );   // from the jobs
extern bool vita_gxm_every_frame;                       // test: costly_frame gives every frame
bool vita_gxm_costly_frame ( vita_gpu_frame* out );     // the next one over 20 ms; game thread
void vita_gxm_mark_pain    ( void );                    // this frame has the pain blur; from the jobs
void vita_gxm_frame_classes( vita_gpu_frame out[4] );   // sums up to 17 ms | 17 to 22 | over 22 | pain blur (in one of
                                                        // the others too), then starts over
#endif

// Logs the GPU time of each kind of scene since the last call, vertex and pixel work apart.
// The two overlap (one scene's vertices run during another's pixels): don't add them up.
void vita_gxm_gpu_log_scenes( uint32_t frames );
uint32_t vita_gxm_gpu_log_count( void );        // reports so far: an A/B switched on it fills whole reports
