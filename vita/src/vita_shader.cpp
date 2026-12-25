// vita_shader.cpp -- see vita_shader.hpp.
#include "vita_shader.hpp"
#include "vita_log.hpp"

#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/modulemgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/shacccg.h>
#include <stdio.h>
#include <malloc.h>
#include <stdlib.h>
#include <string.h>

#define CACHE_DIR   "ux0:data/area51/shadercache"

// Where users put the decrypted compiler (vitaGL and vitaShaRK use ur0:data;
// this console has it in ux0:data). First one that loads wins.
static const char* const s_module_paths[] = { "ur0:data/libshacccg.suprx", "ux0:data/libshacccg.suprx" };

static bool                   s_have_compiler;
static SceShaccCgCallbackList s_callbacks;
static SceShaccCgSourceFile   s_source;     // the one in-memory source the compiler opens

// Every file the compiler asks for is the source being compiled: the shaders
// are single files with no #include.
static SceShaccCgSourceFile* open_source( const char*, const SceShaccCgSourceLocation*,
                                          const SceShaccCgCompileOptions*, const char** )
{
    return &s_source;
}

static void* compiler_malloc( unsigned int size ) { return malloc( size ); }
static void  compiler_free  ( void* p )           { free( p ); }

bool vita_shader_init( void )
{
    sceIoMkdir( CACHE_DIR, 0777 );
    return true;
}

// Loaded on the first cache miss only: a launch whose shaders are all cached
// never pays for the module's load or its memory.
static bool load_compiler( void )
{
    static bool s_tried = false;
    if( s_tried )
        return s_have_compiler;
    s_tried = true;
    SceInt64 t0 = sceKernelGetProcessTimeWide();
    // On the card before the load: two launches (2026-12-22) rebooted the console
    // with no log while a new boot-time program brought the compiler in.
    vita_log( VB_INFO, "shaders: loading the compiler (first cache miss)" );
    vita_log_sync();
    for( unsigned i = 0; i < sizeof(s_module_paths) / sizeof(s_module_paths[0]); i++ )
    {
        SceUID m = sceKernelLoadStartModule( s_module_paths[i], 0, NULL, 0, NULL, NULL );
        if( m >= 0 )
        {
            sceShaccCgSetDefaultAllocator( compiler_malloc, compiler_free );
            sceShaccCgInitializeCallbackList( &s_callbacks, SCE_SHACCCG_TRIVIAL );
            s_callbacks.openFile = open_source;
            s_have_compiler = true;
            vita_log( VB_INFO, "shaders: compiler loaded from %s in %d ms (%s)", s_module_paths[i],
                      (int)((sceKernelGetProcessTimeWide() - t0) / 1000), sceShaccCgGetVersionString() );
            return true;
        }
        vita_log( VB_INFO, "shaders: %s did not load (0x%08X)", s_module_paths[i], (unsigned)m );
    }
    vita_log( VB_INFO, "shaders: no libshacccg.suprx: only programs already in " CACHE_DIR " can be used "
              "(extract it on the console: vita/docs/HARDWARE.md, Shaders)" );
    return false;
}

// FNV-1a, 32 bits: a cache key, not security.
static unsigned hash32( const char* s, unsigned h )
{
    for( ; *s; s++ )
        h = (h ^ (unsigned char)*s) * 16777619u;
    return h;
}

static const SceGxmProgram* read_cache( const char* path )
{
    SceUID fd = sceIoOpen( path, SCE_O_RDONLY, 0 );
    if( fd < 0 )
        return NULL;
    int size = (int)sceIoLseek( fd, 0, SCE_SEEK_END );
    sceIoLseek( fd, 0, SCE_SEEK_SET );
    void* p = (size > 0) ? memalign( 16, size ) : NULL;
    int got = p ? sceIoRead( fd, p, size ) : -1;
    sceIoClose( fd );
    int check = (got == size) ? sceGxmProgramCheck( (const SceGxmProgram*)p ) : -1;
    unsigned hdr = (got == size) ? sceGxmProgramGetSize( (const SceGxmProgram*)p ) : 0;
    // The compiler pads programSize to 4 bytes (clear_v: header 250, output and
    // file 252), so the header may be up to 3 bytes shorter than the file.
    if( got != size || check < 0 || (int)hdr > size || size - (int)hdr > 3 )
    {
        vita_log( VB_INFO, "shaders: %s is not a valid program (file %d bytes, read %d, check 0x%08X, header size %u), recompiling",
                  path, size, got, (unsigned)check, hdr );
        free( p );
        return NULL;
    }
    return (const SceGxmProgram*)p;
}

