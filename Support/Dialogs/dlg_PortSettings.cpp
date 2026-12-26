//==============================================================================
//
//  dlg_PortSettings.cpp -- TARGET_VITA: the Port Settings menu
//
//  TO ADD A SETTING
//    1. Write its apply function: void ApplyMySetting( s32 Value ).
//    2. Add one row to s_Settings below. A row without choices is a check box:
//       its value is 0 or 1. A row with a SliderMax is a slider from 0 to that,
//       with its value in percent behind the label.
//  The rest follows from the row: the line in the menu, the default, saving to
//  ux0:data/area51/config.ini, reading it at the next start, the log line.
//  Up to PORT_MAX_ROWS rows and PORT_MAX_CHOICES choices fit. The apply
//  function runs at startup and when Accept is pressed on a changed value, on
//  the game thread.
//
//==============================================================================

#include "Entropy.hpp"

#include "UI/ui_font.hpp"
#include "UI/ui_manager.hpp"
#include "UI/ui_control.hpp"
#include "UI/ui_combo.hpp"
#include "UI/ui_slider.hpp"
#include "UI/ui_button.hpp"

#include "dlg_PortSettings.hpp"
#include "StringMgr/StringMgr.hpp"
#include "StateMgr/StateMgr.hpp"
#include "vita_log.hpp"
#include "vita_input.hpp"

s32   vita_config_Int    ( const char* pKey, s32 Default );     // vita_engine.cpp
xbool vita_config_SetInt ( const char* pKey, s32 Value );       // vita_engine.cpp
void  vita_SetFPSCap     ( s32 Cap );                           // vita_engine.cpp
void  vita_SetHoldToAim  ( xbool bHold );                       // PlayerState.cpp
void  vita_SetRemasteredControls( xbool bOn );                  // GamePad.cpp

//==============================================================================
//  The settings
//==============================================================================

enum { PORT_MAX_CHOICES = 4 };

struct port_choice
{
    const char*     pLabel;             // NULL ends the list
    s32             Value;              // what config.ini stores
};

struct port_setting
{
    const char*     pLabel;             // text in the menu
    const char*     pKey;               // name in config.ini
    s32             Default;            // the value of one of the choices; check box: 0 or 1
    void          (*pApply)( s32 Value );
    port_choice    Choices[ PORT_MAX_CHOICES ];   // none: a check box or a slider
    s32             SliderMax;          // 0: not a slider
};

static void ApplyFPSCap   ( s32 Value ) { vita_SetFPSCap( Value ); }
static void ApplyAimHold  ( s32 Value ) { vita_SetHoldToAim( Value != 0 ); }
static void ApplyControls ( s32 Value ) { vita_SetRemasteredControls( Value != 0 ); }
static void ApplyDeadLeft ( s32 Value ) { vita_input_controller_deadzone( 0, Value ); }
static void ApplyDeadRight( s32 Value ) { vita_input_controller_deadzone( 1, Value ); }

static const port_setting s_Settings[] =
{
    // Label                    config.ini   Default  Apply           Choices
    { "Frames Per Second Cap",  "FPSCap",    60,      ApplyFPSCap,    { { "30",     30 }, { "60",   60 } } },
    { "Aim Down Sights",        "AimHold",   0,       ApplyAimHold,   { { "Toggle", 0  }, { "Hold", 1  } } },   // the sniper rifle always toggles
    { "Remastered Controls",    "RemasteredControls", 1, ApplyControls },                                      // off: the original buttons (GamePad.cpp)
    { "Left Stick Deadzone",    "ControllerDeadzoneLeft",  5,  ApplyDeadLeft,  {}, 30 },                      // a controller's, not the Vita's own sticks (vita_input.cpp)
    { "Right Stick Deadzone",   "ControllerDeadzoneRight", 5,  ApplyDeadRight, {}, 30 },
};

enum { PORT_ROWS = sizeof(s_Settings) / sizeof(s_Settings[0]) };

typedef char port_settings_too_many_rows[ (PORT_ROWS <= PORT_MAX_ROWS) ? 1 : -1 ];

static s32 s_Value[ PORT_ROWS ];       // in use now

//==============================================================================
//  Dialog template, built from the table
//==============================================================================

