// vita_input.cpp -- see vita_input.hpp.
#include "vita_input.hpp"
#include "vita_log.hpp"

#include <psp2/ctrl.h>
#include <psp2/touch.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

// Active area of each panel in its own units (front is 2x the screen, the
// rear panel is shorter). Read from the firmware rather than hard-coded.
struct panel { int min_x, min_y, max_x, max_y; };
static panel    s_front, s_back;
static uint32_t s_prev_held;

// Touch zones keep state between frames so a finger near a boundary does not
// flicker between two buttons (see vita_touch_zones).
struct touch_zone_state
{
    uint32_t held;              // VPAD_L2/R2/L3/R3 bits currently held via touch
    int      back_id[2];        // touch ids that started a rear press (-1 = none)
    int      back_bit[2];       // the button each of those ids owns
};
static touch_zone_state s_zones = { 0, { -1, -1 }, { 0, 0 } };

static void read_panel( SceUInt32 port, panel& p )
{
    SceTouchPanelInfo info;
    memset( &info, 0, sizeof(info) );
    sceTouchGetPanelInfo( port, &info );
    p.min_x = info.minAaX; p.min_y = info.minAaY;
    p.max_x = info.maxAaX; p.max_y = info.maxAaY;
}

void vita_input_init( void )
{
    sceCtrlSetSamplingMode( SCE_CTRL_MODE_ANALOG_WIDE );
    int rf = sceTouchSetSamplingState( SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START );
    int rb = sceTouchSetSamplingState( SCE_TOUCH_PORT_BACK,  SCE_TOUCH_SAMPLING_STATE_START );
    // SDL's Vita backend and the VitaSDK touch sample both enable force
    // reporting on both panels; rear touch works for them and not (yet) for us.
    int ff = sceTouchEnableTouchForce( SCE_TOUCH_PORT_FRONT );
    int fb = sceTouchEnableTouchForce( SCE_TOUCH_PORT_BACK );
    read_panel( SCE_TOUCH_PORT_FRONT, s_front );
    read_panel( SCE_TOUCH_PORT_BACK,  s_back );
    vita_log( VB_INFO, "input: front panel %d..%d x %d..%d (sampling 0x%08X, force 0x%08X), "
              "rear panel %d..%d x %d..%d (sampling 0x%08X, force 0x%08X)",
              s_front.min_x, s_front.max_x, s_front.min_y, s_front.max_y, rf, ff,
              s_back.min_x, s_back.max_x, s_back.min_y, s_back.max_y, rb, fb );
}

// Map one stick axis (0..255, centre 128) to -1..1 with a radial-ish dead zone.
static float axis( uint8_t v )
{
    const float dead = 0.15f;
    float f = ((int)v - 128) / 127.0f;
    if( f >  1.0f ) f =  1.0f;
    if( f < -1.0f ) f = -1.0f;
    if( fabsf( f ) < dead ) return 0.0f;
    return (f > 0 ? f - dead : f + dead) / (1.0f - dead);
}

// Decide which of VPAD_L2, VPAD_R2 (rear panel) and VPAD_L3, VPAD_R3 (front
// panel corners) are held this frame, from this frame's touch reports.
//
// front/back: this frame's reports (report[i].x/.y in panel units, .id stable
// for as long as a finger stays down). fp/bp: each panel's active area.
// state: persists across frames; state.held is the result.
// ---- Touch tunables: first guesses, to be adjusted from play-testing. ----
// Rear panel: ignore touches that *start* in the top or bottom band, where the
// fingers rest while holding the Vita.
static const bool  REAR_IGNORE_EDGES  = true;
static const float REAR_EDGE_FRAC     = 0.15f;  // each band = 15% of rear panel height
// Front panel: L3/R3 corner size as a fraction of the panel.
static const float CORNER_W_FRAC      = 0.15f;
static const float CORNER_H_FRAC      = 0.15f;

static bool report_present( const SceTouchData& d, int id )
{
    for( unsigned i = 0; i < d.reportNum; i++ )
        if( d.report[i].id == id )
            return true;
    return false;
}

