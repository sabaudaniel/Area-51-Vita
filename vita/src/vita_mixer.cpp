// vita_mixer.cpp -- see vita_mixer.hpp.
//
// Xbox ADPCM: blocks of 36 bytes for 64 samples of one channel. The header is the first
// sample (s16), a step index and 0; then 63 nibbles, low one first; the last nibble is
// padding (SoundPackager/imaadpcm.cpp, DecodeM16). Each block stands alone, so a voice can
// start or loop at any block, and the sample after a block is simply the next header.
//
// The part above VITA_MIXER_TEST is plain C++, tested on the PC with the game's own files.

#include "vita_mixer.hpp"
#include "vita_limiter.hpp"
#include <stdint.h>
#include <string.h>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#include <arm_acle.h>
#define VITA_MIXER_NEON
#endif

enum { BLOCK_BYTES = 36, BLOCK_SAMPLES = 64 };

// Written by the callers, read by the mixer
struct voice_control
{
    const uint8_t* data;
    const uint8_t* data2;               // right side of a stereo stream, else NULL
    int      samples;                   // ones to play (one-shot)
    int      loop_start, loop_end;      // blocks; loop_end 0: one-shot
    int      ring;                      // stream: blocks in its ring buffer, else 0
    int      valid;                     // stream: blocks that have arrived, from the start of the stream
    uint32_t step;                      // source samples per output sample, 16.16
    int      left, right;               // target gains, 1.0 = 1 << 15
    int      left2, right2;             // those of data2
    int      paused;
    unsigned play;                      // counts vita_mixer_play: a new number is a new sound
    int      active;                    // last written by play, first cleared by stop
    int      finished;                  // set by the mixer
    int      block;                     // set by the mixer: it no longer reads the blocks before this one
    unsigned played;                    // set by the mixer: samples, loops included
};

// The mixer's own
struct voice_state
{
    unsigned play;
    int      block;                     // the block being played (a stream's count on, its ring wraps)
    unsigned looped;                    // samples in the loops already done
    int      loaded;                    // the block in pcm, -1 none
    uint32_t pos;                       // in this block, 16.16
    int      left, right;               // gains now, 1.0 = 1 << 23
    int      left2, right2;
    int      last_left, last_right;     // last output: faded out when the voice stops
    int16_t  pcm [BLOCK_SAMPLES + 1];   // the block and the sample after it
    int16_t  pcm2[BLOCK_SAMPLES + 1];   // the same of data2
};

static voice_control s_control[VITA_MIX_VOICES];
static voice_state   s_state  [VITA_MIX_VOICES];
static int           s_mixing = -1;     // the voice the mixer reads now
static int           s_fade_left, s_fade_right;     // what stopped voices left, dying away
static int           s_heard;           // voices in the last mix
static float         s_quietest = 1.0f; // the limiter's lowest gain in the last mix
static int           s_dry;             // streams in the last mix that had to wait for the card

static const int16_t s_step[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107,
    118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963,
    1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894,
    6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767 };
static const int8_t s_next[8] = { -1, -1, -1, -1, 2, 4, 6, 8 };

template<class T> static inline T    get( const T& v )  { return __atomic_load_n( &v, __ATOMIC_SEQ_CST ); }
template<class T> static inline void put( T& v, T n )   { __atomic_store_n( &v, n, __ATOMIC_SEQ_CST ); }

static inline int header_sample( const uint8_t* b ) { return (int16_t)( b[0] | (b[1] << 8) ); }

// The plain version of the decoder. The mixer uses decode_block; mixer_check compares them.
static void decode_plain( const uint8_t* b, int16_t* out )
{
    int s = header_sample( b );
    int k = b[2] > 88 ? 88 : b[2];
    out[0] = (int16_t)s;
    for( int i = 1; i < BLOCK_SAMPLES; i++ )
    {
        const int n    = ( b[4 + ((i - 1) >> 1)] >> (((i - 1) & 1) * 4) ) & 15;
        const int step = s_step[k];
        int d = step >> 3;
        if( n & 4 ) d += step;
        if( n & 2 ) d += step >> 1;
        if( n & 1 ) d += step >> 2;
        s += (n & 8) ? -d : d;
        if( s >  32767 ) s =  32767;
        if( s < -32768 ) s = -32768;
        k += s_next[n & 7];
        if( k < 0  ) k = 0;
        if( k > 88 ) k = 88;
        out[i] = (int16_t)s;
    }
}

// The same from tables: the difference and the next step index for each step index and the
// low three bits of a nibble
struct decode_tables
{
    uint16_t diff[89 * 8];
    uint16_t next[89 * 8];              // x 8
    decode_tables()
    {
        for( int k = 0; k < 89; k++ )
            for( int n = 0; n < 8; n++ )
            {
                const int step = s_step[k];
                int to = k + s_next[n];
                if( to < 0  ) to = 0;
                if( to > 88 ) to = 88;
                diff[k * 8 + n] = (uint16_t)( (step >> 3) + (n & 4 ? step : 0) + (n & 2 ? step >> 1 : 0) + (n & 1 ? step >> 2 : 0) );
                next[k * 8 + n] = (uint16_t)( to * 8 );
            }
    }
};
static const decode_tables s_tables;

