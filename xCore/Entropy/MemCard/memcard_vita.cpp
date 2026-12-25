//==============================================================================
//  memcard_vita.cpp -- save storage backend (memcard_hardware, e_Memcard.hpp)
//
//  A port of memcard_xbox.cpp (decided 2026-12-21). The Xbox kept each save
//  (the settings, each profile) as a "save game" directory on its hard disk;
//  here each is a directory under ux0:data/area51/save/, read and written
//  with sceIo on a dispatcher thread, as the Xbox did, so the menus poll the
//  same way and a write never stalls a frame.
//
//  Differences from the Xbox, each on purpose:
//    - Directory names: a save's name can hold characters the card's file
//      system refuses, so on disk every byte outside [A-Za-z0-9 _.-] is
//      written as %XX and decoded again when listing.
//    - Whole-file writes truncate. The Xbox opened with OPEN_ALWAYS and no
//      truncation, so a shorter rewrite kept the old file's tail and the next
//      read failed its exact-size check.
//    - Delete file / create file / format / repair complete without error;
//      the Xbox's were BREAKs, never reached by its flow.
//    - The dispatcher stack is 32 KiB: on the Vita, 8 KiB threads crashed
//      on a formatted log line (audio, 2026-12-21).
//==============================================================================

#include "x_files.hpp"
#include "e_Memcard.hpp"

#include <stdio.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/io/dirent.h>
#include <psp2/io/devctl.h>
#include <psp2/rtc.h>

//=================================== Locals ===================================

#define SAVE_ROOT           "ux0:data/area51/save/"
#define MAX_MESSAGES        6
#define DISPATCHER_STACK    (32 * 1024)
#define PATH_BYTES          256

enum memcard_message
{
    MSG_INITIATE = 0,
    MSG_PROCESS,
    MSG_COMPLETE,
    MSG_ERROR,
};

static xbool                s_Initialized      = FALSE;
static xbool                s_DispatcherActive = FALSE;
static s32                  s_ErrCode          = 0;     // sceIo result of the failed step (< 0)
static char                 s_SaveDir[PATH_BYTES];      // the current save's directory, with a trailing '/'
static xarray<mc_file_info> s_FileInfo;

// sceIo errors (SCE_ERROR_ERRNO_*), for the error mapping below.
#define VITA_ENOENT     ((s32)0x80010002)
#define VITA_EACCES     ((s32)0x8001000D)
#define VITA_EEXIST     ((s32)0x80010011)
#define VITA_ENOSPC     ((s32)0x8001001C)

//============================== Path helpers ==================================

// A save's name to its directory name on the card (see the top).
static void EncodeName( const char* pName, char* pOut, s32 OutSize )
{
    static const char Hex[] = "0123456789ABCDEF";
    s32 n = 0;
    for( ; *pName && (n < OutSize - 4); pName++ )
    {
        u8 c = (u8)*pName;
        xbool bSafe = ((c >= 'A') && (c <= 'Z')) || ((c >= 'a') && (c <= 'z')) ||
                      ((c >= '0') && (c <= '9')) || (c == ' ') || (c == '_') ||
                      (c == '.') || (c == '-');
        if( bSafe )
        {
            pOut[n++] = (char)c;
        }
        else
        {
            pOut[n++] = '%';
            pOut[n++] = Hex[ c >> 4 ];
            pOut[n++] = Hex[ c & 15 ];
        }
    }
    pOut[n] = 0;
}

static s32 HexValue( char c )
{
    if( (c >= '0') && (c <= '9') ) return c - '0';
    if( (c >= 'A') && (c <= 'F') ) return c - 'A' + 10;
    if( (c >= 'a') && (c <= 'f') ) return c - 'a' + 10;
    return -1;
}

