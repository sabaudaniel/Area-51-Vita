//==============================================================================
//  
//  dlg_ProfileOptions.hpp
//  
//==============================================================================

#ifndef DLG_PROFILE_OPTIONS_HPP
#define DLG_PROFILE_OPTIONS_HPP

//==============================================================================
//  INCLUDES
//==============================================================================

#include "UI/ui_dialog.hpp"
#include "UI/ui_frame.hpp"
#include "UI/ui_text.hpp"
#include "UI/ui_combo.hpp"
#include "UI/ui_blankbox.hpp"
#include "UI/ui_button.hpp"
#include "UI/ui_check.hpp"

#include "dlg_PopUp.hpp"

//==============================================================================
//  DEFINES
//==============================================================================

// TARGET_VITA: no multiplayer, so Avatar and Online Status are hidden. To bring one back, remove its define
#if defined(TARGET_VITA)
#define HIDE_PROFILE_AVATAR
#define HIDE_PROFILE_ONLINE_STATUS
#define SHOW_PORT_SETTINGS              // dlg_PortSettings.cpp
#endif
#if defined(SHOW_PORT_SETTINGS) && !defined(HIDE_PROFILE_AVATAR)
#error "Port Settings uses the Avatar entry's navigation row (1): give it another one"
#endif

// The IDs must match the order of the control tables: GotoControl() uses them as child indices,
// and they give each button its row
enum profile_options_controls
{
	IDC_PROFILE_OPTIONS_CONTROLS,
#ifdef SHOW_PORT_SETTINGS
    IDC_PROFILE_OPTIONS_PORT,
#endif
#ifndef HIDE_PROFILE_AVATAR
    IDC_PROFILE_OPTIONS_AVATAR,
#endif
    IDC_PROFILE_OPTIONS_DIFFICULTY,
#ifndef HIDE_PROFILE_ONLINE_STATUS
    IDC_PROFILE_ONLINE_STATUS,
#endif
    IDC_PROFILE_OPTIONS_AUTOSAVE,
    IDC_PROFILE_OPTIONS_ACCEPT,

    IDC_PROFILE_DIFFICULTY_BBOX,
    IDC_PROFILE_DIFFICULTY_SELECT,

#ifndef HIDE_PROFILE_ONLINE_STATUS
    IDC_PROFILE_STATUS_BBOX,
    IDC_PROFILE_STATUS_SELECT,
#endif

    IDC_PROFILE_AUTOSAVE_BBOX,
    IDC_PROFILE_AUTOSAVE_SELECT,

    IDC_PROFILE_OPTIONS_NAV_TEXT,

    // hidden items: not in the menu, only here so the code that names them compiles
#ifdef HIDE_PROFILE_AVATAR
    IDC_PROFILE_OPTIONS_AVATAR,
#endif
#ifdef HIDE_PROFILE_ONLINE_STATUS
    IDC_PROFILE_ONLINE_STATUS,
    IDC_PROFILE_STATUS_BBOX,
    IDC_PROFILE_STATUS_SELECT,
#endif
};


enum profile_dlg_types
{
    PROFILE_OPTIONS_NORMAL,
    PROFILE_OPTIONS_PAUSE,
};

//==============================================================================
//  dlg_profile_options
//==============================================================================

extern void     dlg_profile_options_register  ( ui_manager* pManager );
extern ui_win*  dlg_profile_options_factory   ( s32 UserID, ui_manager* pManager, ui_manager::dialog_tem* pDialogTem, const irect& Position, ui_win* pParent, s32 Flags, void* pUserData );

class ui_button;

class dlg_profile_options : public ui_dialog
{
public:
                        dlg_profile_options       ( void );
    virtual            ~dlg_profile_options       ( void );

    xbool               Create              ( s32                       UserID,
                                              ui_manager*               pManager,
                                              ui_manager::dialog_tem*   pDialogTem,
                                              const irect&              Position,
                                              ui_win*                   pParent,
                                              s32                       Flags,
                                              void*                     pUserData);
    
    void                Configure           ( profile_dlg_types         Type,
                                              xbool                     bCreate );

    virtual void        Destroy             ( void );

    virtual void        Render              ( s32 ox=0, s32 oy=0 );

    virtual void        OnPadSelect         ( ui_win* pWin );
    virtual void        OnPadBack           ( ui_win* pWin );

    virtual void        OnUpdate            ( ui_win* pWin, f32 DeltaTime );

    void                OnSaveProfileCB     ( void );

    #if defined(TARGET_XBOX) || defined(TARGET_VITA)   // TARGET_VITA: HDD profile save
    void                OnProfileCreateCB   ( void );
    #endif

protected:
    ui_frame*           m_pFrame1;

    ui_button*			m_pButtonControls;
    ui_button*          m_pButtonAvatar;
    ui_button*          m_pButtonPort;              // Port Settings (Vita), else NULL
    ui_button*          m_pButtonDifficulty;
    ui_button*          m_pButtonOnlineStatus;
    ui_button*          m_pButtonAutosave;
    ui_button*          m_pButtonCreate;
    ui_button*          m_pButtonBelowDifficulty;   // covered by the difficulty box while that is open

    ui_blankbox*        m_pDifficultyBBox;
    ui_blankbox*        m_pOnlineStatusBBox;
    ui_blankbox*        m_pAutosaveBBox;

    ui_combo*           m_pDifficultySelect;
    ui_combo*           m_pOnlineStatusSelect;
    ui_combo*           m_pAutosaveSelect;

    ui_text*            m_pNavText;

    s32                 m_CurrHL;

    profile_dlg_types   m_Type;
    xbool               m_bCreate;
    s32                 m_iCard;

    dlg_popup*          m_PopUp;
    s32                 m_PopUpType;
    s32                 m_PopUpResult;

#if defined(TARGET_XBOX) || defined(TARGET_VITA)   // TARGET_VITA: HDD profile save
    s32                 m_BlocksRequired;
#endif
};

//==============================================================================
#endif // DLG_PROFILE_OPTIONS_HPP
//==============================================================================
