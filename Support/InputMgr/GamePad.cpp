#include "GamePad.hpp"

//=========================================================================
// VARS
//=========================================================================

ingame_pad g_IngamePad[ MAX_LOCAL_PLAYERS ];

//=========================================================================
// FUNCTIONS
//=========================================================================

//=========================================================================

ingame_pad::ingame_pad( void )
{
    m_pName = "Ingame Pad";
    g_InputMgr.RegisterPad( *this );
}

//=========================================================================

void ingame_pad::OnInitialize( void )
{
    //
    // Set all my logical actions
    //
    SetLogical( MOVE_STRAFE,            "Strafe" );
    SetLogical( MOVE_FOWARD_BACKWARDS,  "Fowards/Backwards" );
    SetLogical( LOOK_HORIZONTAL,        "Horizontral Look" );
    SetLogical( LOOK_VERTICAL,          "Vertical Look" );
    SetLogical( LEAN_LEFT,              "Lean Left" );
    SetLogical( LEAN_RIGHT,             "Lean Right" );

    SetLogical( ACTION_RELOAD,          "Reload" );
    SetLogical( ACTION_PRIMARY,         "Primary" );
    SetLogical( ACTION_SECONDARY,       "Secondary" );
    SetLogical( ACTION_JUMP,            "Jump" );
    SetLogical( ACTION_CROUCH,          "Crouch" );
    SetLogical( ACTION_MUTATION,        "Toggle Mutation");
    SetLogical( ACTION_FIRE_PARASITES,  "Fire Parasites" );
    SetLogical( ACTION_FIRE_CONTAGION,  "Fire Contagion" );
    SetLogical( ACTION_MUTANT_MELEE,    "Mutant Melee" );
    SetLogical( ACTION_CYCLE_RIGHT,     "Cycle Weapons Right" );
    SetLogical( ACTION_CYCLE_LEFT,      "Cycle Weapons Left" );
    SetLogical( ACTION_USE,             "Use Object");
    SetLogical( ACTION_FLASHLIGHT,      "Toggle Flashlight");
    SetLogical( ACTION_TOGGLE_PRECISE_AIM, "Toggle Precise Aim");
    
    // Conversation mappings.
    SetLogical( ACTION_SPEAK_FOLLOW_STAY,   "Speak: Follow Me" );
    SetLogical( ACTION_SPEAK_USE_ACTIVATE,  "Speak: Use / Activate" );
    SetLogical( ACTION_SPEAK_COVER_ME,      "Speak: Cover Me" );
    SetLogical( ACTION_SPEAK_ATTACK_COVER,  "Speak: Attack / Take Cover" );


    SetLogical( ACTION_HUD_CONTEXT,         "Hud Context switch" );
    SetLogical( ACTION_PAUSE_CONTEXT,       "Pause menu context switch" );

    SetLogical( ACTION_HUD_MOVEMENT_HORIZONTAL, "Move selection cursor horizontal" );
    SetLogical( ACTION_HUD_MOVEMENT_VERTICAL,   "Move selection cursor vertical" );
    SetLogical( ACTION_HUD_SET_HOTKEY_0,        "Assign the item as hot key 0" );
    SetLogical( ACTION_HUD_SET_HOTKEY_1,        "Assign the item as hot key 1" );
    SetLogical( ACTION_USE_HOTKEY_0,            "Use the item in hot key 0" );
    SetLogical( ACTION_USE_HOTKEY_1,            "Use the item in hot key 1" );
    SetLogical( ACTION_WEAPON_ITEM_SWITCH,      "Toggle between item and weapons" );
    SetLogical( ACTION_THROW_GRENADE,           "Throw a grenade" );
    SetLogical( ACTION_CYCLE_GRENADE_TYPE,      "Cycle grenade type" );
    SetLogical( ACTION_MELEE_ATTACK,            "Melee attack" );


    SetLogical( ACTION_VOTE_MENU_ON,            "Vote: Menu On" );
    SetLogical( ACTION_VOTE_MENU_OFF,           "Vote: Menu Off" );
    SetLogical( ACTION_VOTE_YES,                "Vote: Yes" );
    SetLogical( ACTION_VOTE_NO,                 "Vote: No" );
    SetLogical( ACTION_VOTE_ABSTAIN,            "Vote: Abstain" );

    SetLogical( ACTION_CHAT,                    "Voice Chat" );
    SetLogical( ACTION_TALK_MODE_TOGGLE,        "Talk: Mode Toggle" );

    SetLogical( ACTION_MP_FLASHLIGHT,           "Multiplayer Toggle Flashlight" );
    SetLogical( ACTION_MP_MUTATE,               "Multiplayer Toggle Mutation" );
    SetLogical( ACTION_DROP_FLAG,               "Drop Flag" );

// todo: this is all bogus! should be ripped out for both platforms?
#if defined(TARGET_XBOX) && !defined(TARGET_VITA)   // TARGET_VITA: PS2 pad mappings
    // Set the default controler
    // Left Analog
    AddMapping( INPUT_PLATFORM_XBOX, MOVE_STRAFE,            INPUT_XBOX_STICK_LEFT_X, FALSE );
    AddMapping( INPUT_PLATFORM_XBOX, MOVE_FOWARD_BACKWARDS,  INPUT_XBOX_STICK_LEFT_Y, FALSE );

    // Right Analog
    AddMapping( INPUT_PLATFORM_XBOX, LOOK_HORIZONTAL,        INPUT_XBOX_STICK_RIGHT_X, FALSE );
    AddMapping( INPUT_PLATFORM_XBOX, LOOK_VERTICAL,          INPUT_XBOX_STICK_RIGHT_Y, FALSE );

    // Shoulder buttons
    AddMapping( INPUT_PLATFORM_XBOX, ACTION_PRIMARY,         INPUT_XBOX_BTN_R_STICK,  TRUE );
    AddMapping( INPUT_PLATFORM_XBOX, ACTION_SECONDARY,       INPUT_XBOX_R_TRIGGER,    TRUE );
    AddMapping( INPUT_PLATFORM_XBOX, ACTION_JUMP,            INPUT_XBOX_BTN_L_STICK,  TRUE );
    AddMapping( INPUT_PLATFORM_XBOX, ACTION_CROUCH,          INPUT_XBOX_L_TRIGGER,    TRUE );
    
    // Buttons
    AddMapping( INPUT_PLATFORM_XBOX, ACTION_RELOAD,          INPUT_XBOX_BTN_Y,     TRUE );
    AddMapping( INPUT_PLATFORM_XBOX, ACTION_USE,             INPUT_XBOX_BTN_X,     TRUE );
    AddMapping( INPUT_PLATFORM_XBOX, ACTION_FLASHLIGHT,      INPUT_XBOX_BTN_WHITE, TRUE );

    AddMapping( INPUT_PLATFORM_XBOX, ACTION_CHAT,            INPUT_XBOX_BTN_BLACK, TRUE );

    // D - Pad
    AddMapping( INPUT_PLATFORM_XBOX, ACTION_SPEAK_FOLLOW_STAY,   INPUT_XBOX_BTN_UP,    TRUE );
    AddMapping( INPUT_PLATFORM_XBOX, ACTION_SPEAK_USE_ACTIVATE,  INPUT_XBOX_BTN_LEFT,  TRUE );
    AddMapping( INPUT_PLATFORM_XBOX, ACTION_SPEAK_COVER_ME,      INPUT_XBOX_BTN_RIGHT, TRUE );
    AddMapping( INPUT_PLATFORM_XBOX, ACTION_SPEAK_ATTACK_COVER,  INPUT_XBOX_BTN_DOWN,  TRUE );

    AddMapping( INPUT_PLATFORM_XBOX, ACTION_HUD_CONTEXT,             INPUT_XBOX_L_TRIGGER, TRUE );
    AddMapping( INPUT_PLATFORM_XBOX, ACTION_PAUSE_CONTEXT,           INPUT_XBOX_BTN_START,     TRUE );

    AddMapping( INPUT_PLATFORM_XBOX, ACTION_HUD_MOVEMENT_HORIZONTAL, INPUT_XBOX_STICK_LEFT_X, FALSE );
    AddMapping( INPUT_PLATFORM_XBOX, ACTION_HUD_MOVEMENT_VERTICAL,   INPUT_XBOX_STICK_LEFT_Y, FALSE );

    AddMapping( INPUT_PLATFORM_XBOX, ACTION_TALK_MODE_TOGGLE, INPUT_XBOX_BTN_BLACK, TRUE );
#endif

#if defined(TARGET_PS2) || defined(TARGET_VITA)   // TARGET_VITA: PS2 pad mappings
    // Set the default controler
    // Left Analog
    AddMapping( INPUT_PLATFORM_PS2, MOVE_STRAFE,            INPUT_PS2_STICK_LEFT_X, FALSE );
    AddMapping( INPUT_PLATFORM_PS2, MOVE_FOWARD_BACKWARDS,  INPUT_PS2_STICK_LEFT_Y, FALSE );
    AddMapping( INPUT_PLATFORM_PS2, ACTION_CHAT,            INPUT_PS2_BTN_L_STICK, TRUE   );  

    // Right Analog
    AddMapping( INPUT_PLATFORM_PS2, LOOK_HORIZONTAL,        INPUT_PS2_STICK_RIGHT_X, FALSE );
    AddMapping( INPUT_PLATFORM_PS2, LOOK_VERTICAL,          INPUT_PS2_STICK_RIGHT_Y, FALSE );

    // Shoulder buttons
    AddMapping( INPUT_PLATFORM_PS2, ACTION_PRIMARY,         INPUT_PS2_BTN_R1,       TRUE );
#if defined(TARGET_VITA)
    // Decided 2026-12-21: on the Vita, aim down sights is the L button
    // (PS2 L1) and jump is Cross. The level's Input Setting replaces these
    // defaults; s_VitaRebinds (below) applies the Vita's buttons after it.
    AddMapping( INPUT_PLATFORM_PS2, ACTION_SECONDARY,       INPUT_PS2_BTN_L1,       TRUE );
    AddMapping( INPUT_PLATFORM_PS2, ACTION_JUMP,            INPUT_PS2_BTN_CROSS,    TRUE );
#else
    AddMapping( INPUT_PLATFORM_PS2, ACTION_SECONDARY,       INPUT_PS2_BTN_R2,       TRUE );
    AddMapping( INPUT_PLATFORM_PS2, ACTION_JUMP,            INPUT_PS2_BTN_L1,       TRUE );
#endif
    AddMapping( INPUT_PLATFORM_PS2, ACTION_CROUCH,          INPUT_PS2_BTN_L2,       TRUE );
    
    // Buttons
    AddMapping( INPUT_PLATFORM_PS2, ACTION_RELOAD,          INPUT_PS2_BTN_SQUARE,   TRUE );
    AddMapping( INPUT_PLATFORM_PS2, ACTION_USE,             INPUT_PS2_BTN_CROSS,    TRUE );
    AddMapping( INPUT_PLATFORM_PS2, ACTION_FLASHLIGHT,      INPUT_PS2_BTN_CIRCLE,   TRUE );

    // D - Pad
    AddMapping( INPUT_PLATFORM_PS2, ACTION_SPEAK_FOLLOW_STAY,   INPUT_PS2_BTN_L_UP,     TRUE );
    AddMapping( INPUT_PLATFORM_PS2, ACTION_SPEAK_USE_ACTIVATE,  INPUT_PS2_BTN_L_LEFT,   TRUE );
    AddMapping( INPUT_PLATFORM_PS2, ACTION_SPEAK_COVER_ME,      INPUT_PS2_BTN_L_RIGHT,  TRUE );
    AddMapping( INPUT_PLATFORM_PS2, ACTION_SPEAK_ATTACK_COVER,  INPUT_PS2_BTN_L_DOWN,   TRUE );

    AddMapping( INPUT_PLATFORM_PS2, ACTION_HUD_CONTEXT,             INPUT_PS2_BTN_L2,       TRUE );
    AddMapping( INPUT_PLATFORM_PS2, ACTION_PAUSE_CONTEXT,           INPUT_PS2_BTN_START,    TRUE );

    AddMapping( INPUT_PLATFORM_PS2, ACTION_HUD_MOVEMENT_HORIZONTAL, INPUT_PS2_STICK_LEFT_X, FALSE );
    AddMapping( INPUT_PLATFORM_PS2, ACTION_HUD_MOVEMENT_VERTICAL,   INPUT_PS2_STICK_LEFT_Y, FALSE );

    AddMapping( INPUT_PLATFORM_PS2, LEAN_LEFT, INPUT_PS2_BTN_L_LEFT, TRUE);
    AddMapping( INPUT_PLATFORM_PS2, LEAN_RIGHT, INPUT_PS2_BTN_L_RIGHT, TRUE);

    AddMapping( INPUT_PLATFORM_PS2, ACTION_TALK_MODE_TOGGLE, INPUT_PS2_BTN_SELECT, TRUE );

#endif
}