// The reverse of EncodeName, for the file list.
static void DecodeName( const char* pName, char* pOut, s32 OutSize )
{
    s32 n = 0;
    while( *pName && (n < OutSize - 1) )
    {
        if( (pName[0] == '%') && (HexValue( pName[1] ) >= 0) && (HexValue( pName[2] ) >= 0) )
        {
            pOut[n++] = (char)( HexValue( pName[1] ) * 16 + HexValue( pName[2] ) );
            pName += 3;
        }
        else
        {
            pOut[n++] = *pName++;
        }
    }
    pOut[n] = 0;
}

// The save directory for a save's name, with a trailing '/'.
static void SaveDirFor( const char* pName, char* pOut )
{
    char Encoded[128];
    EncodeName( pName, Encoded, sizeof(Encoded) );
    snprintf( pOut, PATH_BYTES, "%s%s/", SAVE_ROOT, Encoded );
}

// A file in the current save's directory.
static void FilePath( const char* pFileName, char* pOut )
{
    snprintf( pOut, PATH_BYTES, "%s%s", s_SaveDir, pFileName );
}

// SceDateTime (UTC, from sceIoGetstat) to the local tick eng_SplitDate expects.
static u64 ToDateStamp( const SceDateTime& Utc )
{
    SceRtcTick Tick, Local;
    if( sceRtcGetTick( &Utc, &Tick ) < 0 )
        return 0;
    if( sceRtcConvertUtcToLocalTime( &Tick, &Local ) < 0 )
        return Tick.tick;
    return Local.tick;
}

//================================= Dispatcher =================================

// As memcard_xbox.cpp ProcessInternalError, with sceIo's error codes.
static void ProcessInternalError( void )
{
    memcard_error State;

    switch( s_ErrCode )
    {
        case VITA_EACCES:   State = MEMCARD_ACCESS_DENIED;  break;
        case VITA_ENOENT:   State = MEMCARD_FILE_NOT_FOUND; break;
        case VITA_ENOSPC:   State = MEMCARD_FULL;           break;
        default:            State = MEMCARD_FATAL_ERROR;    break;
    }

    g_MemcardHardware.SetOperation( MEMCARD_OP_IDLE );
    g_MemcardHardware.SetState( State );
}

void MemcardDispatcher( void )
{
    ASSERT( !s_DispatcherActive );
    s_DispatcherActive = TRUE;

    while( x_GetCurrentThread()->IsActive() )
    {
        memcard_message Message = (memcard_message)((s32)g_MemcardHardware.m_pDispatcherMQ->Recv( MQ_BLOCK ));

        if( x_GetCurrentThread()->IsActive() == FALSE )
            break;

        switch( Message )
        {
            case MSG_INITIATE:
                g_MemcardHardware.SetState( MEMCARD_IN_PROGRESS );
                g_MemcardHardware.SetSubState( 0 );
                g_MemcardHardware.Process();
                break;

            case MSG_PROCESS:
                g_MemcardHardware.SetSubState( g_MemcardHardware.GetSubState() + 1 );
                g_MemcardHardware.Process();
                break;

            case MSG_COMPLETE:
                g_MemcardHardware.SetOperation( MEMCARD_OP_IDLE );
                g_MemcardHardware.SetState( MEMCARD_SUCCESS );
                break;

            case MSG_ERROR:
                ProcessInternalError();
                break;

            default:
                ASSERT( 0 );
        }
    }
}

//=============================== Class Functions ==============================

memcard_hardware::memcard_hardware ( void ) { m_Operation = MEMCARD_OP_IDLE; m_Error = MEMCARD_SUCCESS; }
memcard_hardware::~memcard_hardware( void ) { }

