//==============================================================================
//  x_bitmap_dxtc_vita.cpp -- single-pixel DXT1/3/5 reads for xbitmap::GetPixelColor
//
//  x_bitmap_dxtc.cpp does these reads through the DXT library (3rdParty/
//  DXTLibrary), which stays out of this repo, so the Vita decodes the block
//  itself. Format: S3TC as in the DirectX 8 SDK ("Compressed Texture Formats")
//  and the EXT_texture_compression_s3tc extension spec.
//==============================================================================

#if defined(TARGET_VITA)

#include "../x_bitmap.hpp"
#include "../x_color.hpp"

//------------------------------------------------------------------------------
// Address of the 4x4 block holding pixel (X,Y) of a mip level.
static const u8* dxt_Block( const xbitmap* pBmp, s32 X, s32 Y, s32 Mip, s32 BlockBytes )
{
    s32 BlocksAcross = (pBmp->GetWidth( Mip ) + 3) / 4;
    return (const u8*)pBmp->GetPixelData( Mip ) + ((Y / 4) * BlocksAcross + (X / 4)) * BlockBytes;
}

//------------------------------------------------------------------------------
// Colour half of a block: two RGB565 end points and 2-bit indices.
// bThreeColour: DXT1 with c0 <= c1 has 3 colours plus transparent black.
static xcolor dxt_Colour( const u8* pB, s32 Pixel, xbool bThreeColour )
{
    u32 c0 = pB[0] | (pB[1] << 8);
    u32 c1 = pB[2] | (pB[3] << 8);
    u32 Bits = pB[4] | (pB[5] << 8) | (pB[6] << 16) | ((u32)pB[7] << 24);
    s32 Index = (Bits >> (Pixel * 2)) & 3;

    // RGB565 to 8 bits, low bits filled from the high ones
    s32 r0 = ((c0 >> 11) & 31) * 255 / 31, g0 = ((c0 >> 5) & 63) * 255 / 63, b0 = (c0 & 31) * 255 / 31;
    s32 r1 = ((c1 >> 11) & 31) * 255 / 31, g1 = ((c1 >> 5) & 63) * 255 / 63, b1 = (c1 & 31) * 255 / 31;

    if( bThreeColour && (c0 <= c1) )
    {
        switch( Index )
        {
            case 0:  return xcolor( (u8)r0, (u8)g0, (u8)b0, 255 );
            case 1:  return xcolor( (u8)r1, (u8)g1, (u8)b1, 255 );
            case 2:  return xcolor( (u8)((r0 + r1) / 2), (u8)((g0 + g1) / 2), (u8)((b0 + b1) / 2), 255 );
            default: return xcolor( 0, 0, 0, 0 );
        }
    }
    switch( Index )
    {
        case 0:  return xcolor( (u8)r0, (u8)g0, (u8)b0, 255 );
        case 1:  return xcolor( (u8)r1, (u8)g1, (u8)b1, 255 );
        case 2:  return xcolor( (u8)((2 * r0 + r1) / 3), (u8)((2 * g0 + g1) / 3), (u8)((2 * b0 + b1) / 3), 255 );
        default: return xcolor( (u8)((r0 + 2 * r1) / 3), (u8)((g0 + 2 * g1) / 3), (u8)((b0 + 2 * b1) / 3), 255 );
    }
}

//------------------------------------------------------------------------------

xcolor ReadPixelColorDXT1( const xbitmap* pBmp, s32 X, s32 Y, s32 Mip )
{
    const u8* pB = dxt_Block( pBmp, X, Y, Mip, 8 );
    return dxt_Colour( pB, (Y % 4) * 4 + (X % 4), TRUE );
}

//------------------------------------------------------------------------------
// DXT3: 64 bits of explicit 4-bit alpha, then a 4-colour block.
xcolor ReadPixelColorDXT3( const xbitmap* pBmp, s32 X, s32 Y, s32 Mip )
{
    const u8* pB    = dxt_Block( pBmp, X, Y, Mip, 16 );
    s32       Pixel = (Y % 4) * 4 + (X % 4);
    xcolor    C     = dxt_Colour( pB + 8, Pixel, FALSE );
    s32       A4    = (pB[Pixel / 2] >> ((Pixel & 1) * 4)) & 15;
    C.A = (u8)(A4 * 17);                                    // 0..15 to 0..255
    return C;
}

//------------------------------------------------------------------------------
// DXT5: two 8-bit alpha end points and 3-bit indices, then a 4-colour block.
xcolor ReadPixelColorDXT5( const xbitmap* pBmp, s32 X, s32 Y, s32 Mip )
{
    const u8* pB    = dxt_Block( pBmp, X, Y, Mip, 16 );
    s32       Pixel = (Y % 4) * 4 + (X % 4);
    xcolor    C     = dxt_Colour( pB + 8, Pixel, FALSE );

    s32 a0 = pB[0];
    s32 a1 = pB[1];
    s32 Bit   = Pixel * 3;                                  // 48 index bits in pB[2..7]
    s32 Byte  = 2 + Bit / 8;
    u32 Pair  = pB[Byte] | ((Byte + 1 < 8) ? (pB[Byte + 1] << 8) : 0);
    s32 Index = (Pair >> (Bit % 8)) & 7;

    s32 A;
    if( Index == 0 )      A = a0;
    else if( Index == 1 ) A = a1;
    else if( a0 > a1 )    A = ((8 - Index) * a0 + (Index - 1) * a1) / 7;   // 6 in between
    else if( Index < 6 )  A = ((6 - Index) * a0 + (Index - 1) * a1) / 5;   // 4 in between
    else                  A = (Index == 6) ? 0 : 255;
    C.A = (u8)A;
    return C;
}

#endif // TARGET_VITA