//=========================================================================

#if defined(TARGET_VITA)
// The Vita's button changes (decided 2026-12-21; see OnInitialize). Levels
// carry an Input Setting object whose properties load the PS2 mappings over
// the defaults above (InputSetting.cpp), so the changes are applied again
// after each one. Each rule moves one action between its two buttons, so
// applying them twice changes nothing, and the other layout can be put in
// while the game runs (Port Settings, Remastered Controls; on = the Vita's
// buttons, the default). The prompts follow: ui_manager.cpp, s_OriginalButtons.
//
// The original layout's L2, L3 and R3 are touch corners too: the corners keep
// flashlight, crouch and melee in both, only the top-right one
// changes, from grenade to aiming (R2 on the PS2).
struct vita_rebind
{
    s32          Action;
    input_gadget Original;
    input_gadget Remastered;
};
static xbool s_bRemastered = TRUE;

xbool vita_RemasteredControls( void ) { return s_bRemastered; }

void vita_SetRemasteredControls( xbool bOn )        // dlg_PortSettings.cpp
{
    s_bRemastered = bOn;
    for( s32 i = 0; i < MAX_LOCAL_PLAYERS; i++ )
        g_IngamePad[i].VitaApplyBindings();
}

// The controller layout (decided 2026-12-25): the remastered controls for a
// controller with real L2, R2, L3 and R3 buttons, on a PS TV or paired with a
// Vita. Part of Remastered Controls: the game changes to it by itself when the
// controller is used, and back when the Vita's own controls are. The bindings stay as they are: input_pad::OnUpdate
// asks here which button stands in for the bound one, so everything on a button
// moves together (a mutant's attacks too), and the menus are not affected. The
// original layout needs no change, it was made for such a controller. The
// prompts follow: ui_manager.cpp, s_ControllerButtons.
//
// With plugins that add the controller to the Vita's own port (ds4vita), the
// Vita's L and R are the same as L1 and R1, so they follow this layout too.
xbool vita_ControllerInUse( void );                 // vita_engine_input.cpp