enum
{
    IDC_PORT_ROW_TEXT  = 0,                                    // + row
    IDC_PORT_ROW       = IDC_PORT_ROW_TEXT + PORT_MAX_ROWS,  // + row
    IDC_PORT_ACCEPT    = IDC_PORT_ROW      + PORT_MAX_ROWS,
    IDC_PORT_NAV_TEXT,
};

static ui_manager::control_tem s_Controls[ PORT_ROWS * 2 + 2 ];
static ui_manager::dialog_tem  s_Dialog;

static void SetControl( s32 Index, s32 ID, const char* pString, const char* pClass, s32 x, s32 y, s32 w, s32 h, s32 ny, s32 nSize )
{
    ui_manager::control_tem& C = s_Controls[ Index ];
    C.ControlID = ID;
    C.StringID  = pString;
    C.pClass    = pClass;
    C.x  = x;       C.y  = y;       C.w  = w;       C.h  = h;
    C.nx = 0;       C.ny = ny;      C.nw = nSize;   C.nh = nSize;
    C.Flags     = ui_win::WF_VISIBLE | ui_win::WF_SCALE_XPOS | ui_win::WF_SCALE_XSIZE;
}

//==============================================================================

static xbool IsSlider( const port_setting& Setting )
{
    return Setting.SliderMax > 0;
}

static xbool IsCheckBox( const port_setting& Setting )
{
    return (Setting.Choices[0].pLabel == NULL) && !IsSlider( Setting );
}

// Index of the choice with this value, -1 if there is none
static s32 FindChoice( const port_setting& Setting, s32 Value )
{
    if( IsSlider( Setting ) )
        return (Value >= 0 && Value <= Setting.SliderMax) ? Value : -1;
    if( IsCheckBox( Setting ) )
        return (Value == 0 || Value == 1) ? Value : -1;
    for( s32 i = 0; (i < PORT_MAX_CHOICES) && Setting.Choices[i].pLabel; i++ )
        if( Setting.Choices[i].Value == Value )
            return i;
    return -1;
}

//==============================================================================

void dlg_port_settings_register( ui_manager* pManager )
{
    s32 i;

    // Take the stored values into use
    for( i = 0; i < PORT_ROWS; i++ )
    {
        const port_setting& Setting = s_Settings[i];
        s_Value[i] = vita_config_Int( Setting.pKey, Setting.Default );
        if( FindChoice( Setting, s_Value[i] ) < 0 )
        {
            vita_log( VB_INFO, "port settings: %s = %d is not a choice, %d used", Setting.pKey, (int)s_Value[i], (int)Setting.Default );
            s_Value[i] = Setting.Default;
        }
        vita_log( VB_INFO, "port settings: %s = %d", Setting.pKey, (int)s_Value[i] );
        Setting.pApply( s_Value[i] );
    }

    // Same places as the headset dialog's: 35 apart, Accept at the bottom
    for( i = 0; i < PORT_ROWS; i++ )
    {
        SetControl( i*2+0, IDC_PORT_ROW_TEXT  + i, "IDS_NULL", "text",   40, 40 + i*35, 220, 40, 0, 0 );
        if( IsCheckBox( s_Settings[i] ) )       // x as in the Controls dialog
            SetControl( i*2+1, IDC_PORT_ROW + i, "IDS_NULL", "check", 343, 52 + i*35, 120, 40, i, 1 );
        else if( IsSlider( s_Settings[i] ) )
            SetControl( i*2+1, IDC_PORT_ROW + i, "IDS_NULL", "slider", 290, 50 + i*35, 120, 40, i, 1 );
        else
            SetControl( i*2+1, IDC_PORT_ROW + i, "IDS_NULL", "combo", 280, 49 + i*35, 140, 40, i, 1 );
    }
    SetControl( PORT_ROWS*2+0, IDC_PORT_ACCEPT,   "IDS_PROFILE_OPTIONS_ACCEPT", "button", 40, 285, 220, 40, PORT_ROWS, 1 );
    SetControl( PORT_ROWS*2+1, IDC_PORT_NAV_TEXT, "IDS_NULL",                   "text",    0,   0,   0,  0, 0, 0 );

    s_Dialog.StringID     = "IDS_PROFILE_HEADSET";      // replaced in Create
    s_Dialog.NavW         = 1;
    s_Dialog.NavH         = PORT_ROWS + 1;
    s_Dialog.nControls    = sizeof(s_Controls) / sizeof(s_Controls[0]);
    s_Dialog.pControls    = &s_Controls[0];
    s_Dialog.FocusControl = 0;

    pManager->RegisterDialogClass( "headset", &s_Dialog, &dlg_port_settings_factory );
}