void memcard_hardware::Init( void )
{
    ASSERT( !s_Initialized );

    m_pDispatcherMQ    = new xmesgq( MAX_MESSAGES );
    m_Error            = MEMCARD_SUCCESS;
    m_Operation        = MEMCARD_OP_IDLE;
    m_RequestedCard    = NO_CARD;
    m_pRequestedBuffer = NULL;
    m_nRequestedBytes  = 0;
    m_RequestedOffset  = 0;
    m_MountedCard      = NO_CARD;
    m_SectorSize       = 0;
    m_FileLength       = -1;
    m_FilePosition     = 0;
    m_bIsFileListValid = FALSE;
    m_nFileCount       = 0;
    SetRootDir();

    s_FileInfo.Clear();
    s_SaveDir[0] = 0;

    // ux0:data/area51/ exists (the game data is there); the save root may not.
    s32 r = sceIoMkdir( "ux0:data/area51/save", 0777 );
    x_DebugMsg( "memcard: saves in %s (%s)\n", SAVE_ROOT,
                (r >= 0) ? "created" : ((r == VITA_EEXIST) ? "present" : "COULD NOT CREATE") );

    m_pThread = new xthread( MemcardDispatcher, "memcard_mgr dispatcher", DISPATCHER_STACK, 1 );

    s_Initialized = TRUE;
}

void memcard_hardware::Kill( void )
{
    ASSERT( s_Initialized );
    delete m_pThread;
    delete m_pDispatcherMQ;
    s_DispatcherActive = FALSE;
    s_FileInfo.Clear();
    s_FileInfo.FreeExtra();
    s_Initialized = FALSE;
}

void memcard_hardware::SendMessage( s32 Message )
{
    ASSERT( s_Initialized );
    s32 MessageStatus = m_pDispatcherMQ->Send( (void*)Message, MQ_NOBLOCK );
    ASSERT( MessageStatus );
    (void)MessageStatus;
}

void memcard_hardware::SetIOParams( const char* FileName, byte* pBuffer, s32 Offset, s32 nBytes )
{
    ASSERT( s_Initialized );
    if( FileName ) x_strsavecpy( m_pRequestedFileName, FileName, sizeof(m_pRequestedFileName) );
    else           m_pRequestedFileName[0] = 0;
    m_pRequestedBuffer = pBuffer;
    m_nRequestedBytes  = nBytes;
    m_RequestedOffset  = Offset;
}

// Files are read and written straight from the caller's buffer: no sector buffer.
void memcard_hardware::AllocIOBuffer( void ) { }
void memcard_hardware::FreeIOBuffer ( void ) { }

void memcard_hardware::SetOperation( memcard_op Operation )
{
    ASSERT( s_Initialized );
    m_Operation = Operation;
}

void memcard_hardware::InitiateOperation( void )
{
    ASSERT( s_Initialized );
    ASSERT( GetState() != MEMCARD_IN_PROGRESS );
    m_Error = MEMCARD_IN_PROGRESS;
    SendMessage( MSG_INITIATE );
}

s32 memcard_hardware::GetFileList( xarray<mc_file_info>& FileList )
{
    FileList.Clear();
    if( !m_bIsFileListValid )
        return 0;

    FileList.SetCapacity( m_nFileCount );
    for( s32 i = 0; i < m_nFileCount; i++ )
        FileList.Append() = s_FileInfo[i];
    return m_nFileCount;
}

void memcard_hardware::InvalidateFileList( void )
{
    m_bIsFileListValid = FALSE;
    m_nFileCount       = 0;
    s_FileInfo.Clear();
}