xbool vita_ControllerLayout( void )
{
    return s_bRemastered && vita_ControllerInUse();
}

input_gadget vita_ControllerButton( input_gadget Bound )
{
    switch( Bound )
    {
        case INPUT_PS2_BTN_L1:      return INPUT_PS2_BTN_L2;        // aim down sights
        case INPUT_PS2_BTN_R1:      return INPUT_PS2_BTN_R2;        // fire
        case INPUT_PS2_BTN_R2:      return INPUT_PS2_BTN_L1;        // grenade
        case INPUT_PS2_BTN_R_STICK: return INPUT_PS2_BTN_R1;        // melee
        case INPUT_PS2_BTN_L_STICK: return INPUT_PS2_BTN_R_STICK;   // crouch
        case INPUT_PS2_BTN_L2:      return INPUT_PS2_BTN_L_STICK;   // flashlight
        default:                    return Bound;
    }
}

static const vita_rebind s_VitaRebinds[] =
{
    { ingame_pad::ACTION_JUMP,           INPUT_PS2_BTN_L1,     INPUT_PS2_BTN_CROSS  },  // jump on Cross
    { ingame_pad::ACTION_SECONDARY,      INPUT_PS2_BTN_R2,     INPUT_PS2_BTN_L1     },  // aim down sights on L
    { ingame_pad::ACTION_RELOAD,         INPUT_PS2_BTN_CROSS,  INPUT_PS2_BTN_SQUARE },  // reload on Square
    { ingame_pad::ACTION_USE,            INPUT_PS2_BTN_CROSS,  INPUT_PS2_BTN_SQUARE },  // use on Square, with reload
    { ingame_pad::ACTION_THROW_GRENADE,  INPUT_PS2_BTN_SQUARE, INPUT_PS2_BTN_R2     },  // grenade on the top-right touch corner
};

