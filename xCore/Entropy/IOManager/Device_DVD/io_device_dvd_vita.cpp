//==============================================================================
//
//  io_device_dvd_vita.cpp
//
//  The Vita's "DVD" device: the game's DFS archives on the memory card, read
//  with sceIo. Modelled on the PC device (io_device_dvd_pc.cpp), which reads
//  the same archives from a folder with stdio.
//
//  Reads are synchronous and complete in the io_mgr dispatcher thread, as on
//  the PC: the dispatcher already runs the request queue off the game thread,
//  so the game never blocks on the card.
//
//==============================================================================

#include "x_target.hpp"

#if !defined(TARGET_VITA)
#error This is not for this target platform. Check dependancy rules.
#endif

#include "../io_mgr.hpp"
#include "../io_filesystem.hpp"
#include "x_memory.hpp"
#include "x_math.hpp"
#include "io_device_dvd.hpp"

#include <psp2/io/fcntl.h>

//==============================================================================
//  Defines
//==============================================================================

// Where the game data lives on the card (see vita/README.md).
#define VITA_DATA_PREFIX    "ux0:data/area51/game/"

// Reads are split into pieces of this size, each a separate card request.
// Upstream's 32 KB (sized for a DVD drive) gave 6.5 MiB/s on the card in run 6:
// the per-request cost dominated. 256 KB costs 224 KB more RAM.
#define CDROM_CACHE_SIZE    (256*1024)
#define CDROM_NUM_FILES     (32)
#define CDROM_INFO_SIZE     (32)
#define CDROM_CACHE         ((void*)s_CdromCache)
#define CDROM_FILES         ((void*)s_CdromFiles)
#define CDROM_BUFFER_ALIGN  (64)    // Cortex-A9 cache line is 32 bytes; 64 suits NEON copies too
#define CDROM_OFFSET_ALIGN  (4)
#define CDROM_LENGTH_ALIGN  (32)

//==============================================================================
//  Device data
//==============================================================================

static char           s_CdromCache[ CDROM_CACHE_SIZE ] __attribute__((aligned(CDROM_BUFFER_ALIGN)));
static io_device_file s_CdromFiles[ CDROM_NUM_FILES ];

io_device::device_data s_DeviceData =
{
    "Vita card",        // Name
    TRUE,               // IsSupported
    TRUE,               // IsReadable
    FALSE,              // IsWriteable
    CDROM_CACHE_SIZE,   // CacheSize
    CDROM_BUFFER_ALIGN, // BufferAlign
    CDROM_OFFSET_ALIGN, // OffsetAlign
    CDROM_LENGTH_ALIGN, // LengthAlign
    CDROM_NUM_FILES,    // NumFiles
    CDROM_INFO_SIZE,    // InfoSize
    CDROM_CACHE,        // pCache
    CDROM_FILES         // pFilesBuffer
};

//==============================================================================

static void ReadCallback( xbool Success )
{
    g_IODeviceDVD.EnterCallback();
    ProcessEndOfRequest( &g_IODeviceDVD, Success ? io_request::COMPLETED : io_request::FAILED );
    g_IODeviceDVD.LeaveCallback();
}

//==============================================================================
//  Engine paths use '\' (Xbox and PC); sceIo wants '/'. Repeated separators
//  collapse to one, as on the other platforms.

void io_device_dvd::CleanFilename( char* pClean, const char* pFilename )
{
    ASSERT( x_strlen(pFilename) + x_strlen(m_Prefix) < IO_DEVICE_FILENAME_LIMIT );

    x_strcpy( pClean, m_Prefix );
    pClean += x_strlen( pClean );

    while( *pFilename )
    {
        if( (*pFilename == '\\') || (*pFilename == '/') )
        {
            *pClean++ = '/';
            pFilename++;
            while( *pFilename && ((*pFilename == '\\') || (*pFilename == '/')) )
                pFilename++;
        }
        else
        {
            *pClean++ = *pFilename++;
        }
    }
    *pClean = 0;
}

//==============================================================================

void io_device_dvd::Init( void )
{
    io_device::Init();
    x_strcpy( m_Prefix, VITA_DATA_PREFIX );
}

//==============================================================================

void io_device_dvd::Kill( void )
{
    io_device::Kill();
}

//==============================================================================

io_device::device_data* io_device_dvd::GetDeviceData( void )
{
    return &s_DeviceData;
}

//==============================================================================
//  The button icons come with the VPK; everything else is on the card.

static const char* IconArchive( const char* pFilename )
{
    if( x_stricmp( pFilename, "VITA.DFS" ) == 0 )   return "app0:VITA.DFS";
    if( x_stricmp( pFilename, "VITA.000" ) == 0 )   return "app0:VITA.000";
    return NULL;
}

//==============================================================================
//  The card's FAT filesystem ignores case, so the engine's upper-case archive
//  names match whatever case the files were copied with.

xbool io_device_dvd::PhysicalOpen( const char* pFilename, io_device_file* pFile, open_flags OpenFlags )
{
    (void)OpenFlags;
    char CleanFile[IO_DEVICE_FILENAME_LIMIT];
    CleanFilename( CleanFile, pFilename );

    const char* pIcons = IconArchive( pFilename );
    SceUID fd = sceIoOpen( pIcons ? pIcons : CleanFile, SCE_O_RDONLY, 0 );
    if( fd < 0 )
        return FALSE;

    pFile->Handle = (void*)fd;
    pFile->Length = (s32)sceIoLseek( fd, 0, SCE_SEEK_END );
    return TRUE;
}

//==============================================================================
//  sceIoPread reads at an offset without a separate seek, so concurrent reads
//  on one handle cannot race on the file position.

xbool io_device_dvd::PhysicalRead( io_device_file* pFile, void* pBuffer, s32 Length, s32 Offset, s32 AddressSpace )
{
    (void)AddressSpace;
    LogPhysRead( pFile, Length, Offset );

    s32 Read = sceIoPread( (SceUID)(s32)pFile->Handle, pBuffer, Length, Offset );
    xbool Success = (Read == Length);
    ReadCallback( Success );
    return Success;
}

//==============================================================================

xbool io_device_dvd::PhysicalWrite( io_device_file* pFile, void* pBuffer, s32 Length, s32 Offset, s32 AddressSpace )
{
    (void)pFile; (void)pBuffer; (void)Length; (void)Offset; (void)AddressSpace;
    ASSERT( 0 );    // read-only device
    return FALSE;
}

//==============================================================================

void io_device_dvd::PhysicalClose( io_device_file* pFile )
{
    sceIoClose( (SceUID)(s32)pFile->Handle );
}
