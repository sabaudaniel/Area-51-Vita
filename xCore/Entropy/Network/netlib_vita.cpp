//==============================================================================
//  netlib_vita.cpp -- network system layer (e_Network.hpp, netsocket.hpp)
//
//  Multiplayer is out of scope for the Vita port: no network interface, no
//  sockets. The engine's network code is linked (single player runs through
//  the same game manager) and sees a machine that is never connected.
//==============================================================================

#include "x_files.hpp"
#include "e_Network.hpp"

void sys_net_Init( void ) { }
void sys_net_Kill( void ) { }

void net_ActivateConfig( xbool on ) { (void)on; }

void net_GetInterfaceInfo( s32 ID, interface_info& Info )
{
    (void)ID;
    x_memset( &Info, 0, sizeof(Info) );
    Info.IsAvailable = FALSE;           // never connected
}

xbool sys_net_Receive( net_socket& Local, net_address& Remote, void* pBuffer, s32& BufferSize )
{
    (void)Local; (void)Remote; (void)pBuffer;
    BufferSize = 0;
    return FALSE;
}

void sys_net_Send( net_socket& Local, const net_address& Remote, const void* pBuffer, s32 BufferSize )
{
    (void)Local; (void)Remote; (void)pBuffer; (void)BufferSize;
}

void net_socket::Close( void ) { }