static inline int clamp16( int s )
{
#if defined(__ARM_FEATURE_SAT)
    return __ssat( s, 16 );
#else
    return s > 32767 ? 32767 : s < -32768 ? -32768 : s;
#endif
}

static void decode_block( const uint8_t* b, int16_t* out )
{
    const uint16_t* const diff = s_tables.diff;
    const uint16_t* const next = s_tables.next;
    int      s = header_sample( b );
    unsigned k = (b[2] > 88 ? 88 : b[2]) * 8;
    *out++ = (int16_t)s;
    #define NIBBLE( n )                                         \
    {                                                           \
        const unsigned at = k + ((n) & 7);                      \
        const int sign = -(int)( ((n) >> 3) & 1 );              \
        s = clamp16( s + (((int)diff[at] ^ sign) - sign) );     \
        k = next[at];                                           \
        *out++ = (int16_t)s;                                    \
    }
    for( int i = 0; i < 31; i++ )
    {
        const unsigned two = b[4 + i];
        NIBBLE( two )
        NIBBLE( two >> 4 )
    }
    NIBBLE( (unsigned)b[4 + 31] )       // the last one is padding
    #undef NIBBLE
}

static inline const uint8_t* block_at( const voice_control& C, const uint8_t* data, int block )
{
    return data + (C.ring ? block % C.ring : block) * BLOCK_BYTES;
}

// The block S.block of one side and the sample after it (0 at the end)
static void load_block( const voice_control& C, const uint8_t* data, int block, int next, int count, int16_t* pcm )
{
    decode_block( block_at( C, data, block ), pcm );
    pcm[BLOCK_SAMPLES] = next >= 0 ? (int16_t)header_sample( block_at( C, data, next ) ) : 0;
    if( count < BLOCK_SAMPLES ) pcm[count] = 0;
}

static inline int between( const int16_t* pcm, uint32_t p )
{
    const int i = (int)(p >> 16);
    const int a = pcm[i];
    return a + ( ((pcm[i + 1] - a) * (int)((p & 0xFFFF) >> 2)) >> 14 );
}

// A run of output samples inside one block
struct span
{
    const int16_t* pcm;
    const int16_t* pcm2;                // stereo stream, right side
    uint32_t p, end, step;              // source position, 16.16
    int      n;                         // output samples still wanted
    int      gl, gr, gl2, gr2;          // gains now, 1.0 = 1 << 23
    int      dl, dr, dl2, dr2;          // and their change per sample
    int      ol, orr;                   // last output
    int32_t* acc;
};

// Up to the end of the block or of the mix, whichever is first
template<bool STEREO>
static void run_plain( span& R )
{
    while( R.n && R.p < R.end )
    {
        const int s = between( R.pcm, R.p );
        R.ol  = (s * (R.gl >> 8)) >> 15;
        R.orr = (s * (R.gr >> 8)) >> 15;
        R.gl += R.dl;
        R.gr += R.dr;
        if( STEREO )
        {
            const int s2 = between( R.pcm2, R.p );
            R.ol  += (s2 * (R.gl2 >> 8)) >> 15;
            R.orr += (s2 * (R.gr2 >> 8)) >> 15;
            R.gl2 += R.dl2;
            R.gr2 += R.dr2;
        }
        R.acc[0] += R.ol;
        R.acc[1] += R.orr;
        R.acc += 2;
        R.p   += R.step;
        R.n--;
    }
}

#if defined(VITA_MIXER_NEON)
// between() for four samples from p on; part: their fractions, 14 bits
static inline int32x4_t between4( const int16_t* pcm, uint32_t p, uint32_t step, int32x4_t part )
{
    uint32_t w[4];                      // each a sample and the one after it
    memcpy( &w[0], pcm + (p >> 16), 4 );  p += step;
    memcpy( &w[1], pcm + (p >> 16), 4 );  p += step;
    memcpy( &w[2], pcm + (p >> 16), 4 );  p += step;
    memcpy( &w[3], pcm + (p >> 16), 4 );
    const int16x4x2_t ab = vuzp_s16( vcreate_s16( w[0] | ((uint64_t)w[1] << 32) ),
                                     vcreate_s16( w[2] | ((uint64_t)w[3] << 32) ) );
    return vaddq_s32( vmovl_s16( ab.val[0] ),
                      vshrq_n_s32( vmulq_s32( vsubl_s16( ab.val[1], ab.val[0] ), part ), 14 ) );
}

static inline int32x4_t from4( int v, int d )
{
    const int32_t a[4] = { v, v + d, v + d * 2, v + d * 3 };
    return vld1q_s32( a );
}

