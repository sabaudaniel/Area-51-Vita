#ifndef TEXTURE_HPP
#define TEXTURE_HPP

//=========================================================================
// INCLUDES
//=========================================================================

#include "ResourceMgr/ResourceMgr.hpp"
#include "x_files.hpp"
#include "x_bitmap.hpp"

#if defined(TARGET_XBOX) && !defined(TARGET_VITA)   // TARGET_VITA: TODO(vita R2): Vita texture handles
#include "Entropy/Xbox/TextureMgr.hpp"
#endif

//=========================================================================
// CLASS
//=========================================================================

class texture
{
public:

    texture( void );

    static void GetStats( s32* pNumTextureLoaded, s32* pTextureMemorySize );

    typedef rhandle<texture> handle;

    xbitmap m_Bitmap;

    friend struct texture_loader;
};

//=========================================================================

class cubemap
{
public:
    cubemap( void );

    enum sides
    {
        TOP = 0,
        BOTTOM,
        FRONT,
        BACK,
        LEFT,
        RIGHT
    };

    typedef rhandle<cubemap> handle;

#if defined(TARGET_XBOX) && !defined(TARGET_VITA)   // TARGET_VITA: TODO(vita R2): Vita texture handles
    texture_factory::cube_handle m_hTexture;
#else
    void* m_hTexture;
#endif

    xbitmap m_Bitmap[6];

    friend struct cubemap_loader;
};

//=========================================================================
// END
//=========================================================================
#endif