void ingame_pad::VitaApplyBindings( void )
{
    for( s32 j = 0; j < m_nMaps[ INPUT_PLATFORM_PS2 ]; j++ )
    {
        map& M = m_Map[ INPUT_PLATFORM_PS2 ][ j ];
        for( s32 r = 0; r < (s32)(sizeof(s_VitaRebinds) / sizeof(s_VitaRebinds[0])); r++ )
        {
            const vita_rebind& R = s_VitaRebinds[r];
            if( (M.iLogicalMapping == R.Action) && ((M.GadgetID == R.Original) || (M.GadgetID == R.Remastered)) )
            {
                M.GadgetID = s_bRemastered ? R.Remastered : R.Original;
                break;
            }
        }
    }

    // Flashlight on the front panel's top-left corner (PS2 L2) and crouch on
    // its bottom-left corner (PS2 L3), vita_input.cpp. The levels put them
    // the other way round (crouch L2, flashlight L3 or the code's Circle), so
    // swap whatever they loaded.
    for( s32 j = 0; j < m_nMaps[ INPUT_PLATFORM_PS2 ]; j++ )
    {
        map& M = m_Map[ INPUT_PLATFORM_PS2 ][ j ];
        if( M.iLogicalMapping == ACTION_FLASHLIGHT )
            M.GadgetID = INPUT_PS2_BTN_L2;
        else if( (M.iLogicalMapping == ACTION_CROUCH) && (M.GadgetID == INPUT_PS2_BTN_L2) )
            M.GadgetID = INPUT_PS2_BTN_L_STICK;
    }
}

