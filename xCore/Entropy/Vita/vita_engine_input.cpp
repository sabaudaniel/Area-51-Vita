//==============================================================================
//  vita_engine_input.cpp -- the engine's input_* API (e_Input.hpp) on the Vita
//
//  The Vita reports itself as PS2 pad 0 (INPUT_PS2_* gadgets), so the game's
//  PS2 control code and button prompts work unchanged. Buttons, sticks and the
//  touch zones come from vita/src/vita_input.cpp (control scheme: vita/README.md).
//  Behaviour follows the PS2 driver (xCore/Entropy/PS2/ps2_pad.cpp):
//    - button bit = gadget - INPUT_PS2_BTN_L2, in the PS2 pad's own order
//    - stick Y is positive up (the PS2 negates the raw axis, so does this)
//    - pressure buttons read 0 or 1 (the Vita has no pressure-sensitive buttons)
//==============================================================================

#include "x_files.hpp"
#include "e_Input.hpp"
#include "vita_input.hpp"

static vita_pad s_Pad;
static u32      s_Buttons;              // PS2 bit order, this frame
static u32      s_PrevButtons;          // PS2 bit order, previous frame
static u32      s_RealButtons;          // s_Buttons without the touch areas
static u32      s_TouchButtons;         // s_Buttons, the touch areas only
static xbool    s_Initialized = FALSE;

//------------------------------------------------------------------------------
// Vita button bit to PS2 pad bit (gadget - INPUT_PS2_BTN_L2).
struct pad_map { u32 Vita; input_gadget PS2; };
static const pad_map s_Map[] =
{
    { VPAD_L2,       INPUT_PS2_BTN_L2       },
    { VPAD_R2,       INPUT_PS2_BTN_R2       },
    { VPAD_L1,       INPUT_PS2_BTN_L1       },
    { VPAD_R1,       INPUT_PS2_BTN_R1       },
    { VPAD_TRIANGLE, INPUT_PS2_BTN_TRIANGLE },
    { VPAD_CIRCLE,   INPUT_PS2_BTN_CIRCLE   },
    { VPAD_CROSS,    INPUT_PS2_BTN_CROSS    },
    { VPAD_SQUARE,   INPUT_PS2_BTN_SQUARE   },
    { VPAD_SELECT,   INPUT_PS2_BTN_SELECT   },
    { VPAD_L3,       INPUT_PS2_BTN_L_STICK  },
    { VPAD_R3,       INPUT_PS2_BTN_R_STICK  },
    { VPAD_START,    INPUT_PS2_BTN_START    },
    { VPAD_UP,       INPUT_PS2_BTN_L_UP     },
    { VPAD_RIGHT,    INPUT_PS2_BTN_L_RIGHT  },
    { VPAD_DOWN,     INPUT_PS2_BTN_L_DOWN   },
    { VPAD_LEFT,     INPUT_PS2_BTN_L_LEFT   },
};

static xbool IsPadButton( input_gadget G )
{
    return (G >= INPUT_PS2_BTN_L2) && (G <= INPUT_PS2_BTN_L_LEFT);
}

//------------------------------------------------------------------------------

void input_Init( void )
{
    vita_input_init();
    x_memset( &s_Pad, 0, sizeof(s_Pad) );
    s_Buttons = s_PrevButtons = s_RealButtons = s_TouchButtons = 0;
    s_Initialized = TRUE;
}

void input_Kill( void )
{
    s_Initialized = FALSE;
}

xbool input_UpdateState( void )
{
    if( !s_Initialized )
        return FALSE;

    vita_input_poll( s_Pad );

    s_PrevButtons = s_Buttons;
    s_RealButtons = s_TouchButtons = 0;
    for( u32 i = 0; i < sizeof(s_Map) / sizeof(s_Map[0]); i++ )
    {
        const u32 Bit = 1u << (s_Map[i].PS2 - INPUT_PS2_BTN_L2);
        if( s_Pad.buttons & s_Map[i].Vita )  s_RealButtons  |= Bit;
        if( s_Pad.touch   & s_Map[i].Vita )  s_TouchButtons |= Bit;
    }
    s_Buttons = s_RealButtons | s_TouchButtons;
    return TRUE;
}

//------------------------------------------------------------------------------
// The controller layout (GamePad.cpp) moves the shoulder and stick buttons of an
// external controller, but not the touch areas: those keep the Vita's layout.

xbool vita_ControllerInUse( void )
{
    return s_Pad.controller;
}

xbool vita_IsLayoutPressed( input_gadget Bound, input_gadget Button, s32 ControllerID )
{
    if( ControllerID > 0 || !IsPadButton( Bound ) || !IsPadButton( Button ) )
        return FALSE;
    return ((s_RealButtons  >> (Button - INPUT_PS2_BTN_L2)) & 1) |
           ((s_TouchButtons >> (Bound  - INPUT_PS2_BTN_L2)) & 1);
}

//------------------------------------------------------------------------------
// One pad, controller 0. Other controllers and keyboard/mouse gadgets read as
// not pressed, as on the PS2 with nothing plugged in.

xbool input_IsPressed( input_gadget GadgetID, s32 ControllerID )
{
    if( ControllerID > 0 || !IsPadButton( GadgetID ) )
        return FALSE;
    return (s_Buttons >> (GadgetID - INPUT_PS2_BTN_L2)) & 1;
}

xbool input_WasPressed( input_gadget GadgetID, s32 ControllerID )
{
    if( ControllerID > 0 || !IsPadButton( GadgetID ) )
        return FALSE;
    return ((s_Buttons & ~s_PrevButtons) >> (GadgetID - INPUT_PS2_BTN_L2)) & 1;
}

f32 input_GetValue( input_gadget GadgetID, s32 ControllerID )
{
    if( ControllerID > 0 )
        return 0.0f;
    switch( GadgetID )
    {
        case INPUT_PS2_STICK_LEFT_X:    return  s_Pad.lx;
        case INPUT_PS2_STICK_LEFT_Y:    return -s_Pad.ly;     // up positive, as the PS2
        case INPUT_PS2_STICK_RIGHT_X:   return  s_Pad.rx;
        case INPUT_PS2_STICK_RIGHT_Y:   return -s_Pad.ry;
        default:
            // Pressure buttons: fully down or up.
            return input_IsPressed( GadgetID, ControllerID ) ? 1.0f : 0.0f;
    }
}

xbool input_IsPresent( input_gadget GadgetID, s32 ControllerID )
{
    switch( GadgetID )
    {
        case INPUT_PS2_QRY_PAD_PRESENT:     return ControllerID <= 0;   // the built-in pad, always there
        case INPUT_PS2_QRY_ANALOG_MODE:     return ControllerID <= 0;
        case INPUT_PS2_QRY_MEM_CARD_PRESENT:return TRUE;                // saves go to ux0:data (no cards)
        default:                            return FALSE;               // no mouse or keyboard
    }
}

//------------------------------------------------------------------------------
// Vibration: the Vita has no motor (a PS TV with a DualShock 3 would; not
// supported). The calls are accepted and do nothing.

void input_Feedback       ( f32 Duration, f32 Intensity, s32 ControllerID )         { (void)Duration; (void)Intensity; (void)ControllerID; }
void input_Feedback       ( s32 Count, feedback_envelope* pEnvelope, s32 ControllerID ) { (void)Count; (void)pEnvelope; (void)ControllerID; }
void input_EnableFeedback ( xbool State, s32 ControllerID )                          { (void)State; (void)ControllerID; }
void input_SuppressFeedback( xbool Suppress )                                        { (void)Suppress; }
void input_ClearFeedback  ( void )                                                   { }