static inline int32x4_t times( int32x4_t s, int32x4_t gain )
{
    return vshrq_n_s32( vmulq_s32( s, vshrq_n_s32( gain, 8 ) ), 15 );
}
#endif

// The same, four samples at a time where they are all inside the block
template<bool STEREO>
static void run( span& R )
{
#if defined(VITA_MIXER_NEON)
    const uint32_t step = R.step;
    if( R.n >= 4 && R.p + step * 3 < R.end )
    {
        const int32x4_t low = vdupq_n_s32( 0xFFFF );
        const int32x4_t dp  = vdupq_n_s32( (int32_t)(step * 4) );
        const int32x4_t dl  = vdupq_n_s32( R.dl * 4 ), dr = vdupq_n_s32( R.dr * 4 );
        int32x4_t vp = from4( (int32_t)R.p, (int32_t)step );
        int32x4_t gl = from4( R.gl, R.dl ), gr = from4( R.gr, R.dr );
        int32x4_t dl2 = dl, dr2 = dr, gl2 = gl, gr2 = gr;
        if( STEREO )
        {
            dl2 = vdupq_n_s32( R.dl2 * 4 );
            dr2 = vdupq_n_s32( R.dr2 * 4 );
            gl2 = from4( R.gl2, R.dl2 );
            gr2 = from4( R.gr2, R.dr2 );
        }
        uint32_t  p     = R.p;
        int       n     = R.n;
        int32_t*  acc   = R.acc;
        int32x4_t l, r;
        do
        {
            const int32x4_t part = vshrq_n_s32( vandq_s32( vp, low ), 2 );
            const int32x4_t s    = between4( R.pcm, p, step, part );
            l  = times( s, gl );
            r  = times( s, gr );
            gl = vaddq_s32( gl, dl );
            gr = vaddq_s32( gr, dr );
            if( STEREO )
            {
                const int32x4_t s2 = between4( R.pcm2, p, step, part );
                l   = vaddq_s32( l, times( s2, gl2 ) );
                r   = vaddq_s32( r, times( s2, gr2 ) );
                gl2 = vaddq_s32( gl2, dl2 );
                gr2 = vaddq_s32( gr2, dr2 );
            }
            int32x4x2_t sum = vld2q_s32( acc );
            sum.val[0] = vaddq_s32( sum.val[0], l );
            sum.val[1] = vaddq_s32( sum.val[1], r );
            vst2q_s32( acc, sum );
            vp   = vaddq_s32( vp, dp );
            acc += 8;
            p   += step * 4;
            n   -= 4;
        }
        while( n >= 4 && p + step * 3 < R.end );

        const int done = R.n - n;
        R.gl += R.dl * done;
        R.gr += R.dr * done;
        if( STEREO )
        {
            R.gl2 += R.dl2 * done;
            R.gr2 += R.dr2 * done;
        }
        R.p   = p;
        R.n   = n;
        R.acc = acc;
        R.ol  = vgetq_lane_s32( l, 3 );
        R.orr = vgetq_lane_s32( r, 3 );
    }
#endif
    run_plain<STEREO>( R );
}