// The compiler runs in its own thread: its stack needs are not documented, and
// the game thread has 128 KiB.
struct compile_job
{
    const char*     name;
    bool            fragment;
    void*           program;    // out: malloc'd copy of the compiled program
    unsigned        size;
};

static int compile_thread( SceSize, void* argp )
{
    compile_job* job = *(compile_job**)argp;
    s_source.fileName = job->name;
    s_source.size     = strlen( s_source.text );

    SceShaccCgCompileOptions opt;
    sceShaccCgInitializeCompileOptions( &opt );
    opt.mainSourceFile    = s_source.fileName;
    opt.targetProfile     = job->fragment ? SCE_SHACCCG_PROFILE_FP : SCE_SHACCCG_PROFILE_VP;
    opt.entryFunctionName = "main";
    opt.locale            = SCE_SHACCCG_ENGLISH;
    opt.optimizationLevel = 3;          // full precision, no fast-math: start exact (RENDERER_PLAN.md, Precision)

    const SceShaccCgCompileOutput* out = sceShaccCgCompileProgram( &opt, &s_callbacks, 0 );
    if( !out )
    {
        vita_log( VB_INFO, "shaders: %s: the compiler returned nothing", job->name );
        return 0;
    }
    for( int i = 0; i < out->diagnosticCount; i++ )
    {
        const SceShaccCgDiagnosticMessage& d = out->diagnostics[i];
        vita_log( VB_INFO, "shaders: %s:%d: %s: %s", job->name, d.location ? (int)d.location->lineNumber : -1,
                  d.level == SCE_SHACCCG_DIAGNOSTIC_LEVEL_ERROR ? "error" :
                  d.level == SCE_SHACCCG_DIAGNOSTIC_LEVEL_WARNING ? "warning" : "info", d.message );
    }
    if( out->programData && out->programSize )
    {
        job->program = memalign( 16, out->programSize );
        if( job->program )
        {
            memcpy( job->program, out->programData, out->programSize );
            job->size = out->programSize;
        }
    }
    sceShaccCgDestroyCompileOutput( out );
    return 0;
}

// One compile at a time (the compiler's source and callbacks are globals):
// the game thread's synchronous misses and the background compiler share it.
static SceKernelLwMutexWork s_cc_work;
static bool                 s_cc_made;

// Compile now in a 1 MiB-stack thread at Priority. false: no compiler, or it failed.
static bool compile_now( const char* name, const char* source, bool fragment, int priority,
                         void** pProgram, unsigned* pSize )
{
    if( s_cc_made )
        sceKernelLockLwMutex( &s_cc_work, 1, NULL );
    bool ok = false;
    *pProgram = NULL;
    *pSize    = 0;
    if( load_compiler() )
    {
        compile_job job = { name, fragment, NULL, 0 };
        compile_job* pjob = &job;
        s_source.text = source;
        SceUID t = sceKernelCreateThread( "vita_shader_cc", compile_thread, priority, 1024 * 1024, 0, 0, NULL );
        if( t < 0 )
            vita_log( VB_RAM, "shaders: compile thread not created (0x%08X): 1 MiB stack", (unsigned)t );
        else
        {
            sceKernelStartThread( t, sizeof(pjob), &pjob );
            sceKernelWaitThreadEnd( t, NULL, NULL );
            sceKernelDeleteThread( t );
            *pProgram = job.program;
            *pSize    = job.size;
            ok = job.program != NULL;
        }
    }
    else
        vita_log( VB_INFO, "shaders: %s is not cached and there is no compiler", name );
    if( s_cc_made )
        sceKernelUnlockLwMutex( &s_cc_work, 1 );
    return ok;
}

