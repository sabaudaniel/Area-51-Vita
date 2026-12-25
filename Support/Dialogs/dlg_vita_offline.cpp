//==============================================================================
//  dlg_vita_offline.cpp -- the online/multiplayer dialogs, absent on the Vita
//
//  Xbox: Dialogs/XBOX/dlg_MultiPlayerXBOX.cpp, dlg_OnlineMainXBOX.cpp, and
//  dlg_OnlineConnect.cpp. Multiplayer is out of scope, so these dialogs are
//  not registered, and the main menu hides Split Screen and Online (the
//  HIDE_ defines in dlg_MainMenu.hpp): opening them would crash, because
//  OpenDialog finds no such dialog.
//==============================================================================

#include "x_files.hpp"

class ui_manager;

void dlg_multi_player_register   ( ui_manager* pManager ) { (void)pManager; }
void dlg_online_main_register    ( ui_manager* pManager ) { (void)pManager; }
void dlg_online_connect_register ( ui_manager* pManager ) { (void)pManager; }