// Adds one voice to acc. False when it has played to its end.
template<bool STEREO>
static bool mix_voice( voice_control& C, voice_state& S, int32_t* acc )
{
    const int left  = get( C.left  ), right  = get( C.right  );
    const int left2 = STEREO ? get( C.left2 ) : 0, right2 = STEREO ? get( C.right2 ) : 0;
    const int dl    = ((left   << 8) - S.left  ) / VITA_MIX_GRAIN;
    const int dr    = ((right  << 8) - S.right ) / VITA_MIX_GRAIN;
    const int dl2   = ((left2  << 8) - S.left2 ) / VITA_MIX_GRAIN;
    const int dr2   = ((right2 << 8) - S.right2) / VITA_MIX_GRAIN;
    const bool silent = !(left | right | left2 | right2 | S.left | S.right | S.left2 | S.right2);
    const uint32_t step = get( C.step );
    const int blocks = (C.samples + BLOCK_SAMPLES - 1) / BLOCK_SAMPLES;
    const int valid  = C.ring ? get( C.valid ) : 0;
    span     R   = { S.pcm, S.pcm2, 0, 0, step, 0, S.left, S.right, S.left2, S.right2, dl, dr, dl2, dr2, 0, 0, NULL };
    int      ol = S.last_left, orr = S.last_right;
    uint32_t p  = S.pos;
    int      n  = VITA_MIX_GRAIN;
    bool     playing = true, dry = false;

    // A stream can play a block when that and the next one (its first sample is used) are there
    #define ARRIVED() ( !C.ring || S.block + 1 < valid || (S.block + 1 >= blocks && S.block < valid) )

    if( silent )                        // too far away to hear: only keeps its place
    {
        dry = !ARRIVED();
        if( !dry ) p += step * n;
        n = 0;
        ol = orr = 0;
    }

    for( ;; )
    {
        // Leave the blocks already played
        int count;
        for( ;; )
        {
            count = BLOCK_SAMPLES;
            if( !C.loop_end && C.samples - S.block * BLOCK_SAMPLES < count )
                count = C.samples - S.block * BLOCK_SAMPLES;
            if( (int)(p >> 16) < count )
                break;
            p -= (uint32_t)count << 16;
            S.block++;
            if( C.loop_end )
            {
                if( S.block >= C.loop_end )
                {
                    S.block   = C.loop_start;
                    S.looped += (C.loop_end - C.loop_start) * BLOCK_SAMPLES;
                }
            }
            else if( S.block * BLOCK_SAMPLES >= C.samples ) { playing = false; break; }
        }
        if( !n || !playing )
            break;

        if( S.loaded != S.block )
        {
            if( !ARRIVED() ) { dry = true; break; }
            int next = S.block + 1;
            if( C.loop_end ) { if( next >= C.loop_end ) next = C.loop_start; }
            else if( next * BLOCK_SAMPLES >= C.samples ) next = -1;
            load_block( C, C.data, S.block, next, count, S.pcm );
            if( STEREO ) load_block( C, C.data2, S.block, next, count, S.pcm2 );
            S.loaded = S.block;
        }

        R.p   = p;
        R.end = (uint32_t)count << 16;
        R.n   = n;
        R.acc = acc;
        run<STEREO>( R );
        p   = R.p;
        n   = R.n;
        acc = R.acc;
        ol  = R.ol;
        orr = R.orr;
    }
    #undef ARRIVED

    if( dry )
    {
        // The card is late: die away and wait here, so nothing of the stream is lost
        s_dry++;
        for( ; n; n--, acc += 2 )
        {
            ol  -= ol  / 32;  if( ol  > -32 && ol  < 32 ) ol  = 0;
            orr -= orr / 32;  if( orr > -32 && orr < 32 ) orr = 0;
            acc[0] += ol;
            acc[1] += orr;
        }
    }

    S.pos        = p;
    S.left       = left   << 8;         // exact, whatever the ramp's rounding left
    S.right      = right  << 8;
    S.left2      = left2  << 8;
    S.right2     = right2 << 8;
    S.last_left  = playing ? ol  : 0;    // an ended voice ran down to 0 by itself
    S.last_right = playing ? orr : 0;
    put( C.block,  S.block );
    put( C.played, playing ? S.looped + (unsigned)S.block * BLOCK_SAMPLES + (p >> 16) : (unsigned)C.samples );
    return playing;
}

// A voice stopped, paused or was replaced in the middle of a wave: fade what it left (no click)
static void leave_fade( voice_state& S )
{
    s_fade_left  += S.last_left;
    s_fade_right += S.last_right;
    S.last_left = S.last_right = 0;
}

// Many sounds at once add up to more than 16 bits hold: the limiter turns the whole mix down
// for a while instead of cutting the peaks off (harsh).
static vita_limiter s_limiter;

static void limit( const int32_t* acc, int16_t* out )
{
    if( s_limiter.Wanted == 0.0f )
        s_limiter.Init( 1.0f );
    s_limiter.Lowest = 1.0f;
    s_limiter.Apply( out, acc, VITA_MIX_GRAIN, 2 );
    s_quietest = s_limiter.Lowest;
}

static void mix_voices( int32_t* acc )
{
    memset( acc, 0, sizeof(int32_t) * VITA_MIX_GRAIN * 2 );
    int heard = 0;
    s_dry = 0;

    for( int v = 0; v < VITA_MIX_VOICES; v++ )
    {
        voice_control& C = s_control[v];
        voice_state&   S = s_state[v];

        // Say which voice is read, then look whether it still may be. vita_mixer_stop does the
        // opposite: clears active, then waits while this voice is read.
        put( s_mixing, v );
        if( get( C.active ) && !get( C.finished ) )
        {
            const unsigned play = get( C.play );
            if( S.play != play )
            {
                leave_fade( S );
                S.play   = play;
                S.block  = 0;
                S.loaded = -1;
                S.pos    = 0;
                S.looped = 0;
                S.left   = get( C.left  ) << 8;     // starts at its volume, no ramp
                S.right  = get( C.right ) << 8;
                S.left2  = C.data2 ? get( C.left2  ) << 8 : 0;
                S.right2 = C.data2 ? get( C.right2 ) << 8 : 0;
            }
            if( get( C.paused ) )
                leave_fade( S );
            else
            {
                if( !(C.data2 ? mix_voice<true>( C, S, acc ) : mix_voice<false>( C, S, acc )) )
                    put( C.finished, 1 );
                heard++;
            }
        }
        else
            leave_fade( S );
        put( s_mixing, -1 );
    }

    int fl = s_fade_left, fr = s_fade_right;
    if( fl | fr )
        for( int i = 0; i < VITA_MIX_GRAIN; i++ )
        {
            acc[i * 2 + 0] += fl;
            acc[i * 2 + 1] += fr;
            fl -= fl / 32;  if( fl > -32 && fl < 32 ) fl = 0;
            fr -= fr / 32;  if( fr > -32 && fr < 32 ) fr = 0;
        }
    s_fade_left  = fl;
    s_fade_right = fr;
    s_heard      = heard;
}