//------------------------------------------------------------------------------
//  The pack: every compiled program in one file
//
//  Decided 2026-12-21. One file per program cost 33 ms a program to open and
//  read (404 programs: 14 s every launch) and about 230 ms each to create on
//  first launch. The pack is read whole at the first lookup and rewritten
//  whole when programs are added.
//
//  File: header, then a table of entries, then the programs, each at a
//  16-byte-aligned offset from the start of the file. An entry's key is the
//  hash of the program's name and the hash of its source and profile, so an
//  edited shader misses and is compiled again. Entries of edited shaders stay
//  in the pack (a few KiB each); delete pack.bin to start over.
//------------------------------------------------------------------------------

#define PACK_PATH       CACHE_DIR "/pack.bin"
#define PACK_TEMP       CACHE_DIR "/pack.tmp"
#define PACK_MAGIC      0x50485358u     // "XSHP"
#define PACK_VERSION    1u
#define SAVE_EVERY_US   (20 * 1000000)  // in a batch: so a crash loses at most this much compiling

struct pack_head  { unsigned magic, version, count, bytes; };
struct pack_entry { unsigned name, source, offset, size; };

struct entry
{
    unsigned    name, source;
    const void* program;
    unsigned    size;
};

static entry*   s_entries;
static unsigned s_count, s_cap;
static unsigned s_unsaved;              // entries not yet in the file
static bool     s_pack_tried;
static bool     s_batch;
static SceInt64 s_last_save;
static char**   s_legacy;               // per-file cache entries moved into the pack: removed after the save
static unsigned s_legacy_count, s_legacy_cap;

static void lock( void );
static void unlock( void );

static bool add_entry( unsigned name, unsigned source, const void* program, unsigned size )
{
    lock();                                 // the pack saver copies s_entries
    bool ok = true;
    if( s_count == s_cap )
    {
        unsigned cap = s_cap ? s_cap * 2 : 512;
        entry* e = (entry*)realloc( s_entries, cap * sizeof(entry) );
        if( e )
        {
            s_entries = e;
            s_cap     = cap;
        }
        else
            ok = false;
    }
    if( ok )
    {
        entry& e = s_entries[s_count++];
        e.name    = name;
        e.source  = source;
        e.program = program;
        e.size    = size;
    }
    unlock();
    if( !ok )
        vita_log( VB_RAM, "shaders: no memory for %u pack entries", s_cap * 2 );
    return ok;
}

static const entry* find_entry( unsigned name, unsigned source )
{
    for( unsigned i = 0; i < s_count; i++ )
        if( s_entries[i].name == name && s_entries[i].source == source )
            return &s_entries[i];
    return NULL;
}

