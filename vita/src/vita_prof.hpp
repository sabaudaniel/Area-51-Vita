//==============================================================================
//  vita_prof.hpp: dev profile (!X_RETAIL), nothing in retail builds.
//
//  VITA_PART( "name" ) times the enclosing scope as a part of an NPC's logic.
//  Self time: entering a part stops the clock of the one around it, so the parts
//  add up to the whole. Counts only below VITA_PART_NPC (character::OnAdvanceLogic),
//  so shared code (loco, physics, bones) run for the player is left out.
//  Logged with each frame timing as "npc parts" (vita_engine.cpp).
//==============================================================================
#ifndef VITA_PROF_HPP
#define VITA_PROF_HPP

#if defined(TARGET_VITA) && !defined(X_RETAIL)

u32   vita_prof_NowUS    ( void );
void  vita_prof_Add      ( const char* pName, u32 US );
xbool vita_prof_PartEnter( const char* pName, xbool bRoot );    // FALSE: not in an NPC's logic
void  vita_prof_PartLeave( void );
void  vita_prof_NpcCollision( u32 US );                         // counted beside the parts, not as one
void  vita_prof_NpcHidden   ( f32 Secs, f32 Dist );             // since it (or its shadow) was drawn, 0 = last frame; cm to the camera
void  vita_prof_NpcSkipped  ( void );                           // no logic in this frame (character::HalfRateSkip)
void  vita_prof_NpcFar      ( f32 Secs, f32 Dist, xbool bStuck, xbool bShot );  // a logic step of one out of view, at either rate

// Bone poses, NEON against the original maths (config.ini FastMath: 1 NEON, 0 original, 2 A/B every pose + check)
extern s32 g_VitaFastMath;                                      // x_math.cpp
s32   vita_math_PoseBegin( void );                              // sets g_VitaFastMath; 0 original, 1 NEON, 2 NEON + check
void  vita_math_PoseEnd  ( s32 Mode, u32 US, s32 nBones );
void  vita_math_PoseCheck( s32 nValues, s32 nDifferent, f32 Worst );

struct vita_part_scope
{
    xbool bOn;
    vita_part_scope( const char* p, xbool bRoot ) : bOn( vita_prof_PartEnter( p, bRoot ) ) {}
    ~vita_part_scope() { if( bOn ) vita_prof_PartLeave(); }
};

struct vita_npc_collision_scope
{
    u32 T0;
    vita_npc_collision_scope() : T0( vita_prof_NowUS() ) {}
    ~vita_npc_collision_scope() { vita_prof_NpcCollision( vita_prof_NowUS() - T0 ); }
};

#define VITA_PART( n )          vita_part_scope _VitaPart( n, FALSE )
#define VITA_PART_NPC( n )      vita_part_scope _VitaPart( n, TRUE )
#define VITA_NPC_COLLISION()    vita_npc_collision_scope _VitaNpcCollision
#define VITA_NPC_HIDDEN( s, d ) vita_prof_NpcHidden( s, d )
#define VITA_NPC_SKIPPED()      vita_prof_NpcSkipped()
#define VITA_NPC_FAR( s, d, k, f ) vita_prof_NpcFar( s, d, k, f )

#else

#define VITA_PART( n )
#define VITA_PART_NPC( n )
#define VITA_NPC_COLLISION()
#define VITA_NPC_HIDDEN( s, d )
#define VITA_NPC_SKIPPED()
#define VITA_NPC_FAR( s, d, k, f )

#endif
#endif // VITA_PROF_HPP