// The game is mixed for a TV: on the Vita's small speakers it is too quiet, and most of its
// low sound cannot be heard at all. For them the mix is made louder, without the bass below
// about 150 Hz, which would only make the limiter turn the rest down. Headphones and a TV
// get the original mix. config.ini GameGain: percent, 100 leaves the sound as it is.
static float s_boost    = 1.5f;
static int   s_speakers = 1;            // written by vita_mixer_speakers

static void boost( int32_t* acc )
{
    // High pass at 150 Hz and 48 kHz, 2nd order (Butterworth; RBJ audio EQ cookbook)
    static const float B = 0.9862119f, A1 = -1.9722337f, A2 = 0.9726140f;
    static float z1[2], z2[2];
    static float amount = 0.0f;         // 0 the original mix, 1 the one for the speakers
    if( s_boost == 1.0f )
        return;
    const float to = get( s_speakers ) ? 1.0f : 0.0f;
    const float d  = (to - amount) / VITA_MIX_GRAIN;    // no click when headphones go in or out
    for( int c = 0; c < 2; c++ )
    {
        float a = amount, y1 = z1[c], y2 = z2[c];
        int32_t* s = acc + c;
        for( int i = 0; i < VITA_MIX_GRAIN; i++, s += 2, a += d )
        {
            const float x = (float)*s;
            const float y = B * x + y1;
            y1 = -2.0f * B * x - A1 * y + y2;
            y2 = B * x - A2 * y;
            *s = (int32_t)( x + a * (y * s_boost - x) );
        }
        z1[c] = (y1 > -0.01f && y1 < 0.01f) ? 0.0f : y1;    // silence ends at 0
        z2[c] = (y2 > -0.01f && y2 < 0.01f) ? 0.0f : y2;
    }
    amount = to;
}

static void mix( int16_t* out )
{
    static int32_t acc[VITA_MIX_GRAIN * 2];
    mix_voices( acc );
    boost( acc );
    limit( acc, out );
}

// Compares the fast code with the plain code on made-up blocks. The differences found (0 is
// right), and in pass 0 / 1 only one of them runs, for timing.
static int check( int pass )
{
    static uint8_t block[BLOCK_BYTES];
    static int16_t pcm[2][BLOCK_SAMPLES + 1];
    static int32_t acc[2][(BLOCK_SAMPLES * 16 + 1) * 2];
    uint32_t seed = 12345;
    int wrong = 0;
    for( int turn = 0; turn < 48; turn++ )
    {
        #define RANDOM() ( seed = seed * 1664525u + 1013904223u, seed >> 8 )
        for( int i = 0; i < BLOCK_BYTES; i++ )
            block[i] = (uint8_t)RANDOM();
        block[2] %= 100;
        for( int i = 0; i < 2; i++ )
            pcm[i][BLOCK_SAMPLES] = (int16_t)RANDOM();
        pcm[0][BLOCK_SAMPLES] = pcm[1][BLOCK_SAMPLES];
        if( pass != 1 ) decode_plain( block, pcm[0] );
        if( pass != 0 ) decode_block( block, pcm[1] );
        if( pass == 2 ) wrong += memcmp( pcm[0], pcm[1], sizeof(pcm[0]) ) != 0;

        const bool stereo = turn % 4 == 3;
        const int  top    = 62000 << 8;
        span A = { pcm[0], pcm[0], RANDOM() & 0xFFFF, BLOCK_SAMPLES << 16, 20000 + RANDOM() % 60000, VITA_MIX_GRAIN,
                   (int)(RANDOM() % top), (int)(RANDOM() % top), (int)(RANDOM() % top), (int)(RANDOM() % top), 0, 0, 0, 0, 0, 0, acc[0] };
        A.dl  = ((int)(RANDOM() % top) - A.gl ) / VITA_MIX_GRAIN;
        A.dr  = ((int)(RANDOM() % top) - A.gr ) / VITA_MIX_GRAIN;
        A.dl2 = ((int)(RANDOM() % top) - A.gl2) / VITA_MIX_GRAIN;
        A.dr2 = ((int)(RANDOM() % top) - A.gr2) / VITA_MIX_GRAIN;
        #undef RANDOM
        span B = A;
        B.pcm = B.pcm2 = pcm[1];
        B.acc = acc[1];
        if( pass == 2 ) memset( acc, 0, sizeof(acc) );
        if( pass != 1 ) { if( stereo ) run_plain<true>( A ); else run_plain<false>( A ); }
        if( pass != 0 ) { if( stereo ) run<true>      ( B ); else run<false>      ( B ); }
        if( pass == 2 )
            wrong += memcmp( acc[0], acc[1], sizeof(acc[0]) ) != 0 || A.p != B.p || A.n != B.n || A.ol != B.ol || A.orr != B.orr ||
                     A.gl != B.gl || A.gr != B.gr || (stereo && (A.gl2 != B.gl2 || A.gr2 != B.gr2)) || A.acc - acc[0] != B.acc - acc[1];
    }
    return wrong;
}