// Read once, at the first lookup. The buffer is never freed: programs in it
// are handed out for the life of the process.
static void load_pack( void )
{
    if( s_pack_tried )
        return;
    s_pack_tried = true;
    SceInt64 t0 = sceKernelGetProcessTimeWide();
    SceUID fd = sceIoOpen( PACK_PATH, SCE_O_RDONLY, 0 );
    if( fd < 0 )
    {
        vita_log( VB_INFO, "shaders: no " PACK_PATH " yet: programs are compiled and packed this launch" );
        return;
    }
    int size = (int)sceIoLseek( fd, 0, SCE_SEEK_END );
    sceIoLseek( fd, 0, SCE_SEEK_SET );
    unsigned char* p = (size >= (int)sizeof(pack_head)) ? (unsigned char*)memalign( 16, size ) : NULL;
    int got = p ? sceIoRead( fd, p, size ) : -1;
    sceIoClose( fd );
    const pack_head* h = (const pack_head*)p;
    bool ok = got == size && h && h->magic == PACK_MAGIC && h->version == PACK_VERSION && h->bytes == (unsigned)size &&
              sizeof(pack_head) + (unsigned long long)h->count * sizeof(pack_entry) <= (unsigned)size;
    unsigned bad = 0;
    if( ok )
    {
        const pack_entry* t = (const pack_entry*)(p + sizeof(pack_head));
        for( unsigned i = 0; i < h->count; i++ )
        {
            if( t[i].offset % 16 || (unsigned long long)t[i].offset + t[i].size > (unsigned)size ||
                sceGxmProgramCheck( (const SceGxmProgram*)(p + t[i].offset) ) < 0 )
            {
                bad++;
                continue;
            }
            add_entry( t[i].name, t[i].source, p + t[i].offset, t[i].size );
        }
    }
    int ms = (int)((sceKernelGetProcessTimeWide() - t0) / 1000);
    if( !ok )
    {
        vita_log( VB_INFO, "shaders: " PACK_PATH " is not a valid pack (%d bytes, read %d): programs are compiled again", size, got );
        free( p );
        return;
    }
    vita_log( VB_BANDWIDTH, "shaders: pack read: %u programs, %d KiB in %d ms%s", s_count, size / 1024, ms,
              bad ? " (some entries invalid, compiled again)" : "" );
}

// The pack is written by a background thread (vita_shader_pack): a save is about
// 1 MiB to the card, normally 0.4 s but seen at 6.5 s and then over 10 s, which
// tripped the hang watchdog when it ran on the game thread (2026-12-21). The
// caller only appends entries under s_lock; the saver copies them under the same
// lock and writes outside it. Unsaved programs at exit are just compiled again.
#define SAVE_DELAY_US   (10 * 1000000)  // save once programs have waited this long
static SceKernelLwMutexWork s_lock_work;
static bool     s_lock_made;
static SceUID   s_save_sema = -1;
static SceUID   s_saver     = -1;
static SceInt64 s_first_unsaved;        // when the oldest unsaved entry was added
static bool     s_save_now;             // batch ended: save without waiting

static void lock( void )   { if( s_lock_made ) sceKernelLockLwMutex( &s_lock_work, 1, NULL ); }
static void unlock( void ) { if( s_lock_made ) sceKernelUnlockLwMutex( &s_lock_work, 1 ); }

// Under the lock: the whole pack in one buffer (NULL when out of memory).
static unsigned char* build_pack( unsigned* pBytes )
{
    unsigned table = sizeof(pack_head) + s_count * sizeof(pack_entry);
    unsigned bytes = (table + 15) & ~15u;
    for( unsigned i = 0; i < s_count; i++ )
        bytes += (s_entries[i].size + 15) & ~15u;
    unsigned char* buf = (unsigned char*)calloc( 1, bytes );
    if( !buf )
        return NULL;
    pack_head* h = (pack_head*)buf;
    h->magic   = PACK_MAGIC;
    h->version = PACK_VERSION;
    h->count   = s_count;
    h->bytes   = bytes;
    pack_entry* t = (pack_entry*)(buf + sizeof(pack_head));
    unsigned at = (table + 15) & ~15u;
    for( unsigned i = 0; i < s_count; i++ )
    {
        t[i].name   = s_entries[i].name;
        t[i].source = s_entries[i].source;
        t[i].offset = at;
        t[i].size   = s_entries[i].size;
        memcpy( buf + at, s_entries[i].program, s_entries[i].size );
        at += (s_entries[i].size + 15) & ~15u;
    }
    *pBytes = bytes;
    return buf;
}

