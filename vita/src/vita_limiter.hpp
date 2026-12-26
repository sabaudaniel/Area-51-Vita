// vita_limiter.hpp -- makes sound louder, or keeps a loud mix within 16 bits, without clipping
// it. Used by the game's mixer (vita_mixer.cpp) and the movies (movieplayer_vita.cpp).
//
// It works in pieces of 64 samples and is AHEAD pieces (11 ms) behind its input, so it knows a
// peak early enough to turn the sound down in a glide, and it turns it up again slowly. Quick
// changes of the volume would be heard as a rough, distorted voice.
//
// allowed: the most gain a piece bears. low: the lowest allowed of the last AHEAD + 1 pieces,
// rising slowly. The gain is the mean of the last AHEAD of those, so it is at or below what
// each piece allows at both of its ends, and runs in a straight line between them.
//
// Needs nothing else, so that it can be tried on a PC with the real sound.
#ifndef VITA_LIMITER_HPP
#define VITA_LIMITER_HPP

#include <string.h>

struct vita_limiter
{
    enum { PIECE = 64, AHEAD = 8 };

    float   Wanted;                             // the gain when nothing is too loud
    float   Now;
    float   Low;
    float   Allowed[AHEAD + 1];                 // rings
    float   Lows[AHEAD];
    int     Held[AHEAD][PIECE * 2];
    int     At, AtAllowed;
    int     Pieces, Limited;                    // for the log
    float   Lowest;

    void Init( float Gain )
    {
        memset( this, 0, sizeof(*this) );
        Wanted = Now = Low = Lowest = Gain;
        for( int i = 0; i <= AHEAD; i++ ) Allowed[i] = Gain;
        for( int i = 0; i <  AHEAD; i++ ) Lows[i]    = Gain;
    }

    // Samples: per channel, a multiple of PIECE
    template<class T> void Apply( short* pOut, const T* pIn, int Samples, int Channels )
    {
        const float LOUDEST = 32000.0f;
        const float RISE    = 0.004f;           // of the way back per piece: about 0.35 s
        const int   Count   = PIECE * Channels;
        for( int n = 0; n < Samples; n += PIECE, pIn += Count, pOut += Count )
        {
            int Peak = 0;
            for( int i = 0; i < Count; i++ )
            {
                const int a = (pIn[i] < 0) ? -(int)pIn[i] : (int)pIn[i];
                if( a > Peak ) Peak = a;
            }
            Allowed[AtAllowed] = (Peak * Wanted > LOUDEST) ? LOUDEST / Peak : Wanted;
            AtAllowed = (AtAllowed + 1) % (AHEAD + 1);

            Low += (Wanted - Low) * RISE;
            if( Low > Wanted * 0.9999f ) Low = Wanted;
            for( int i = 0; i <= AHEAD; i++ )
                if( Allowed[i] < Low ) Low = Allowed[i];

            int* pHeld = Held[At];
            Lows[At]   = Low;
            At         = (At + 1) % AHEAD;
            float Sum = 0.0f;
            bool  bFree = true;
            for( int i = 0; i < AHEAD; i++ )
            {
                Sum += Lows[i];
                bFree = bFree && (Lows[i] == Wanted);
            }
            const float To = bFree ? Wanted : Sum / AHEAD;

            if( Now == 1.0f && To == 1.0f )
                for( int i = 0; i < Count; i++ )
                    pOut[i] = (short)pHeld[i];
            else
            {
                const float Step = (To - Now) / (float)PIECE;
                float g = Now;
                for( int i = 0; i < Count; i += Channels, g += Step )
                    for( int c = 0; c < Channels; c++ )
                        pOut[i + c] = (short)( (float)pHeld[i + c] * g );
            }
            for( int i = 0; i < Count; i++ )
                pHeld[i] = pIn[i];

            Now = To;
            Pieces++;
            if( To < Wanted ) Limited++;
            if( To < Lowest ) Lowest = To;
        }
    }
};

#endif
