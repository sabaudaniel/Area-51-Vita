//==============================================================================
//  movie_gain_vita.hpp -- makes a movie's sound louder without clipping it.
//
//  An audio port can only turn sound down, so the samples are multiplied. Most
//  movies already peak near full scale: a limiter like the one in vita_mixer.cpp
//  turns the peaks down just in time and slowly up again. It works in pieces of
//  64 samples and is one piece (1.3 ms) behind. The gain runs in a straight line
//  over a piece and both ends are low enough for that piece's peak.
//
//  Needs nothing else, so that it can be tried on a PC with the real sound.
//==============================================================================
#ifndef MOVIE_GAIN_VITA_HPP
#define MOVIE_GAIN_VITA_HPP

#include <string.h>

struct movie_gain
{
    enum { PIECE = 64 };                    // samples per channel; a port's block is a multiple of it

    float   Wanted;                         // 1.0 = as it is in the file
    float   Now;
    float   HeldAllowed;
    short   Held[PIECE * 2];                // the piece not yet output
    int     Pieces, Limited;                // for the log
    float   Lowest;

    void Init( float Gain )
    {
        memset( this, 0, sizeof(*this) );
        Wanted = Now = HeldAllowed = Lowest = Gain;
    }

    float Allowed( const short* p, int Count ) const
    {
        int Peak = 0;
        for( int i = 0; i < Count; i++ )
        {
            const int a = (p[i] < 0) ? -p[i] : p[i];
            if( a > Peak ) Peak = a;
        }
        return (Peak * Wanted > 32000.0f) ? 32000.0f / Peak : Wanted;
    }

    // Samples: per channel, a multiple of PIECE
    void Apply( short* pOut, const short* pIn, int Samples, int Channels )
    {
        const int Count = PIECE * Channels;
        for( int n = 0; n < Samples; n += PIECE, pIn += Count, pOut += Count )
        {
            const float Next = Allowed( pIn, Count );
            float To = Now + (Wanted - Now) * 0.009f;       // back up in about 0.15 s
            if( To > Wanted * 0.9999f ) To = Wanted;
            if( To > HeldAllowed )      To = HeldAllowed;
            if( To > Next )             To = Next;

            const float Step = (To - Now) / (float)PIECE;
            float g = Now;
            for( int i = 0; i < Count; i += Channels, g += Step )
                for( int c = 0; c < Channels; c++ )
                    pOut[i + c] = (short)( Held[i + c] * g );

            Now         = To;
            HeldAllowed = Next;
            memcpy( Held, pIn, Count * sizeof(short) );
            Pieces++;
            if( To < Wanted ) Limited++;
            if( To < Lowest ) Lowest = To;
        }
    }
};

#endif