// Outside the lock: write beside, then replace, so a crash mid-write leaves the old pack.
static bool write_pack( const unsigned char* buf, unsigned bytes )
{
    SceUID fd = sceIoOpen( PACK_TEMP, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666 );
    int wrote = (fd >= 0) ? sceIoWrite( fd, buf, bytes ) : -1;
    if( fd >= 0 )
        sceIoClose( fd );
    if( wrote != (int)bytes )
    {
        vita_log( VB_INFO, "shaders: writing " PACK_TEMP " failed (0x%08X); will retry", (unsigned)wrote );
        sceIoRemove( PACK_TEMP );
        return false;
    }
    sceIoRemove( PACK_PATH );
    int r = sceIoRename( PACK_TEMP, PACK_PATH );
    if( r < 0 )
    {
        vita_log( VB_INFO, "shaders: renaming " PACK_TEMP " failed (0x%08X); will retry", (unsigned)r );
        return false;
    }
    return true;
}

// One save of what is unsaved now. Called by the saver thread, or inline
// when that thread could not be made.
static void save_pack( void )
{
    lock();
    if( !s_unsaved )
    {
        unlock();
        return;
    }
    SceInt64 t0 = sceKernelGetProcessTimeWide();
    unsigned bytes = 0, count = s_count, taken = s_unsaved;
    unsigned char* buf = build_pack( &bytes );
    char**   legacy = s_legacy;             // the per-file cache this pack replaces
    unsigned nlegacy = s_legacy_count;
    if( buf )
    {
        s_legacy = NULL;
        s_legacy_count = s_legacy_cap = 0;
    }
    s_save_now = false;
    unlock();
    if( !buf )
    {
        vita_log( VB_RAM, "shaders: no memory to write the pack; will retry" );
        return;
    }
    const bool ok = write_pack( buf, bytes );
    free( buf );
    lock();
    if( ok )
    {
        s_unsaved -= taken;
        if( s_unsaved )
            s_first_unsaved = sceKernelGetProcessTimeWide();
    }
    s_last_save = sceKernelGetProcessTimeWide();
    unlock();
    if( ok )
        vita_log( VB_BANDWIDTH, "shaders: pack saved: %u programs, %u KiB in %d ms (%s)", count, bytes / 1024,
                  (int)((sceKernelGetProcessTimeWide() - t0) / 1000), (s_saver >= 0) ? "background" : "game thread" );
    if( nlegacy )
    {
        SceInt64 t1 = sceKernelGetProcessTimeWide();
        for( unsigned i = 0; i < nlegacy; i++ )
        {
            if( ok )
                sceIoRemove( legacy[i] );
            free( legacy[i] );
        }
        free( legacy );
        if( ok )
            vita_log( VB_BANDWIDTH, "shaders: removed %u per-file cache entries now in the pack, in %d ms (once)",
                      nlegacy, (int)((sceKernelGetProcessTimeWide() - t1) / 1000) );
    }
}

static int saver_thread( SceSize, void* )
{
    for( ;; )
    {
        SceUInt timeout = 1000 * 1000;
        sceKernelWaitSema( s_save_sema, 1, &timeout );
        lock();
        const bool due = s_unsaved && (s_save_now || sceKernelGetProcessTimeWide() - s_first_unsaved >= SAVE_DELAY_US);
        unlock();
        if( due )
            save_pack();
    }
    return 0;
}

// Before the first entry: the lock, then the low-priority saver.
static void start_saver( void )
{
    if( s_lock_made )
        return;
    if( sceKernelCreateLwMutex( &s_lock_work, "vita_shader_pack", 0, 0, NULL ) < 0 )
        return;                             // no lock: no saver, saves stay inline
    s_lock_made = true;
    s_cc_made = sceKernelCreateLwMutex( &s_cc_work, "vita_shader_cc", 0, 0, NULL ) >= 0;
    s_save_sema = sceKernelCreateSema( "vita_shader_pack", 0, 0, 1, NULL );
    if( s_save_sema >= 0 )
        s_saver = sceKernelCreateThread( "vita_shader_pack", saver_thread, 0xB0, 32 * 1024, 0, 0, NULL );
    if( s_saver >= 0 )
    {
        sceKernelStartThread( s_saver, 0, NULL );
        vita_thread_Register( s_saver, NULL );   // dev thread-time report (vita_engine.cpp)
    }
    else
        vita_log( VB_INFO, "shaders: pack saver thread not created (0x%08X): saving on the game thread", (unsigned)s_saver );
}

