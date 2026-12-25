//=============================================================================
//
//  Vita Specific Routines (the Xbox has main_xbox.inl, the PS2 main_ps2.inl)
//
//=============================================================================

#define PLATFORM_PATH  "XBOX"           // the Vita runs the Xbox data: archive paths are ...\RELEASE\XBOX\...

#include "Menu/DebugMenu2.hpp"

//=============================================================================
//  GLOBALS
//=============================================================================

xbool g_DumpLoadMap = FALSE;

//=============================================================================

void InitRenderPlatform( void )
{
    CONTEXT( "InitRenderPlatform" );

    eng_SetViewport( g_View );
}

//=============================================================================

xbool HandleInputPlatform( f32 DeltaTime )
{
    // The debug free camera is handled by main.cpp's PS2 pad code on the Vita.
    (void)DeltaTime;
    return( TRUE );
}

//=============================================================================

void PrintStatsPlatform( void )
{
    CONTEXT( "PrintStatsPlatform" );
}

//=============================================================================

void EndRenderPlatform( void )
{
    CONTEXT( "EndRenderPlatform" );
}
