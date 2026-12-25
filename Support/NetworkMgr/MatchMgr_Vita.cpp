//==============================================================================
//  MatchMgr_Vita.cpp -- match manager and headset, offline (no online play)
//
//  The Xbox implements these with Xbox Live (MatchMgr_XBOX.cpp, Headset_XBOX.cpp),
//  the PS2 with GameSpy. Multiplayer is out of scope on the Vita, so every
//  request finds nothing: no login, no servers, no buddies, no voice.
//  The rest of match_mgr is shared code (MatchMgr_Common.cpp).
//==============================================================================

#include "x_files.hpp"
#include "NetworkMgr/MatchMgr.hpp"
#include "NetworkMgr/Voice/Headset.hpp"

void  match_mgr::SetState( match_mgr_state Mode )                    { m_State = Mode; }
void  match_mgr::StartLogin( void )                                  { x_DebugMsg( "match_mgr: no online play on the Vita\n" ); }
void  match_mgr::StartIndirectLookup( void )                         { }
void  match_mgr::StartAcquisition( match_acquire AcquisitionMode )   { (void)AcquisitionMode; }
xbool match_mgr::IsAcquireComplete( void )                           { return TRUE; }              // nothing to find
xbool match_mgr::ReceivePacket( net_address& Remote, bitstream& Bitstream ) { (void)Remote; (void)Bitstream; return FALSE; }

const extended_info* match_mgr::GetExtendedServerInfo( s32 Index )   { (void)Index; return NULL; }
void* match_mgr::GetDownloadData( s32& Length )                      { Length = 0; return NULL; }

xbool match_mgr::AddBuddy          ( const buddy_info& Buddy )                 { (void)Buddy; return FALSE; }
xbool match_mgr::DeleteBuddy       ( const buddy_info& Buddy )                 { (void)Buddy; return FALSE; }
xbool match_mgr::InviteBuddy       ( buddy_info& Info )                        { (void)Info;  return FALSE; }
xbool match_mgr::JoinBuddy         ( buddy_info& Info )                        { (void)Info;  return FALSE; }
xbool match_mgr::AnswerBuddyInvite ( buddy_info& Info, buddy_answer Answer )   { (void)Info; (void)Answer; return FALSE; }
void  match_mgr::AnswerBuddyRequest( buddy_info& Info, buddy_answer Answer )   { (void)Info; (void)Answer; }
void  match_mgr::CancelBuddyInvite ( buddy_info& Info )                        { (void)Info; }

xbool match_mgr::IsPlayerMuted   ( u64 Identifier )                  { (void)Identifier; return FALSE; }
void  match_mgr::SetIsPlayerMuted( u64 Identifier, xbool IsMuted )   { (void)Identifier; (void)IsMuted; }
void  match_mgr::SendFeedback    ( u64 Identifier, const char* pName, player_feedback Type ) { (void)Identifier; (void)pName; (void)Type; }

//------------------------------------------------------------------------------
//  Headset: none on the Vita (voice chat is online-only).

void headset::Update         ( f32 DeltaTime ) { (void)DeltaTime; }
void headset::OnHeadsetInsert( void )          { }
void headset::OnHeadsetRemove( void )          { }
