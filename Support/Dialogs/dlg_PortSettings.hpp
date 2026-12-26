//==============================================================================
//
//  dlg_PortSettings.hpp -- TARGET_VITA: the Port Settings menu
//
//  Opened by the button that is HEADSET SETUP on the Xbox (dlg_AVSettings.cpp),
//  from the main menu's settings and from the pause menu's. It is registered
//  under the headset dialog's name and derives from it, so the state manager's
//  headset states work unchanged. The settings are one table in the .cpp.
//
//==============================================================================

#ifndef DLG_PORTSETTINGS_HPP
#define DLG_PORTSETTINGS_HPP

#include "dlg_Headset.hpp"

enum { PORT_MAX_ROWS = 7 };            // rows that fit above the Accept button

extern void     dlg_port_settings_register ( ui_manager* pManager );
extern ui_win*  dlg_port_settings_factory  ( s32 UserID, ui_manager* pManager, ui_manager::dialog_tem* pDialogTem, const irect& Position, ui_win* pParent, s32 Flags, void* pUserData );

class dlg_port_settings : public dlg_headset
{
public:
    xbool               Create              ( s32                       UserID,
                                              ui_manager*               pManager,
                                              ui_manager::dialog_tem*   pDialogTem,
                                              const irect&              Position,
                                              ui_win*                   pParent,
                                              s32                       Flags,
                                              void*                     pUserData );

    virtual void        OnPadSelect         ( ui_win* pWin );
    virtual void        OnPadDelete         ( ui_win* pWin );
    virtual void        OnUpdate            ( ui_win* pWin, f32 DeltaTime );

protected:
    void                ShowControls        ( xbool bShow );
    s32                 GetRow              ( s32 Row );
    void                SetRow              ( s32 Row, s32 Value );

    ui_text*            m_pRowText   [ PORT_MAX_ROWS ];
    ui_control*         m_pRowControl[ PORT_MAX_ROWS ];    // ui_check, ui_combo or ui_slider, see the table
};

#endif // DLG_PORTSETTINGS_HPP
