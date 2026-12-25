//==============================================================================
//  vita_VertexMgr.cpp -- Vita vert_factory (see vita_private.hpp).
//==============================================================================
#include "x_files.hpp"
#include "vita_private.hpp"

vert_factory    g_VertFactory;
heap::basic     vert_factory::m_Allocator;

//==============================================================================

vert_factory::handle vert_factory::Create( const char* pResourceName, u32 nBytes, void* pRaw )
{
    (void)pResourceName;
    ASSERT( nBytes );

    handle Handle  = new buffer;
    Handle->m_Ptr  = (u8*)x_malloc( nBytes );
    ASSERT( Handle->m_Ptr );
    Handle->m_Len  = nBytes;
    if( pRaw )
        x_memcpy( Handle->m_Ptr, pRaw, nBytes );

    m_Allocator.m_Used += nBytes;
    return Handle;
}

//==============================================================================

vert_factory::buffer::~buffer( void )
{
    if( m_Ptr )
    {
        vert_factory::m_Allocator.m_Used -= m_Len;
        x_free( m_Ptr );
    }
}

//==============================================================================

void vert_factory::Init( void ) {}
void vert_factory::Kill( void ) {}