static void program_added( void )
{
    lock();
    if( !s_unsaved++ )
        s_first_unsaved = sceKernelGetProcessTimeWide();
    unlock();
    if( s_saver < 0 && (!s_batch || sceKernelGetProcessTimeWide() - s_last_save > SAVE_EVERY_US) )
        save_pack();                        // fallback: the old inline behaviour
}

void vita_shader_batch( bool on )
{
    if( on && !s_batch )
        s_last_save = sceKernelGetProcessTimeWide();
    s_batch = on;
    if( !on )
    {
        if( s_saver >= 0 )
        {
            lock();
            s_save_now = true;
            unlock();
            sceKernelSignalSema( s_save_sema, 1 );
        }
        else
            save_pack();
    }
}

const SceGxmProgram* vita_shader_get( const char* name, const char* source, bool fragment, bool* compiled )
{
    if( compiled )
        *compiled = false;
    start_saver();
    load_pack();
    unsigned hn = hash32( name, 2166136261u );
    unsigned h  = hash32( source, hash32( fragment ? "fp" : "vp", 2166136261u ) );
    if( const entry* e = find_entry( hn, h ) )
        return (const SceGxmProgram*)e->program;

    // A program from the per-file cache that came before the pack
    char path[128];
    snprintf( path, sizeof(path), CACHE_DIR "/%s_%08x.gxp", name, h );
    if( const SceGxmProgram* p = read_cache( path ) )
    {
        if( add_entry( hn, h, p, sceGxmProgramGetSize( p ) ) )
        {
            lock();                         // save_pack takes the list
            if( s_legacy_count == s_legacy_cap )
            {
                unsigned cap = s_legacy_cap ? s_legacy_cap * 2 : 512;
                char** l = (char**)realloc( s_legacy, cap * sizeof(char*) );
                if( l ) { s_legacy = l; s_legacy_cap = cap; }
            }
            char* copy = (s_legacy_count < s_legacy_cap) ? (char*)malloc( strlen( path ) + 1 ) : NULL;
            if( copy )
            {
                strcpy( copy, path );
                s_legacy[s_legacy_count++] = copy;
            }
            unlock();
            program_added();
        }
        return p;
    }

    if( compiled )
        *compiled = true;
    SceInt64 t0 = sceKernelGetProcessTimeWide();
    compile_job job = { name, fragment, NULL, 0 };
    if( !compile_now( name, source, fragment, 0x40, &job.program, &job.size ) && !job.program && !s_have_compiler )
        return NULL;
    int ms = (int)((sceKernelGetProcessTimeWide() - t0) / 1000);

    if( !job.program )
    {
        vita_log( VB_INFO, "shaders: %s did not compile (see the lines above)", name );
        return NULL;
    }
    // First launch only; later launches read the pack.
    vita_log( VB_CPU, "shaders: %s compiled in %d ms (%u bytes), first launch only", name, ms, job.size );
    if( add_entry( hn, h, job.program, job.size ) )
        program_added();
    return (const SceGxmProgram*)job.program;
}

//------------------------------------------------------------------------------
//  Background compiles (2026-12-21): a first-use miss during play hands the
//  source to "vita_shader_bg" and the caller draws a fallback until it is
//  ready. A first compile cost the game thread 0.5 s (318 ms of it loading the
//  compiler). Only the game thread touches the entries and the pack lists; the
//  worker fills in its job and flags it done.
//------------------------------------------------------------------------------

#define MAX_ASYNC 64

struct async_job
{
    unsigned        hn, h;
    char*           name;
    char*           source;
    bool            fragment;
    volatile int    state;              // 0 queued, 1 done, 2 failed
    void*           program;
    unsigned        size;
    int             ms;
};

static async_job*   s_async[MAX_ASYNC];
static SceUID       s_bg_sema = -1;
static SceUID       s_bg      = -1;
static volatile int s_pending;