//==============================================================================

ui_win* dlg_port_settings_factory( s32 UserID, ui_manager* pManager, ui_manager::dialog_tem* pDialogTem, const irect& Position, ui_win* pParent, s32 Flags, void* pUserData )
{
    dlg_port_settings* pDialog = new dlg_port_settings;
    pDialog->Create( UserID, pManager, pDialogTem, Position, pParent, Flags, pUserData );

    return (ui_win*)pDialog;
}

//==============================================================================
//  dlg_port_settings
//==============================================================================

xbool dlg_port_settings::Create( s32                       UserID,
                                  ui_manager*               pManager,
                                  ui_manager::dialog_tem*   pDialogTem,
                                  const irect&              Position,
                                  ui_win*                   pParent,
                                  s32                       Flags,
                                  void*                     pUserData )
{
    (void)pUserData;
    ASSERT( pManager );

    // Not dlg_headset::Create: that one looks for the headset's controls
    const xbool Success = ui_dialog::Create( UserID, pManager, pDialogTem, Position, pParent, Flags );

    SetLabel( xwstring( "PORT SETTINGS" ) );

    for( s32 i = 0; i < PORT_ROWS; i++ )
    {
        const port_setting& Setting = s_Settings[i];

        m_pRowText   [i] = (ui_text*)   FindChildByID( IDC_PORT_ROW_TEXT + i );
        m_pRowControl[i] = (ui_control*)FindChildByID( IDC_PORT_ROW      + i );

        m_pRowText[i]->SetLabel( xwstring( Setting.pLabel ) );
        m_pRowText[i]->SetLabelFlags( ui_font::h_left|ui_font::v_center );

        if( IsSlider( Setting ) )
        {
            ((ui_slider*)m_pRowControl[i])->SetRange( 0, Setting.SliderMax );
            ((ui_slider*)m_pRowControl[i])->SetStep( 1 );
        }
        else if( !IsCheckBox( Setting ) )
        {
            ui_combo* pCombo = (ui_combo*)m_pRowControl[i];
            pCombo->SetNavFlags( ui_combo::CB_CHANGE_ON_NAV | ui_combo::CB_CHANGE_ON_SELECT );
            for( s32 c = 0; (c < PORT_MAX_CHOICES) && Setting.Choices[c].pLabel; c++ )
                pCombo->AddItem( xwstring( Setting.Choices[c].pLabel ), Setting.Choices[c].Value );
        }
        SetRow( i, s_Value[i] );
    }

    m_pButtonAccept = (ui_button*)FindChildByID( IDC_PORT_ACCEPT );
    m_pButtonAccept->SetFlag( ui_win::WF_BUTTON_LEFT, TRUE );

    xwstring navText( g_StringTableMgr( "ui", "IDS_NAV_SELECT" ) );
    navText += g_StringTableMgr( "ui", "IDS_NAV_CANCEL" );
    navText += g_StringTableMgr( "ui", "IDS_NAV_RESTORE_DEFAULTS" );
    m_pNavText = (ui_text*)FindChildByID( IDC_PORT_NAV_TEXT );
    m_pNavText->SetLabel( navText );
    m_pNavText->SetLabelFlags( ui_font::h_center|ui_font::v_top|ui_font::is_help_text );
    m_pNavText->UseSmallText( TRUE );

    GotoControl( m_pRowControl[0] );
    m_CurrentControl  = IDC_PORT_ROW;
    m_CurrHL          = 0;
    m_bRenderBlackout = FALSE;          // the pause menu turns it on

    ShowControls( FALSE );              // until the frame has opened
    InitScreenScaling( Position );

    m_State = DIALOG_STATE_ACTIVE;
    return Success;
}

//==============================================================================

s32 dlg_port_settings::GetRow( s32 Row )
{
    if( IsCheckBox( s_Settings[Row] ) )
        return ((ui_check*)m_pRowControl[Row])->IsChecked() ? 1 : 0;
    if( IsSlider( s_Settings[Row] ) )
        return ((ui_slider*)m_pRowControl[Row])->GetValue();
    return ((ui_combo*)m_pRowControl[Row])->GetSelectedItemData();
}

