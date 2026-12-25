//==============================================================================
//  movieplayer_vita.hpp -- Vita movie player (same interface as the Bink one).
//
//  Plays ux0:data/area51/movies/<Name>.mp4: the disc's Bink movies converted to
//  H.264 + AAC on the PC (vita/scripts/convert_movies.py), decoded by the
//  hardware through sceAvPlayer. Without the file Open() fails and the game
//  goes on as without movies.
//==============================================================================
#ifndef MOVIEPLAYER_VITA_HPP
#define MOVIEPLAYER_VITA_HPP

#ifndef TARGET_VITA
#error This is not for this target platform. Check dependancy rules.
#endif

#include "Entropy.hpp"

class movie_private
{
public:
                    movie_private   (void);
    void            Init            (void);
    xbool           Open            (const char* pFilename,xbool PlayResident,xbool IsLooped );
    void            Close           (void);
    void            Kill            (void);
    void            Shutdown        (void);
    s32             GetWidth        (void)      { return m_Width;           }
    s32             GetHeight       (void)      { return m_Height;          }
    xbool           IsRunning       (void)      { return m_IsRunning;       }
    xbool           IsFinished      (void)      { return m_IsFinished;      }
    s32             GetCurrentFrame (void)      { return m_CurrentFrame;    }
    s32             GetFrameCount   (void)      { return m_FrameCount;      }
    void            ReleaseBitmap   (xbitmap* pBitmap);
    s32             GetBitmapCount  (void)      { return m_nBitmaps;        }
    xbitmap*        Decode          (void);     // draws the frame that is due; NULL, as on the Xbox
    void            SetLanguage     (s32 Language)  { m_Language = Language;}   // the file holds one language
    void            SetVolume       (f32 Volume);
    void            Pause           (void);
    void            Resume          (void);
    xbool           CachingComplete ( void )    { return TRUE;              }
    void            SetPos          ( vector3& Pos ){ m_Pos = Pos; }            // not used, as on the Xbox

private:
    xbool           Start           (void);
    void            Stop            (void);

    xbool           m_IsRunning;
    xbool           m_IsFinished;
    xbool           m_IsLooped;
    xbool           m_IsPaused;
    s32             m_nBitmaps;
    s32             m_Width;
    s32             m_Height;
    s32             m_CurrentFrame;
    s32             m_FrameCount;
    f32             m_Volume;
    s32             m_Language;
    vector3         m_Pos;
};

#endif // MOVIEPLAYER_VITA_HPP