static int bg_thread( SceSize, void* )
{
    for( ;; )
    {
        sceKernelWaitSema( s_bg_sema, 1, NULL );
        for( int i = 0; i < MAX_ASYNC; i++ )
        {
            async_job* j = s_async[i];
            if( !j || j->state != 0 )
                continue;
            SceInt64 t0 = sceKernelGetProcessTimeWide();
            void* prog = NULL; unsigned size = 0;
            const bool ok = compile_now( j->name, j->source, j->fragment, 0xB0, &prog, &size );
            j->program = prog;
            j->size    = size;
            j->ms      = (int)((sceKernelGetProcessTimeWide() - t0) / 1000);
            __sync_synchronize();
            j->state   = ok ? 1 : 2;
        }
    }
    return 0;
}

static bool start_bg( void )
{
    if( s_bg >= 0 )
        return true;
    if( s_bg_sema < 0 )
        s_bg_sema = sceKernelCreateSema( "vita_shader_bg", 0, 0, MAX_ASYNC, NULL );
    if( s_bg_sema < 0 )
        return false;
    s_bg = sceKernelCreateThread( "vita_shader_bg", bg_thread, 0xB0, 32 * 1024, 0, 0, NULL );
    if( s_bg < 0 )
    {
        vita_log( VB_INFO, "shaders: background compile thread not created (0x%08X): compiling on the game thread", (unsigned)s_bg );
        return false;
    }
    sceKernelStartThread( s_bg, 0, NULL );
    vita_thread_Register( s_bg, NULL );   // dev thread-time report (vita_engine.cpp)
    return true;
}

static char* dup_text( const char* s )
{
    char* d = (char*)malloc( strlen( s ) + 1 );
    if( d ) strcpy( d, s );
    return d;
}

int vita_shader_request( const char* name, const char* source, bool fragment, const SceGxmProgram** out )
{
    *out = NULL;
    start_saver();
    load_pack();
    unsigned hn = hash32( name, 2166136261u );
    unsigned h  = hash32( source, hash32( fragment ? "fp" : "vp", 2166136261u ) );
    if( const entry* e = find_entry( hn, h ) )
    {
        *out = (const SceGxmProgram*)e->program;
        return 0;
    }
    int slot = -1;
    for( int i = 0; i < MAX_ASYNC && slot < 0; i++ )
        if( !s_async[i] )
            slot = i;
    async_job* j = (slot >= 0 && start_bg()) ? (async_job*)calloc( 1, sizeof(async_job) ) : NULL;
    if( j )
    {
        j->name   = dup_text( name );
        j->source = dup_text( source );
    }
    if( !j || !j->name || !j->source )
    {
        if( j ) { free( j->name ); free( j->source ); free( j ); }
        *out = vita_shader_get( name, source, fragment );     // queue full or no thread: as before
        return 0;
    }
    j->hn = hn; j->h = h; j->fragment = fragment;
    s_async[slot] = j;
    s_pending++;
    sceKernelSignalSema( s_bg_sema, 1 );
    return slot + 1;
}

int vita_shader_poll( int ticket, const SceGxmProgram** out )
{
    *out = NULL;
    if( ticket <= 0 || ticket > MAX_ASYNC || !s_async[ticket - 1] )
        return 0;
    async_job* j = s_async[ticket - 1];
    if( j->state == 0 )
        return 1;
    __sync_synchronize();
    if( j->state == 1 )
    {
        vita_log( VB_INFO, "shaders: %s compiled in the background in %d ms (%u bytes)", j->name, j->ms, j->size );
        if( add_entry( j->hn, j->h, j->program, j->size ) )
            program_added();
        *out = (const SceGxmProgram*)j->program;
    }
    else
        vita_log( VB_INFO, "shaders: %s did not compile in the background (see the lines above)", j->name );
    free( j->name );
    free( j->source );
    free( j );
    s_async[ticket - 1] = NULL;
    s_pending--;
    return 0;
}

int vita_shader_pending( void )
{
    return s_pending;
}