//==============================================================================

void dlg_port_settings::SetRow( s32 Row, s32 Value )
{
    if( IsCheckBox( s_Settings[Row] ) )
        ((ui_check*)m_pRowControl[Row])->SetChecked( Value != 0 );
    else if( IsSlider( s_Settings[Row] ) )
        ((ui_slider*)m_pRowControl[Row])->SetValue( Value );
    else
        ((ui_combo*)m_pRowControl[Row])->SetSelection( FindChoice( s_Settings[Row], Value ) );
}

//==============================================================================

void dlg_port_settings::ShowControls( xbool bShow )
{
    for( s32 i = 0; i < PORT_ROWS; i++ )
    {
        m_pRowText   [i]->SetFlag( ui_win::WF_VISIBLE, bShow );
        m_pRowControl[i]->SetFlag( ui_win::WF_VISIBLE, bShow );
    }
    m_pButtonAccept->SetFlag( ui_win::WF_VISIBLE, bShow );
    m_pNavText     ->SetFlag( ui_win::WF_VISIBLE, bShow );
}

//==============================================================================

void dlg_port_settings::OnPadSelect( ui_win* pWin )
{
    if( (m_State != DIALOG_STATE_ACTIVE) || (pWin != (ui_win*)m_pButtonAccept) )
        return;

    for( s32 i = 0; i < PORT_ROWS; i++ )
    {
        const port_setting& Setting = s_Settings[i];
        const s32            Value   = GetRow( i );
        if( Value == s_Value[i] )
            continue;

        const s32 Was = s_Value[i];
        s_Value[i] = Value;
        Setting.pApply( Value );
        const xbool bSaved = vita_config_SetInt( Setting.pKey, Value );
        vita_log( VB_INFO, "port settings: %s changed from %d to %d, %s", Setting.pKey, (int)Was, (int)Value,
                  bSaved ? "saved" : "NOT saved: lasts until the game is closed" );
    }

    g_AudioMgr.Play( "Select_Norm" );
    m_State = DIALOG_STATE_BACK;
}

//==============================================================================

void dlg_port_settings::OnPadDelete( ui_win* pWin )
{
    (void)pWin;

    // Defaults: shown now, taken by Accept
    if( m_State == DIALOG_STATE_ACTIVE )
    {
        g_AudioMgr.Play( "Select_Norm" );
        for( s32 i = 0; i < PORT_ROWS; i++ )
            SetRow( i, s_Settings[i].Default );
    }
}

//==============================================================================

void dlg_port_settings::OnUpdate( ui_win* pWin, f32 DeltaTime )
{
    (void)pWin;

    if( g_UiMgr->IsScreenScaling() && (UpdateScreenScaling( DeltaTime ) == FALSE) )
    {
        ShowControls( TRUE );
        GotoControl( m_pRowControl[0] );
        m_pRowControl[0]->SetFlag( WF_HIGHLIGHT, TRUE );
        g_UiMgr->SetScreenHighlight( m_pRowText[0]->GetPosition() );
    }

    g_UiMgr->UpdateGlowBar( DeltaTime );

    s32 HighLight = -1;
    for( s32 i = 0; i < PORT_ROWS; i++ )
    {
        if( IsSlider( s_Settings[i] ) )
            m_pRowText[i]->SetLabel( xwstring( xfs( "%s %d%%", s_Settings[i].pLabel, (int)GetRow( i ) ) ) );
        if( m_pRowControl[i]->GetFlags( WF_HIGHLIGHT ) )
        {
            HighLight = i;
            m_pRowText[i]->SetLabelColor( xcolor(255,252,204,255) );
            g_UiMgr->SetScreenHighlight( m_pRowText[i]->GetPosition() );
        }
        else
            m_pRowText[i]->SetLabelColor( xcolor(126,220,60,255) );
    }
    if( m_pButtonAccept->GetFlags( WF_HIGHLIGHT ) )
    {
        HighLight = PORT_ROWS;
        g_UiMgr->SetScreenHighlight( m_pButtonAccept->GetPosition() );
    }

    if( HighLight != m_CurrHL )
    {
        if( HighLight != -1 )
            g_AudioMgr.Play( "Cusor_Norm" );
        m_CurrHL = HighLight;
    }
}
