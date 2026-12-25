// vita_input.hpp -- Vita buttons, sticks and touch, as the engine's PS2 pad.
//
// Control scheme (vita/README.md): rear touch left/right half = L2/R2,
// front touch bottom-left/bottom-right corner = L3/R3. Everything else maps to
// the PS2 button of the same name.
#pragma once
#include <stdint.h>

enum vita_pad_button
{
    VPAD_CROSS    = 1 << 0,  VPAD_CIRCLE   = 1 << 1,
    VPAD_SQUARE   = 1 << 2,  VPAD_TRIANGLE = 1 << 3,
    VPAD_L1       = 1 << 4,  VPAD_R1       = 1 << 5,
    VPAD_L2       = 1 << 6,  VPAD_R2       = 1 << 7,   // rear touch
    VPAD_L3       = 1 << 8,  VPAD_R3       = 1 << 9,   // front touch corners
    VPAD_UP       = 1 << 10, VPAD_DOWN     = 1 << 11,
    VPAD_LEFT     = 1 << 12, VPAD_RIGHT    = 1 << 13,
    VPAD_START    = 1 << 14, VPAD_SELECT   = 1 << 15,
};

struct vita_pad
{
    uint32_t held;              // vita_pad_button bits down this frame
    uint32_t pressed;           // went down this frame
    uint32_t released;          // went up this frame
    float    lx, ly, rx, ry;    // sticks, -1..1, dead zone applied
    int      raw_front;         // fingers on each panel this frame, before zones (diagnostics)
    int      raw_back;
};

void vita_input_init  ( void );
void vita_input_poll  ( vita_pad& pad );