static void vita_touch_zones( const SceTouchData& front, const SceTouchData& back,
                              const panel& fp, const panel& bp, touch_zone_state& state )
{
    uint32_t held = 0;

    // Rear -> L2 / R2. A finger owns the button it started on until it lifts,
    // so resting on the centre line never flickers, and sliding into an edge
    // band after a valid start keeps the press.
    for( int s = 0; s < 2; s++ )
        if( state.back_id[s] >= 0 && !report_present( back, state.back_id[s] ) )
            state.back_id[s] = -1;

    const int rear_h   = bp.max_y - bp.min_y;
    const int edge     = REAR_IGNORE_EDGES ? (int)(rear_h * REAR_EDGE_FRAC) : 0;
    const int mid_x    = (bp.min_x + bp.max_x) / 2;
    for( unsigned i = 0; i < back.reportNum; i++ )
    {
        const SceTouchReport& r = back.report[i];
        if( state.back_id[0] == r.id || state.back_id[1] == r.id )
            continue;                                   // already owns a button
        if( r.y < bp.min_y + edge || r.y > bp.max_y - edge )
            continue;                                   // resting grip, not a press
        int slot = (state.back_id[0] < 0) ? 0 : (state.back_id[1] < 0) ? 1 : -1;
        if( slot < 0 )
            continue;                                   // two fingers already pressing
        state.back_id[slot]  = r.id;
        state.back_bit[slot] = (r.x < mid_x) ? VPAD_L2 : VPAD_R2;
    }
    for( int s = 0; s < 2; s++ )
        if( state.back_id[s] >= 0 )
            held |= state.back_bit[s];

    // Front corners: top-left/top-right = L2/R2 (stand-in while the rear pad
    // returns blank reports), bottom-left/bottom-right = L3/R3. The corners
    // are far apart, so no ownership tracking is needed here.
    const int cw = (int)((fp.max_x - fp.min_x) * CORNER_W_FRAC);
    const int ch = (int)((fp.max_y - fp.min_y) * CORNER_H_FRAC);
    for( unsigned i = 0; i < front.reportNum; i++ )
    {
        const SceTouchReport& r = front.report[i];
        const bool top    = r.y < fp.min_y + ch;
        const bool bottom = r.y > fp.max_y - ch;
        if( !top && !bottom )
            continue;
        if( r.x < fp.min_x + cw )       held |= top ? VPAD_L2 : VPAD_L3;
        else if( r.x > fp.max_x - cw )  held |= top ? VPAD_R2 : VPAD_R3;
    }

    state.held = held;
}