void memcard_hardware::Process( void )
{
    ASSERT( s_Initialized );
    switch( GetOperation() )
    {
        case MEMCARD_OP_MOUNT:              ProcessMount();         break;
        case MEMCARD_OP_UNMOUNT:            ProcessUnmount();       break;
        case MEMCARD_OP_READ_FILE:          ProcessReadFile();      break;
        case MEMCARD_OP_WRITE_FILE:         ProcessWriteFile();     break;
        case MEMCARD_OP_DELETE_FILE:        ProcessDeleteFile();    break;
        case MEMCARD_OP_FORMAT:             ProcessFormat();        break;
        case MEMCARD_OP_REPAIR:             ProcessRepair();        break;
        case MEMCARD_OP_READ_FILE_LIST:     ProcessReadFileList();  break;
        case MEMCARD_OP_PURGE_FILE_LIST:    ProcessPurgeFileList(); break;
        case MEMCARD_OP_GET_FILE_LENGTH:    ProcessGetFileLength(); break;
        case MEMCARD_OP_READ:               ProcessRead();          break;
        case MEMCARD_OP_WRITE:              ProcessWrite();         break;
        case MEMCARD_OP_CREATE_FILE:        ProcessCreateFile();    break;
        case MEMCARD_OP_CREATE_DIR:         ProcessCreateDir();     break;
        case MEMCARD_OP_SET_DIR:            ProcessSetDir();        break;
        case MEMCARD_OP_DELETE_DIR:         ProcessDeleteDir();     break;
        case MEMCARD_OP_IDLE:
        default:
            ASSERT( 0 );
            break;
    }
}

// Ends the current operation: success, or an error from the sceIo result.
static void Finish( s32 Result )
{
    if( Result >= 0 )
    {
        g_MemcardHardware.SendMessage( MSG_COMPLETE );
    }
    else
    {
        s_ErrCode = Result;
        g_MemcardHardware.SendMessage( MSG_ERROR );
    }
}

//--------------------------------- Directories --------------------------------

// Xbox XCreateSaveGame( OPEN_ALWAYS ): make the save's directory if needed.
void memcard_hardware::ProcessCreateDir( void )
{
    x_strcpy( m_pRequestedDirName, m_pRequestedFileName );
    SaveDirFor( m_pRequestedDirName, s_SaveDir );

    char Dir[PATH_BYTES];
    x_strcpy( Dir, s_SaveDir );
    Dir[ x_strlen( Dir ) - 1 ] = 0;                     // sceIoMkdir: no trailing '/'
    s32 r = sceIoMkdir( Dir, 0777 );
    if( r == VITA_EEXIST )
        r = 0;
    x_DebugMsg( "memcard: create save dir '%s': 0x%08X\n", m_pRequestedDirName, (u32)r );
    Finish( r );
}

// Xbox XCreateSaveGame( OPEN_EXISTING ): select the save's directory; an
// error if there is none.
void memcard_hardware::ProcessSetDir( void )
{
    x_strcpy( m_pRequestedDirName, m_pRequestedFileName );
    SaveDirFor( m_pRequestedDirName, s_SaveDir );

    SceIoStat Stat;
    s32 r = sceIoGetstat( s_SaveDir, &Stat );
    if( (r >= 0) && !SCE_S_ISDIR( Stat.st_mode ) )
        r = VITA_ENOENT;
    Finish( r );
}

// Xbox XDeleteSaveGame: the save's directory and every file in it.
void memcard_hardware::ProcessDeleteDir( void )
{
    x_strcpy( m_pRequestedDirName, m_pRequestedFileName );
    char Dir[PATH_BYTES];
    SaveDirFor( m_pRequestedDirName, Dir );

    SceUID d = sceIoDopen( Dir );
    if( d < 0 )
    {
        Finish( d );
        return;
    }
    SceIoDirent Entry;
    char        Path[PATH_BYTES];
    while( sceIoDread( d, &Entry ) > 0 )
    {
        if( SCE_S_ISDIR( Entry.d_stat.st_mode ) )
            continue;
        snprintf( Path, sizeof(Path), "%s%s", Dir, Entry.d_name );
        sceIoRemove( Path );
    }
    sceIoDclose( d );

    Dir[ x_strlen( Dir ) - 1 ] = 0;
    s32 r = sceIoRmdir( Dir );
    x_DebugMsg( "memcard: delete save dir '%s': 0x%08X\n", m_pRequestedDirName, (u32)r );
    Finish( r );
}