static void wait_a_little( void );

//------------------------------------------------------------------------------

static int to_gain( float g )
{
    if( !(g > 0.0f) ) return 0;
    if( g > 1.9f    ) g = 1.9f;         // keeps sample x gain within 32 bits
    return (int)( g * 32768.0f );
}

static uint32_t to_step( int rate )
{
    if( rate < 0 )      rate = 0;
    if( rate > 192000 ) rate = 192000;  // about the most the Xbox played
    return (uint32_t)( ((uint64_t)rate << 16) / VITA_MIX_RATE );
}

// The rest of a start: everything but the data is set, the voice is stopped
static unsigned begin( voice_control& C, int rate, float left, float right, float left2, float right2 )
{
    put( C.step, to_step( rate ) );
    C.paused = 0;
    put( C.left,   to_gain( left   ) );
    put( C.right,  to_gain( right  ) );
    put( C.left2,  to_gain( left2  ) );
    put( C.right2, to_gain( right2 ) );
    put( C.block,  0 );
    put( C.played, 0u );
    put( C.finished, (C.samples <= 0 || rate <= 0) ? 1 : 0 );
    put( C.play, C.play + 1 );
    put( C.active, 1 );
    return C.play;
}

unsigned vita_mixer_play( int voice, const void* adpcm, int bytes, int samples,
                          bool looped, int loop_start, int loop_end, int rate, float left, float right )
{
    vita_mixer_stop( voice );
    voice_control& C = s_control[voice];
    const int blocks = bytes / BLOCK_BYTES;
    if( samples > blocks * BLOCK_SAMPLES )
        samples = blocks * BLOCK_SAMPLES;
    C.data       = (const uint8_t*)adpcm;
    C.data2      = NULL;
    C.ring       = 0;
    C.samples    = samples;
    C.loop_start = 0;
    C.loop_end   = 0;
    if( looped )
    {
        // Whole blocks, rounded down, as SetLoopRegion in audio_hardware_xbox.cpp
        C.loop_start = loop_start / BLOCK_SAMPLES;
        C.loop_end   = loop_end   / BLOCK_SAMPLES;
        if( C.loop_end > blocks ) C.loop_end = blocks;
        if( C.loop_start < 0 || C.loop_start >= C.loop_end ) { C.loop_start = 0; C.loop_end = blocks; }
    }
    return begin( C, rate, left, right, 0.0f, 0.0f );
}

unsigned vita_mixer_stream( int voice, const void* ring, const void* ring2, int bytes, int valid, int samples,
                            int rate, float left, float right, float left2, float right2 )
{
    vita_mixer_stop( voice );
    voice_control& C = s_control[voice];
    C.data       = (const uint8_t*)ring;
    C.data2      = (const uint8_t*)ring2;
    C.ring       = bytes / BLOCK_BYTES;
    C.samples    = samples;
    C.loop_start = 0;
    C.loop_end   = 0;
    put( C.valid, valid );
    return begin( C, rate, left, right, left2, right2 );
}

void vita_mixer_fill ( int voice, int valid )   { put( s_control[voice].valid, valid ); }
int  vita_mixer_block( int voice )              { return get( s_control[voice].block ); }

static bool is_play( const voice_control& C, unsigned play ) { return get( C.active ) && get( C.play ) == play; }

unsigned vita_mixer_played( int voice, unsigned play )
{
    const voice_control& C = s_control[voice];
    return is_play( C, play ) ? get( C.played ) : 0;
}

void vita_mixer_gain2( int voice, unsigned play, float left, float right )
{
    voice_control& C = s_control[voice];
    if( !is_play( C, play ) )
        return;
    put( C.left2,  to_gain( left  ) );
    put( C.right2, to_gain( right ) );
}

void vita_mixer_gain( int voice, float left, float right )
{
    put( s_control[voice].left,  to_gain( left  ) );
    put( s_control[voice].right, to_gain( right ) );
}

void vita_mixer_rate ( int voice, int rate )    { put( s_control[voice].step, to_step( rate ) ); }
void vita_mixer_speakers( bool on )             { put( s_speakers, on ? 1 : 0 ); }
void vita_mixer_pause( int voice, bool paused ) { put( s_control[voice].paused, paused ? 1 : 0 ); }
bool vita_mixer_finished( int voice, unsigned play )
{
    const voice_control& C = s_control[voice];
    return !is_play( C, play ) || get( C.finished );
}

void vita_mixer_stop( int voice )
{
    put( s_control[voice].active, 0 );
    while( get( s_mixing ) == voice )
        wait_a_little();
}

//------------------------------------------------------------------------------
#if !defined(VITA_MIXER_TEST)

#include <psp2/audioout.h>
#include <psp2/kernel/cpu.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include "vita_log.hpp"