// Melee on the front panel's bottom-right corner (PS2 R3, vita_input.cpp), human
// and mutant. The code's defaults bind nothing to R3, so add what the level's
// Input Setting left out. Called per frame, not from VitaApplyBindings: that
// runs after every property while the level's map list is still half loaded.
void ingame_pad::VitaEnsureR3( void )
{
    static const s32 Actions[] = { ACTION_MELEE_ATTACK, ACTION_MUTANT_MELEE };
    for( s32 a = 0; a < (s32)(sizeof(Actions) / sizeof(Actions[0])); a++ )
    {
        const s32 nMaps = m_nMaps[ INPUT_PLATFORM_PS2 ];
        xbool     Found = FALSE;
        for( s32 j = 0; (j < nMaps) && !Found; j++ )
        {
            const map& M = m_Map[ INPUT_PLATFORM_PS2 ][ j ];
            Found = (M.iLogicalMapping == Actions[a]) && (M.GadgetID == INPUT_PS2_BTN_R_STICK);
        }
        if( !Found && (nMaps < MAX_MAPPINGS) )
        {
            // The slot can hold an older level's tap/hold flags
            x_memset( &m_Map[ INPUT_PLATFORM_PS2 ][ nMaps ], 0, sizeof(map) );
            AddMapping( INPUT_PLATFORM_PS2, Actions[a], INPUT_PS2_BTN_R_STICK, TRUE );
            x_DebugMsg( "input: %s added on R3 (not in the current mappings)\n",
                        (Actions[a] == ACTION_MELEE_ATTACK) ? "melee" : "mutant melee" );
        }
    }
}