// The Xbox's built-in storage is always there: nothing to mount.
void memcard_hardware::ProcessMount  ( void ) { SendMessage( MSG_COMPLETE ); }
void memcard_hardware::ProcessUnmount( void ) { SendMessage( MSG_COMPLETE ); }

//------------------------------------ Files -----------------------------------

// The whole file; as the Xbox, an error unless it is exactly the size asked for.
void memcard_hardware::ProcessReadFile( void )
{
    char Path[PATH_BYTES];
    FilePath( m_pRequestedFileName, Path );

    SceUID f = sceIoOpen( Path, SCE_O_RDONLY, 0 );
    if( f < 0 )
    {
        x_DebugMsg( "memcard: read '%s': no file (0x%08X)\n", Path, (u32)f );
        Finish( f );
        return;
    }
    s32 Size = (s32)sceIoLseek( f, 0, SCE_SEEK_END );
    s32 r    = -1;
    if( Size == m_nRequestedBytes )
    {
        sceIoLseek( f, 0, SCE_SEEK_SET );
        r = sceIoRead( f, m_pRequestedBuffer, m_nRequestedBytes );
        r = (r == m_nRequestedBytes) ? 0 : ((r < 0) ? r : -1);
    }
    sceIoClose( f );
    x_DebugMsg( "memcard: read '%s': size %d, asked %d: 0x%08X\n", Path, Size, m_nRequestedBytes, (u32)r );
    Finish( r );
}

// The whole file, replacing what was there (see the top).
void memcard_hardware::ProcessWriteFile( void )
{
    char Path[PATH_BYTES];
    FilePath( m_pRequestedFileName, Path );

    SceUID f = sceIoOpen( Path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666 );
    if( f < 0 )
    {
        x_DebugMsg( "memcard: write '%s': could not open (0x%08X)\n", Path, (u32)f );
        Finish( f );
        return;
    }
    s32 r = sceIoWrite( f, m_pRequestedBuffer, m_nRequestedBytes );
    sceIoClose( f );
    r = (r == m_nRequestedBytes) ? 0 : ((r < 0) ? r : VITA_ENOSPC);
    x_DebugMsg( "memcard: wrote '%s', %d bytes: 0x%08X\n", Path, m_nRequestedBytes, (u32)r );
    Finish( r );
}

// Part of a file, at an offset (no truncation, as the Xbox).
void memcard_hardware::ProcessWrite( void )
{
    ASSERT( m_pRequestedBuffer );
    ASSERT( m_nRequestedBytes > 0 );
    ASSERT( m_RequestedOffset >= 0 );

    char Path[PATH_BYTES];
    FilePath( m_pRequestedFileName, Path );

    SceUID f = sceIoOpen( Path, SCE_O_WRONLY | SCE_O_CREAT, 0666 );
    if( f < 0 )
    {
        Finish( f );
        return;
    }
    sceIoLseek( f, m_RequestedOffset, SCE_SEEK_SET );
    s32 r = sceIoWrite( f, m_pRequestedBuffer, m_nRequestedBytes );
    sceIoClose( f );
    Finish( (r < 0) ? r : 0 );
}

// Part of a file, at an offset.
void memcard_hardware::ProcessRead( void )
{
    ASSERT( m_pRequestedBuffer );
    ASSERT( m_nRequestedBytes > 0 );
    ASSERT( m_RequestedOffset >= 0 );

    char Path[PATH_BYTES];
    FilePath( m_pRequestedFileName, Path );

    SceUID f = sceIoOpen( Path, SCE_O_RDONLY, 0 );
    if( f < 0 )
    {
        Finish( f );
        return;
    }
    sceIoLseek( f, m_RequestedOffset, SCE_SEEK_SET );
    s32 r = sceIoRead( f, m_pRequestedBuffer, m_nRequestedBytes );
    sceIoClose( f );
    Finish( (r < 0) ? r : 0 );
}