void vita_thread_Register( int Uid, const char* pName );    // vita_engine.cpp (dev thread-time report)
int  vita_thread_Find( const char* pName );
int  vita_config_Int( const char* key, int def );

static void wait_a_little( void ) { sceKernelDelayThread( 20 ); }

static int      s_port = -1;
static int16_t  s_out[2][VITA_MIX_GRAIN * 2] __attribute__((aligned(64)));

// Counted by the mixer, logged and cleared by the main thread. A lost count does not matter.
static volatile unsigned s_mixes, s_mix_us, s_mix_max, s_voices, s_voices_max, s_late, s_failed, s_limited, s_waits;
static volatile float    s_lowest = 1.0f;
static volatile int      s_error;

// config.ini MixerCore: 1 only core 0 (default), 0 any core, 2 A/B per timing report. Left alone
// the system runs the mixer on the cores of the game and render threads, not on the free core 0:
// about 1 ms per frame in big fights. The main thread sets it, right after a report.
static SceUID            s_thread = -1;
static int               s_core_mode, s_any_mask;
static bool              s_pinned;
static volatile unsigned s_on_core[4], s_span_max;      // mixes per core; start of a mix to the end of the next, us

// Dev: did a mix take the core of the game [0] or render [1] thread? Such a thread is "ready"
// (it could run but has no core) at the start or the end of the mix.
#if !defined(X_RETAIL)
static volatile SceUID   s_other[2] = { -1, -1 };
static volatile unsigned s_ready0[2], s_ready1[2];
static unsigned          s_preempts[2];                 // the kernel's counts at the last report

static void count_ready( volatile unsigned* count )
{
    for( int i = 0; i < 2; i++ )
    {
        SceKernelThreadInfo info;
        info.size = sizeof(info);
        if( s_other[i] >= 0 && sceKernelGetThreadInfo( s_other[i], &info ) >= 0 && info.status == SCE_THREAD_READY )
            count[i]++;
    }
}
#endif

static void pin( bool on )
{
    const int r = sceKernelChangeThreadCpuAffinityMask( s_thread, on ? SCE_KERNEL_CPU_MASK_USER_0 : s_any_mask );
    if( r < 0 )
        vita_log( VB_INFO, "mixer: the core could not be set (0x%08X)", r );
    else
        s_pinned = on;
}

static int mixer_thread( SceSize, void* )
{
    const unsigned grain_us = VITA_MIX_GRAIN * 1000000u / VITA_MIX_RATE;
    SceUInt64      before   = 0;        // start of the mix before
    {
        check( 0 ), check( 1 );         // warm up
        const SceUInt64 t0 = sceKernelGetProcessTimeWide();
        check( 0 );
        const SceUInt64 t1 = sceKernelGetProcessTimeWide();
        check( 1 );
        const SceUInt64 t2 = sceKernelGetProcessTimeWide();
        const int wrong = check( 2 );
        vita_log( VB_INFO, "mixer: check of the fast code: %d of 96 results differ from the plain code (0 is right); %u us, plain %u us",
                  wrong, (unsigned)(t2 - t1), (unsigned)(t1 - t0) );
    }
    for( unsigned turn = 0; ; turn ^= 1 )
    {
#if !defined(X_RETAIL)
        count_ready( s_ready0 );
#endif
        const SceUInt64 t0 = sceKernelGetProcessTimeWide();
        mix( s_out[turn] );
        const SceUInt64 t1 = sceKernelGetProcessTimeWide();
        const unsigned us   = (unsigned)( t1 - t0 );
        const unsigned span = before ? (unsigned)( t1 - before ) : 0;
        before = t0;
#if !defined(X_RETAIL)
        count_ready( s_ready1 );
#endif
        s_on_core[ sceKernelGetCpuId() & 3 ]++;
        if( span > s_span_max )        s_span_max   = span;
        s_mixes++;
        s_mix_us += us;
        s_voices += s_heard;
        if( s_quietest < 1.0f )       s_limited++;
        if( s_quietest < s_lowest )   s_lowest = s_quietest;
        s_waits  += s_dry;
        if( us > s_mix_max )           s_mix_max    = us;
        if( (unsigned)s_heard > s_voices_max ) s_voices_max = s_heard;
        // The buffer before it ran out: this mix took too long, or began too late
        if( us > grain_us || span > 2 * grain_us ) s_late++;

        // Returns when the buffer before this one has played. After an error it returns at
        // once: wait, or this thread would starve everything below it.
        const int r = sceAudioOutOutput( s_port, s_out[turn] );
        if( r < 0 )
        {
            s_failed++;
            s_error = r;
            sceKernelDelayThread( grain_us );
        }
    }
    return 0;
}

