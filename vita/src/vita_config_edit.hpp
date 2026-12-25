//==============================================================================
//  vita_config_edit.hpp -- change one "Key = number" line in config.ini's text
//
//  Everything else stays as it is: other lines, comments, line ends. Plain C,
//  no Vita calls: vita/tests/test_config_edit.cpp runs it on the PC.
//==============================================================================

#ifndef VITA_CONFIG_EDIT_HPP
#define VITA_CONFIG_EDIT_HPP

#include <stdio.h>
#include <string.h>

// Where the value of Key starts (after '=' and blanks), or NULL. Finds the
// same line as ReadConfigInt (vita_engine.cpp): the first one with that key.
static const char* config_find_value( const char* pText, const char* pKey )
{
    const size_t KeyLen = strlen( pKey );
    for( const char* p = pText; p && *p; )
    {
        while( *p == ' ' || *p == '\t' ) p++;
        if( !strncmp( p, pKey, KeyLen ) )
        {
            const char* q = p + KeyLen;
            while( *q == ' ' || *q == '\t' ) q++;
            if( *q == '=' )
            {
                q++;
                while( *q == ' ' || *q == '\t' ) q++;
                return q;
            }
        }
        p = strchr( p, '\n' );
        if( p ) p++;
    }
    return NULL;
}

// Writes pText with Key = Value into pOut. Returns the new length, or -1 if it
// does not fit in OutSize (terminator included).
static int config_set_int( const char* pText, const char* pKey, int Value, char* pOut, int OutSize )
{
    char        Line[96];
    const int   TextLen = (int)strlen( pText );
    const char* pValue  = config_find_value( pText, pKey );
    int         Keep, Skip, LineLen;

    if( pValue )
    {
        // Only the old value goes: a comment behind it stays
        Keep    = (int)(pValue - pText);
        Skip    = (int)strcspn( pValue, " \t\r\n;#" );
        LineLen = snprintf( Line, sizeof(Line), "%d", Value );
    }
    else
    {
        // New line at the end, with the file's own line end
        const char* pEOL = (strstr( pText, "\r\n" ) || !strchr( pText, '\n' )) ? "\r\n" : "\n";
        const bool  bGap = (TextLen > 0) && (pText[TextLen-1] != '\n');
        Keep    = TextLen;
        Skip    = 0;
        LineLen = snprintf( Line, sizeof(Line), "%s%s = %d%s", bGap ? pEOL : "", pKey, Value, pEOL );
    }

    const int NewLen = TextLen - Skip + LineLen;
    if( LineLen < 0 || LineLen >= (int)sizeof(Line) || NewLen >= OutSize )
        return -1;
    memcpy( pOut, pText, Keep );
    memcpy( pOut + Keep, Line, LineLen );
    memcpy( pOut + Keep + LineLen, pText + Keep + Skip, TextLen - Keep - Skip + 1 );
    return NewLen;
}

#endif // VITA_CONFIG_EDIT_HPP