void vita_input_poll( vita_pad& pad )
{
    SceCtrlData ctrl;
    sceCtrlPeekBufferPositive( 0, &ctrl, 1 );

    SceTouchData front, back;
    memset( &front, 0, sizeof(front) );
    memset( &back,  0, sizeof(back) );
    int pf = sceTouchPeek( SCE_TOUCH_PORT_FRONT, &front, 1 );
    int pb = sceTouchPeek( SCE_TOUCH_PORT_BACK,  &back,  1 );
    if( pf < 0 ) front.reportNum = 0;
    if( pb < 0 ) back.reportNum  = 0;
    vita_touch_zones( front, back, s_front, s_back, s_zones );

#if !defined(X_RETAIL)
    // Rear-touch diagnostics: log every change in what the rear panel reports
    // and what the zones made of it, so a lost press can be traced to
    // "no reports", "rejected as grip" or "zone logic".
    {
        static int      s_last_pb = 1, s_last_num = -1, s_lines;
        static uint32_t s_last_bits;
        uint32_t bits = s_zones.held & (VPAD_L2 | VPAD_R2);
        if( s_lines < 300 && (pb != s_last_pb || (int)back.reportNum != s_last_num || bits != s_last_bits) )
        {
            s_lines++;
            const int edge = REAR_IGNORE_EDGES ? (int)((s_back.max_y - s_back.min_y) * REAR_EDGE_FRAC) : 0;
            if( back.reportNum == 0 )
                vita_log( VB_INFO, "rear: peek 0x%08X, 0 reports, L2 %d R2 %d", pb,
                          !!(bits & VPAD_L2), !!(bits & VPAD_R2) );
            else
                vita_log( VB_INFO, "rear: peek 0x%08X, %d report(s), first id %d at %d,%d (valid y %d..%d), "
                          "L2 %d R2 %d, slots %d/%d", pb, back.reportNum, back.report[0].id,
                          back.report[0].x, back.report[0].y, s_back.min_y + edge, s_back.max_y - edge,
                          !!(bits & VPAD_L2), !!(bits & VPAD_R2), s_zones.back_id[0], s_zones.back_id[1] );
            s_last_pb = pb; s_last_num = (int)back.reportNum; s_last_bits = bits;
        }

        // Once a second, every report on both panels with its timestamp: shows
        // whether rear reports are real fingers (positions move, timestamp
        // advances) or stuck ones that fill all 4 rear slots.
        static SceUInt64 s_next_dump;
        static int       s_dumps;
        if( s_dumps < 60 && back.timeStamp >= s_next_dump && (back.reportNum > 0 || front.reportNum > 0) )
        {
            s_dumps++;
            s_next_dump = back.timeStamp + 1000000;
            // All 8 slots, not just reportNum, with the info flags: shows
            // whether real touches land past the 4 blank ones.
            char line[320];
            int  n = 0;
            for( unsigned i = 0; i < SCE_TOUCH_MAX_REPORT; i++ )
                n += snprintf( line + n, sizeof(line) - n, " [id %d %d,%d f%d i%X]", back.report[i].id,
                               back.report[i].x, back.report[i].y, back.report[i].force, back.report[i].info );
            vita_log( VB_INFO, "rear dump: t %llu us, status %u, %u report(s):%s | front %u report(s)%s",
                      (unsigned long long)back.timeStamp, (unsigned)back.status, (unsigned)back.reportNum,
                      n ? line : "", (unsigned)front.reportNum,
                      front.reportNum ? "" : "" );
            if( front.reportNum )
                vita_log( VB_INFO, "front dump: first id %d at %d,%d", front.report[0].id,
                          front.report[0].x, front.report[0].y );
        }
    }
#endif
    pad.raw_front = front.reportNum;
    pad.raw_back  = back.reportNum;

    static const struct { uint32_t sce, vpad; } map[] = {
        { SCE_CTRL_CROSS,  VPAD_CROSS }, { SCE_CTRL_CIRCLE,   VPAD_CIRCLE },
        { SCE_CTRL_SQUARE, VPAD_SQUARE }, { SCE_CTRL_TRIANGLE, VPAD_TRIANGLE },
        { SCE_CTRL_LTRIGGER, VPAD_L1 },  { SCE_CTRL_RTRIGGER, VPAD_R1 },
        { SCE_CTRL_UP,    VPAD_UP },     { SCE_CTRL_DOWN,     VPAD_DOWN },
        { SCE_CTRL_LEFT,  VPAD_LEFT },   { SCE_CTRL_RIGHT,    VPAD_RIGHT },
        { SCE_CTRL_START, VPAD_START },  { SCE_CTRL_SELECT,   VPAD_SELECT },
    };
    uint32_t held = s_zones.held & (VPAD_L2 | VPAD_R2 | VPAD_L3 | VPAD_R3);
    for( unsigned i = 0; i < sizeof(map) / sizeof(map[0]); i++ )
        if( ctrl.buttons & map[i].sce )
            held |= map[i].vpad;

    pad.pressed  = held & ~s_prev_held;
    pad.released = s_prev_held & ~held;
    pad.held     = held;
    s_prev_held  = held;
    pad.lx = axis( ctrl.lx ); pad.ly = axis( ctrl.ly );
    pad.rx = axis( ctrl.rx ); pad.ry = axis( ctrl.ry );
}