bool vita_mixer_start( void )
{
    static bool s_tried = false;
    if( s_tried )
        return s_port >= 0;
    s_tried = true;

    int percent = vita_config_Int( "GameGain", 150 );
    percent = percent < 100 ? 100 : percent > 800 ? 800 : percent;
    s_boost = percent / 100.0f;
    vita_log( VB_INFO, "mixer: GameGain = %d%% on the Vita's speakers", percent );

    const int port = sceAudioOutOpenPort( SCE_AUDIO_OUT_PORT_TYPE_MAIN, VITA_MIX_GRAIN, VITA_MIX_RATE, SCE_AUDIO_OUT_MODE_STEREO );
    if( port < 0 )
    {
        vita_log( VB_INFO, "mixer: sceAudioOutOpenPort failed (0x%08X): no sound", port );
        return false;
    }
    // Above the game, Render (127) and the engine's audio threads (123): it runs briefly and
    // on time. The others are not pinned; this one is, by MixerCore.
    const SceUID t = sceKernelCreateThread( "area51_mixer", mixer_thread, 100, 32 * 1024, 0, 0, NULL );
    if( t < 0 )
    {
        vita_log( VB_INFO, "mixer: no thread (0x%08X): no sound", t );
        sceAudioOutReleasePort( port );
        return false;
    }
    s_thread    = t;
    s_any_mask  = sceKernelGetThreadCpuAffinityMask( t );
    if( s_any_mask <= 0 )
        s_any_mask = SCE_KERNEL_CPU_MASK_USER_ALL;
    s_core_mode = vita_config_Int( "MixerCore", 1 );
    vita_log( VB_INFO, "mixer: MixerCore = %d (1 only core 0, 0 any core, 2 A/B per timing report)", s_core_mode );
    s_port = port;
    const int r = sceKernelStartThread( t, 0, NULL );
    if( r < 0 )
    {
        vita_log( VB_INFO, "mixer: the thread did not start (0x%08X): no sound", r );
        s_port = -1;
        sceKernelDeleteThread( t );
        sceAudioOutReleasePort( port );
        return false;
    }
    if( s_core_mode == 1 )
        pin( true );        // only now: starting a thread puts back the mask it was created with
    vita_thread_Register( t, "Audio mixer" );
    vita_log( VB_INFO, "mixer: on, %d voices, %d samples at %d Hz per mix", (int)VITA_MIX_VOICES, (int)VITA_MIX_GRAIN, (int)VITA_MIX_RATE );
    return true;
}

void vita_mixer_log( void )
{
    const unsigned n = s_mixes;
    if( s_port < 0 || !n )
        return;
    const float mean = (float)s_mix_us / (float)n;
    vita_log( VB_INFO, "mixer: %u mixes, %.2f ms each (max %.2f), %.2f ms per 16.7 ms frame; voices %.1f (max %u); limiter on in %.1f%% of them (down to %.0f%%); streams dry %u times; %u late, %u failed (last 0x%08X)",
              n, mean / 1000.0f, s_mix_max / 1000.0f, mean * 16.667f / (VITA_MIX_GRAIN * 1000.0f / VITA_MIX_RATE) / 1000.0f,
              (float)s_voices / (float)n, s_voices_max, s_limited * 100.0f / (float)n, s_lowest * 100.0f, s_waits, s_late, s_failed, s_error );
    vita_log( VB_INFO, "mixer core: %s; mixes on core 0: %u, 1: %u, 2: %u; longest from the start of a mix to the end of the next %.1f ms (over %.1f: a gap in the sound)",
              s_pinned ? "PINNED to 0" : "ANY", s_on_core[0], s_on_core[1], s_on_core[2], s_span_max / 1000.0f,
              2000.0f * VITA_MIX_GRAIN / VITA_MIX_RATE );
#if !defined(X_RETAIL)
    // The kernel's count is of every thread that took the core, not only the mixer
    unsigned preempts[2] = { 0, 0 };
    for( int i = 0; i < 2; i++ )
    {
        SceKernelThreadInfo info;
        info.size = sizeof(info);
        if( s_other[i] < 0 || sceKernelGetThreadInfo( s_other[i], &info ) < 0 )
            continue;
        preempts[i]   = info.threadPreemptCount - s_preempts[i];
        s_preempts[i] = info.threadPreemptCount;
    }
    vita_log( VB_INFO, "mixer core: without a core at the start / end of a mix: game %u / %u, Render %u / %u of %u mixes; lost their core to any thread: game %u, Render %u times",
              s_ready0[0], s_ready1[0], s_ready0[1], s_ready1[1], n, preempts[0], preempts[1] );
    s_ready0[0] = s_ready0[1] = s_ready1[0] = s_ready1[1] = 0;
    s_other[0] = sceKernelGetThreadId();        // the game thread writes this report
    s_other[1] = vita_thread_Find( "Render" );
#endif
    s_on_core[0] = s_on_core[1] = s_on_core[2] = s_on_core[3] = s_span_max = 0;
    s_mixes = s_mix_us = s_mix_max = s_voices = s_voices_max = s_late = s_failed = s_limited = s_waits = 0;
    s_lowest = 1.0f;
    if( s_core_mode == 2 )
        pin( !s_pinned );
}

#endif