// Dev: log the buttons of the rebound actions and Use whenever they change
// (once per level load), so the level's mapping and the result are on record.
void ingame_pad::VitaLogBindings( void )
{
#if !defined(X_RETAIL)
    static const s32 Watch[] = { ACTION_JUMP, ACTION_SECONDARY, ACTION_RELOAD, ACTION_THROW_GRENADE, ACTION_USE, ACTION_CROUCH, ACTION_FLASHLIGHT };
    static char s_Last[256] = "";
    char Text[256];
    s32  n = 0;
    Text[0] = 0;
    for( s32 w = 0; w < (s32)(sizeof(Watch) / sizeof(Watch[0])); w++ )
    {
        n += x_sprintf( Text + n, "%s=", GetLogicalIDName( Watch[w] ) );
        for( s32 j = 0; j < m_nMaps[ INPUT_PLATFORM_PS2 ]; j++ )
        {
            const map& M = m_Map[ INPUT_PLATFORM_PS2 ][ j ];
            if( M.iLogicalMapping == Watch[w] )
                n += x_sprintf( Text + n, "%s ", GetNameFromGadgetID( INPUT_PLATFORM_PS2, M.GadgetID ) );
        }
        n += x_sprintf( Text + n, "; " );
    }
    if( x_strcmp( Text, s_Last ) != 0 )
    {
        x_strcpy( s_Last, Text );
        x_DebugMsg( "input: PS2 bindings now %s\n", Text );
    }
#endif
}
#endif

//=========================================================================

void ingame_pad::OnUpdate( f32 DeltaTime )
{
#if defined(TARGET_VITA)
    VitaEnsureR3();
    VitaLogBindings();
#endif
#if defined(TARGET_XBOX) && !defined(TARGET_VITA)   // TARGET_VITA: PS2 pad mappings
    s32 iPlatform = INPUT_PLATFORM_XBOX;
#else
    s32 iPlatform = INPUT_PLATFORM_PS2;
#endif
    //
    // First lets read all the input what we need
    //
    input_pad::OnUpdate( iPlatform, DeltaTime );

    // Nothing to do for now
    //OnDebugRender();
}

//===========================================================================

