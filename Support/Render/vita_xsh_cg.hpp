//==============================================================================
//
//  vita_xsh_cg.hpp -- Xbox shader assembly (xvs.1.1 / xps.1.1) to Cg
//
//  The Xbox builds every shader by stitching assembly fragments
//  (Apps/GameApp/media/*.vsh, *.psh) in shader_mgr.inl. The Vita stitches the
//  same fragments the same way (vita_shader_mgr.cpp) and translates the result
//  here, instruction by instruction, into a Cg program for the console's own
//  compiler. One translator instead of 74 hand ports keeps the maths exactly
//  the Xbox's (vita/docs/RENDERER_PLAN.md, R3).
//
//  No game headers: the translator builds and is tested on a PC as well
//  (vita/scripts/test_xsh_cg.sh).
//
//==============================================================================
#ifndef VITA_XSH_CG_HPP
#define VITA_XSH_CG_HPP

struct xsh_cg_options
{
    // Vertex: v3 is a D3DCOLOR stream (rigid geometry, stream 1). Its bytes are
    // B,G,R,A; read as U8N x4 they arrive as (b,g,r,a), so the program swaps
    // them back to the (r,g,b,a) Direct3D gives the shader.
    int         bgra_v3;

    // Pixel: bit n set means texture stage n holds a cube map (texCUBE);
    // otherwise the stage is 2D and sampled projectively (tex2Dproj), as the
    // NV2A does with the q coordinate the vertex program writes (1 by default).
    unsigned    cube_stages;

    // Vertex: components each stream element supplies for v0..v3 (1-4; 0
    // means 4). The program declares that width and fills the rest as Direct3D
    // does, (x, 0, 0, 1), so nothing depends on what GXM puts in components an
    // attribute does not have. Rigid: 3 (FLOAT3), 4 (normal), 2 (FLOAT2), 4.
    int         v_size[4];

    // Pixel: Direct3D state with no GXM equivalent, done with discard.
    //   alpha_test   ALPHATESTENABLE with ALPHAFUNC GREATER, ALPHAREF 4 (the
    //                only alpha test the game sets): the fragment is dropped
    //                unless its final alpha is above 4/255.
    //   kill_stages  bit n: D3DTSS_ALPHAKILL on stage n; the fragment is
    //                dropped when that stage's texel alpha is 0.
    int         alpha_test;
    unsigned    kill_stages;

    // Pixel: the blend uses Direct3D's constant alpha (D3DBLEND_CONSTANTALPHA,
    // fading opaque objects), which GXM lacks. The output alpha is replaced,
    // after the alpha test, by uniform xBlendConst.w, and the blend uses source
    // alpha instead. The game writes only RGB in that case, so the replaced
    // alpha reaches nothing else.
    int         const_alpha;

    // Point lights per pixel (rigid geometry). The Xbox lights a separate map
    // (VS0020 + PS0032) and multiplies the texture by it; the same sum fits in
    // the one pass here, before the material reads v0.
    //   vertex: passes the local position on as TEXCOORD4
    //   pixel:  v0.rgb = saturate(v0.rgb + sum of colour * saturate(1 - d/R)),
    //           c16..c18 = local position, 1/R; c19..c21 = colour
    // The value is the number of lights the pixel program works out, 1 or 3.
    int         point_lights;
};

// Translate one stitched program. pixel: 0 = vertex (xvs.1.1), 1 = pixel
// (xps.1.1). Writes a complete Cg program with entry point "main" to out.
// Returns its length, or -1 with a message in err (line and text of the
// instruction that could not be translated).
//
// Interface of the programs written:
//   vertex inputs   v0..v3 (float4, only those read)
//   constants       c<n> and c_m<n> for Xbox c<n> / c-<n>, one uniform each,
//                   only those read; with relative addressing (c[a0.x+n]),
//                   c0..c95 are the one array c_rel[96]
//   vertex outputs  POSITION, COLOR0, COLOR1, TEXCOORD0..3 (always all),
//                   TEXCOORD4 with point_lights
//   pixel inputs    COLOR0, COLOR1, TEXCOORD0..3 (only those read)
//   samplers        s0..s3 on TEXUNIT0..3 (only stages sampled)
int xsh_to_cg( const char* src, int pixel, const xsh_cg_options* opt,
               char* out, int out_size, char* err, int err_size );

#endif