// As the Xbox (OPEN_ALWAYS): a missing file is created empty, length 0.
void memcard_hardware::ProcessGetFileLength( void )
{
    char Path[PATH_BYTES];
    FilePath( m_pRequestedFileName, Path );

    SceUID f = sceIoOpen( Path, SCE_O_RDONLY | SCE_O_CREAT, 0666 );
    if( f < 0 )
    {
        Finish( f );
        return;
    }
    s32 Size = (s32)sceIoLseek( f, 0, SCE_SEEK_END );
    sceIoClose( f );
    SetFileLength( (Size < 0) ? 0 : Size );
    Finish( 0 );
}

void memcard_hardware::ProcessDeleteFile( void )
{
    char Path[PATH_BYTES];
    FilePath( m_pRequestedFileName, Path );
    s32 r = sceIoRemove( Path );
    Finish( (r == VITA_ENOENT) ? 0 : r );
}

// Xbox: BREAK (never used by the game's flow). Done at once here.
void memcard_hardware::ProcessCreateFile( void ) { SendMessage( MSG_COMPLETE ); }
void memcard_hardware::ProcessFormat    ( void ) { SendMessage( MSG_COMPLETE ); }
void memcard_hardware::ProcessRepair    ( void ) { SendMessage( MSG_COMPLETE ); }

//---------------------------------- File list ---------------------------------

// Xbox XFindFirstSaveGame: one entry per save directory, its name, the total
// size of its files and its dates.
void memcard_hardware::ProcessReadFileList( void )
{
    InvalidateFileList();

    SceUID d = sceIoDopen( SAVE_ROOT );
    if( d >= 0 )
    {
        s32         Index = 0;
        SceIoDirent Entry;
        char        Path[PATH_BYTES];
        while( sceIoDread( d, &Entry ) > 0 )
        {
            if( !SCE_S_ISDIR( Entry.d_stat.st_mode ) || (Entry.d_name[0] == '.') )
                continue;

            mc_file_info& Info = s_FileInfo.Append();
            DecodeName( Entry.d_name, Info.FileName, sizeof(Info.FileName) );
            Info.Index        = Index++;
            Info.CreationDate = ToDateStamp( Entry.d_stat.st_ctime );
            Info.ModifiedDate = ToDateStamp( Entry.d_stat.st_mtime );
            Info.Length       = 0;

            snprintf( Path, sizeof(Path), "%s%s", SAVE_ROOT, Entry.d_name );
            SceUID f = sceIoDopen( Path );
            if( f >= 0 )
            {
                SceIoDirent File;
                while( sceIoDread( f, &File ) > 0 )
                {
                    if( !SCE_S_ISDIR( File.d_stat.st_mode ) )
                        Info.Length += (s32)File.d_stat.st_size;
                }
                sceIoDclose( f );
            }
        }
        sceIoDclose( d );
        m_nFileCount = Index;
    }

    x_DebugMsg( "memcard: %d save(s) on the card\n", (s32)m_nFileCount );
    m_bIsFileListValid = TRUE;
    SendMessage( MSG_COMPLETE );
}

void memcard_hardware::ProcessPurgeFileList( void )
{
    InvalidateFileList();
    SendMessage( MSG_COMPLETE );
}

//------------------------------------ Card ------------------------------------

s32   memcard_hardware::GetMaxCards    ( void )        { return 1; }
xbool memcard_hardware::IsCardConnected( s32 CardID )  { (void)CardID; return TRUE; }

// Free space on ux0: (devctl 0x3001, as VitaShell reads it).
u32 memcard_hardware::GetFreeSpace( void )
{
    struct
    {
        u64   MaxSize;
        u64   FreeSize;
        u32   ClusterSize;
        void* pUnknown;
    } Info;
    x_memset( &Info, 0, sizeof(Info) );
    if( sceIoDevctl( "ux0:", 0x3001, NULL, 0, &Info, sizeof(Info) ) < 0 )
        return S32_MAX;
    return (u32)MIN( (u64)S32_MAX, Info.FreeSize );
}