const char* ingame_pad::GetLogicalIDName( s32 Index )
{
    // Which state?
    switch( Index )
    {
        default:
            ASSERTS(0, "Add your new state to this list or properties will not work!");


        case MOVE_STRAFE:               return "Strafe";
        case MOVE_FOWARD_BACKWARDS:     return "Move";
        case LOOK_HORIZONTAL:           return "Look Horiz";
        case LOOK_VERTICAL:             return "Look Vert";
        case LEAN_LEFT:                 return "Lean Left";
        case LEAN_RIGHT:                return "Lean Right";
        case ACTION_JUMP:               return "Jump";
        case ACTION_CROUCH:             return "Crouch";
        case ACTION_PRIMARY:            return "Primary Fire";
        case ACTION_SECONDARY:          return "Secondary Fire";
        case ACTION_RELOAD:             return "Reload";
        case ACTION_MUTATION:           return "Mutation";
        case ACTION_FIRE_PARASITES:     return "Fire Parasites";
        case ACTION_FIRE_CONTAGION:     return "Fire Contagion";
        case ACTION_MUTANT_MELEE:       return "Mutant Melee";
        case ACTION_CYCLE_RIGHT:        return "Cycle Right";
        case ACTION_CYCLE_LEFT:         return "Cycle Left";
        case ACTION_USE:                return "Use";
        case ACTION_FLASHLIGHT:         return "Flashlight";
        case ACTION_TOGGLE_PRECISE_AIM: return "Toggle Precise Aim";
        case ACTION_MP_FLASHLIGHT:      return "Multiplayer Flashlight";
        case ACTION_MP_MUTATE:          return "Multiplayer Mutation";
        case ACTION_DROP_FLAG:          return "Drop Flag";


        // Friendly interaction controls.
        case ACTION_SPEAK_FOLLOW_STAY:  return "Talk: Follow";
        case ACTION_SPEAK_USE_ACTIVATE: return "Talk: Activate";
        case ACTION_SPEAK_COVER_ME:     return "Talk: Cover";
        case ACTION_SPEAK_ATTACK_COVER: return "Talk: Attack";

        //Interface controls
        case ACTION_HUD_CONTEXT:            return "";
        case ACTION_HUD_MOVEMENT_HORIZONTAL:return "";
        case ACTION_HUD_MOVEMENT_VERTICAL:  return "";
        case ACTION_HUD_SET_HOTKEY_0:       return "Set Hkey 0";
        case ACTION_HUD_SET_HOTKEY_1:       return "Set Hkey 1";

        // Hot key stuff
        case ACTION_USE_HOTKEY_0:           return "Use Hkey 0";
        case ACTION_USE_HOTKEY_1:           return "Use Hkey 1";
        case ACTION_PAUSE_CONTEXT:          return "Pause";
        case ACTION_FRONTEND_CONTEXT:       return "";
        case ACTION_RIFT:                   return "";

        case ACTION_WEAPON_ITEM_SWITCH:     return "";
        case ACTION_THROW_GRENADE:          return "";
        case ACTION_CYCLE_GRENADE_TYPE:     return "";
        case ACTION_MELEE_ATTACK:           return "";

        case ACTION_TALK_MODE_TOGGLE:       return "Talk: Mode Toggle";
        case ACTION_VOTE_MENU_ON:           return "Vote: Menu On";
        case ACTION_VOTE_MENU_OFF:          return "Vote: Menu Off";
        case ACTION_VOTE_YES:               return "Vote: Yes";
        case ACTION_VOTE_NO:                return "Vote: No";
        case ACTION_VOTE_ABSTAIN:           return "Vote: Abstain";

        case ACTION_CHAT:                   return "Voice Chat";

    }
}

//===========================================================================

const char* ingame_pad::GetLogicalIDEnum( void )
{
    // Build enum list
    static char s_Enum[1024] = {0};
        
    // Already built?
    if (s_Enum[0])
        return s_Enum;

    // Add all states to enum
    char* pDest = s_Enum;
    for (s32 i = 0; i < MAX_ACTION; i++)
    {
        // Lookup state name
        const char* pState = GetLogicalIDName(i);

        // Add to enum list
        x_strcpy(pDest, pState);

        // Next
        pDest += x_strlen(pState)+1;
    }

    // Make sure we didn't overrun the array!
    ASSERT(pDest <= &s_Enum[1024]);

    // Done
    return s_Enum;
}

//=========================================================================

ingame_pad::logical_id ingame_pad::GetLogicalIDByName( const char* pName )
{
    // Check all states
    for (s32 i = 0; i < MAX_ACTION; i++)
    {
        // Found?
        if (x_stricmp(pName, GetLogicalIDName(i)) == 0)
            return (ingame_pad::logical_id)i;
    }

    // Not found
    return ACTION_NULL;
}