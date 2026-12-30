#pragma once
#ifndef CATA_SRC_MP_MAGIC_H
#define CATA_SRC_MP_MAGIC_H

#include <map>
#include <string>

#include "coords_fwd.h"
#include "type_id.h"

class Character;
class Creature;
class event_bus;
class monster;
class spell;
class time_duration;

// Co-op diagnostics for spell content (Magiclysm, Sorcerer, Xedra, anything else
// that casts).  Magiclysm was downgraded from mod_coop::incompatible to
// mod_coop::warn on 2026-08-25 specifically so its real co-op behavior could be
// MEASURED rather than theorized — this file is that measurement.  Nothing in
// here changes game behavior; it only logs.
//
// Lives in an MP-only file (merge rule 1) so it can't conflict with upstream
// magic or event-bus churn.  The one SP-side touch is a single named callout in
// game::game() to register the subscriber — the event bus has no other
// registration point.
namespace cata_mp
{

// Register the co-op magic event subscriber.  Call once, next to the other
// event_bus subscribers in game::game().
void mp_subscribe_magic_events( event_bus &bus );

// True when this creature was created by a summon spell (carries a summoner).
// Used to tag monster-sync culls so "my summon vanished" reads unambiguously in
// the log instead of being indistinguishable from a local-mapgen phantom.
bool mp_is_summoned( const Creature &c );

// Turns since this instance last RESOLVED a spell, and which spell it was.
// Read by the host->client per-bodypart HP applier so an HP divergence can be
// attributed to a cast instead of to ordinary combat damage — without that
// context the two are the same signal.  Returns -1 when nothing has been cast.
int mp_turns_since_last_cast();
std::string mp_last_cast_spell();

// One-shot host-side dump of what the client's proxy NPC knows about magic.
// The proxy is assembled from char_stats + worn_sync, and neither carries
// known_magic — so this is EXPECTED to print zero spells and zero mana.  That
// is the root fact behind every host-side u_spell_level()/u_school_level()
// evaluating to 0 for the joining player (ROADMAP B4); log it rather than
// asserting it.
void mp_log_proxy_magic_state();

// TEMP diag (B3b/B4, 2026-10-19): logs `tag: <every non-default enchantment
// value>` whenever c's enchantment cache differs from what this tag last
// logged.  The client logs its own character (CLI-ENCH) and the host logs the
// client's copy (PROXY-ENCH), so the two can be diffed directly.  A spell buff
// whose enchantment reads u_spell_level() (Dark Sight: NIGHT_VIS) only matches
// if the copy has both the effect (B3b) and the client's spell levels (B4).
void mp_log_enchant_sig_if_changed( const Character &c, const char *tag );

// --- Client summon registration (ROADMAP B1) ------------------------------
//
// Measured 2026-08-25: a spell-summoned monster on the client is placed with
// mp_net_id == 0, and apply_monster_sync's in-region cull removes it on the
// very next sync -- 42ms after the cast, with the mana and material components
// already spent.  Net ids are only ever assigned host-side, so a client summon
// can never survive on its own.
//
// Fix is host authority, matching how the fork already handles vehicles and
// melee: the client does NOT keep its local copy.  It tells the host what to
// place and deletes its own, the host places the real monster and assigns the
// net id, and the ordinary monster broadcast delivers it back a tick later as a
// normal shared monster.  Costs one round-trip (~40ms local, ~100ms WAN)
// against a multi-thousand-move cast, and needs no new sync machinery or cull
// exemption afterwards.
//
// Called from add_summoned_mon() (magic_spell_effect.cpp), which every
// Magiclysm summon funnels through -- EOC_SUMMON_ZOMBIE and friends are only
// level-based selectors that re-cast a sub-spell with a plain `summon` effect.
// `summon_turns` is 0 for a PERMANENT summon.  No-op unless we are the client
// and the caster is our own avatar.
void mp_on_summon_placed( monster &mon, int summon_turns, bool permanent );

// Host: apply a {"type":"client_summon",...} packet.
void mp_handle_client_summon( const std::string &msg );

// --- Client summoned vehicles (ROADMAP B12) -------------------------------
//
// spell_effect::spawn_summoned_vehicle (Technomancer's Summon Floating Disk,
// Mojocycle, Co-op cycle) places a vehicle in the caster's world.  On the client
// that vehicle never gets a host net id, so the host never has it and the
// client's local-vehicle cull deletes it.  Same fix as B1's summons: the client
// asks the host to place it with SP's exact settings and the ordinary vehicle
// sync delivers it back (its snapshot carries `magic` and `summon_time_limit`).
// Unlike a monster summon there is nothing to clean up afterwards: the callout
// runs BEFORE the local add_vehicle, because SP drops the vehicle on the exact
// target tile.  Returns true when it handled the cast (we are the client and the
// caster is our own avatar); spawn_summoned_vehicle then places nothing locally.
bool mp_client_summon_vehicle( const spell &sp, Creature &caster, const tripoint_bub_ms &target );

// Client debug menu "Spawn a vehicle": vehicles are host-simulated, so a copy
// spawned only in the client's world can't be driven ("No vehicle here to
// control"), never shows on the host, and the client's own vehicle cull deletes it
// (CLI-VEH-CULL-LOCAL).  Client: send the pick to the host (the client_summon_vehicle
// packet with "debug":true) and return true so the SP spawn is skipped; the vehicle
// reaches both screens through the normal vehicle broadcast.  `status` is the
// veh_spawn_status the debug menu chose.  False on the host / outside MP.
bool mp_client_debug_spawn_vehicle( const std::string &proto, const tripoint_bub_ms &dest,
                                    int status );

// Host: apply a {"type":"client_summon_vehicle",...} packet (spell or "debug").
void mp_handle_client_summon_vehicle( const std::string &msg );

// --- Client monster-identity spells (ROADMAP B15) -------------------------
//
// Measured 2026-10-14: a client charm, polymorph or banish changed only the
// client's copy of the monster.  The host never heard, so its next broadcast
// reverted the charm and the type, and a banish arrived as a full-HP "hit"
// that the host turned into an ordinary kill (corpse, loot, kill credit).
//
// Same shape as client summons: the client has already resolved the spell
// (success roll, the polymorph result, the charm duration), so it sends the
// RESULT and the host applies it through the same SP call the spell used.
// Nothing is re-rolled host-side.  `op` is "poly", "charm" or "banish".
// Called from magical_polymorph, charm_monster and banishment
// (magic_spell_effect.cpp).  No-op unless we are the client, the caster is our
// own avatar, and the monster is a synced one (has a net id).
void mp_on_monster_spell_op( monster &mon, const Creature &caster, const char *op );

// --- Client spell effects on monsters (ROADMAP B3a) -----------------------
//
// Measured 2026-10-15: a client Slow put magic_slowed on the client's copy of
// the zombie only.  The host's monster never had it (so it moved at full
// speed), and the copy kept it at full duration forever, because the client
// runs no monster turns to tick it down.
//
// Unlike the B15 ops this sends the CALL, not the result: add_effect stacks
// onto an effect the monster already has, so the host replays SP's own
// add_effect( effect, duration ) on its monster and gets the same answer SP
// would, immunity included.  The host's record then carries the outcome back
// (effects in the monster sync).  Called from add_effect_to_target
// (magic_spell_effect.cpp) right after SP's add_effect.  No-op unless we are
// the client, the caster is our own avatar, and the target is a synced monster.
void mp_on_spell_effect_applied( Creature &target, const Creature &caster,
                                 const efftype_id &eff, const time_duration &dur );

// DIAG (2026-10-21, 2b "haste/slow on monsters"): a mod_moves spell (Impalement,
// Cold Snap, Final Grasp ...) changes the target's moves, which no screen shows.
// Called from spell_effect::mod_moves (magic_spell_effect.cpp) right after SP's
// mod_moves.  Logs who cast it, on what, the delta and the moves after; nothing
// carries a client's change to the host, so the log says so.
void mp_on_spell_mod_moves( const Creature &target, const Creature &caster, int delta );

// --- Friendly fire from the client (ROADMAP B5) ---------------------------
//
// Measured 2026-10-15: a client Firebolt / Slow on the host landed only on the
// host's stand-in in the client's world (HOST-PROXY-DAMAGE 20/15/11/20,
// PARTNER-SPELL-LOCAL-EFFECT), and the host never lost HP or got slowed.  The
// host's hits on the client already land (proxy damage -> BP-DAMAGE-SYNTH,
// effects -> the stage-2 hand-off).  So the client now forwards a spell that
// targets allies AND hostiles, like a heal, and the host resolves just the hit
// on its own tile -- not cast_all_effects, which would re-blast an area spell
// around the host.  Defined in magic_spell_effect.cpp, where damage_targets()
// lives.
void mp_spell_hit_single_target( const spell &sp, Creature &caster,
                                 const tripoint_bub_ms &target );

// Host: apply a {"type":"client_monster_op",...} packet.
void mp_handle_client_monster_op( const std::string &msg );

// --- Deliberate client HP changes (ROADMAP B2) ----------------------------
//
// The host's proxy HP is authoritative: apply_monster_sync's sibling, the
// bodyparts applier, does an unconditional set_part_hp_cur() with the host's
// value.  So anything the CLIENT does to its own HP is discarded on the next
// sync -- a Restoration self-heal is reverted, and an Animist HP cost is
// refunded, which is a cheat rather than a mere break.
//
// Measured 2026-08-25: that overwrite fires CONSTANTLY, 2448 times in one
// session with deltas of +1..+5, because the client's avatar and the host's
// proxy each run their own natural regen.  That measurement is why this is an
// EXPLICIT EVENT channel and not the HP-diff channel originally specced:
// natural regen goes through Character::heal() -> mod_part_hp_cur(), the very
// same chokepoint spells use, so a diff (or a blind hook) would report the
// client's regen to a host that is already computing its own and the character
// would double-heal.  Contamination is continuous, so no threshold filters it.
//
// Instead, reporting is ARMED only around genuinely deliberate changes.  Scope
// one of these around the mutation and nothing else is ever reported.
class mp_hp_event_scope
{
    public:
        explicit mp_hp_event_scope( const std::string &source );
        ~mp_hp_event_scope();
        mp_hp_event_scope( const mp_hp_event_scope & ) = delete;
        mp_hp_event_scope &operator=( const mp_hp_event_scope & ) = delete;
        mp_hp_event_scope( mp_hp_event_scope && ) = delete;
        mp_hp_event_scope &operator=( mp_hp_event_scope && ) = delete;
};

// Debug-menu body edits on the client's own character ("Set hit points",
// "Normalize body stats", "Set pain", ...).  Current HP and pain are host-owned
// (the world hurts the proxy), so a local edit was reverted by the next state
// packet, and the client even narrated the revert as damage (BP-DAMAGE-SYNTH /
// CLI-HURT, 2026-10-14).  The debug setters write HP absolutely
// (set_part_hp_cur / set_all_parts_hp_to_max), around mp_note_hp_event, so
// this scope snapshots HP and pain on entry and reports the difference on exit
// through the client_hp channel (src "debug", plus the new pain).  No-op
// unless we are the client and `who` is our own avatar.
class mp_debug_body_edit_scope
{
    public:
        explicit mp_debug_body_edit_scope( const Character &who );
        ~mp_debug_body_edit_scope();
        mp_debug_body_edit_scope( const mp_debug_body_edit_scope & ) = delete;
        mp_debug_body_edit_scope &operator=( const mp_debug_body_edit_scope & ) = delete;
    private:
        const Character *who_ = nullptr;
        std::map<std::string, int> hp_;
        int pain_ = 0;
};

// Called from Character::mod_part_hp_cur().  No-op unless a scope is armed, we
// are the client, and `who` is our own avatar.  Accumulates per-bodypart; the
// scope's destructor sends one packet for the whole change (healall touches
// every part, and that should not be a dozen packets).
void mp_note_hp_event( const Character &who, const bodypart_id &bp, int delta );

// client_hp sequencing (same scheme as act_pos / pos_seq).  Client: the number
// of the last client_hp it sent.  Host: the last one it applied, echoed in each
// state as "hp_seq"; the client skips the HP of a state older than its last send.
// Reset on every join / reconnect / rejoin, both sides.
int mp_client_hp_seq();
int mp_host_hp_seq();
void mp_client_hp_seq_reset();
void mp_host_hp_seq_reset();

// Diagnostic for ally-targeted spells (ROADMAP B5).  Called from
// spell::is_valid_target's creature branch.  Fires only in co-op, only when the
// spell accepts allies, and only for the partner's proxy -- otherwise every
// targeting sweep over every creature would spam.  Rate-limited to one line per
// distinct (spell, verdict) so holding the cursor still does not flood.
void mp_log_ally_target_check( const Creature &caster, const Creature &target,
                               const std::string &spell_id_str, int attitude,
                               bool accepts_ally, bool verdict );

// --- Partner-targeted spells (ROADMAP B5) --------------------------------
//
// The other player is an NPC proxy in your world -- a puppet.  A support spell
// aimed at them heals/buffs the puppet and the real person never learns of it.
// Measured 2026-08-25: druidic_healing billed the caster 15 HP
// (CLI-HP-EVENT arm_l -15) and emitted no corresponding heal event at all,
// because the thing healed was not an avatar.
//
// Returns true when it has taken responsibility for this target: the spell was
// forwarded and the caller must NOT apply it locally.  False means "not mine",
// and the normal SP path runs unchanged.
//
// v1 forwards DELIBERATE SUPPORT ONLY -- spells that accept `ally` but not
// `hostile`.  A spell that accepts both is an area attack that caught the
// partner incidentally, and forwarding it would need the whole blast geometry
// re-resolved on the far side to be correct; those keep today's behavior
// (partner untouched) until that is worth building.  Of the 124 Magiclysm
// spells accepting `ally`, 18 are support and 106 are area attacks.
bool mp_dispatch_spell_at_partner( const spell &sp, Creature &caster, Creature &target );

// Co-op guard for long casts.  SP's safe-mode warns about hostiles near YOU; this
// asks about hostiles near your PARTNER, which is the half of the shared world you
// cannot see and the half that decides whether committing to a multi-minute cast is
// suicide for the pair.  True = go ahead (the overwhelmingly common answer): outside
// MP, with no partner, for casts under MP_LONG_CAST_MOVES, or when the partner is
// clear.  False only when the player answered "no" to the prompt.
bool mp_confirm_long_cast( const spell &sp, Character &caster );

// Browse-only spell menu.  While a player is locked (no moves: waiting on the
// partner's turn) the spell menu still opens, as the crafting and pickup menus
// do, but every entry is disabled: readable, not selectable, exactly like a
// spell the player can't afford.  Unlike crafting, a cast is not queued for the
// next grant: its start-of-cast decisions (danger prompt, fast-forward
// eligibility, the tile-ring seed) would run against a turn that is over by the
// time the grant arrives.  Decided once when the menu is built and not
// re-checked: moves arriving while it is open don't unlock it — reopen it.
// True in a co-op session when `who` has no moves.  Called from
// known_magic::select_spell() (magic.cpp).
bool mp_spell_menu_browse_only( const Character &who );

// The same rule for any menu that acts the moment an entry is picked; `menu` names
// it in the log.  Also used by the bionics and mutations screens.
bool mp_menu_browse_only( const Character &who, const char *menu );

// Receiver: apply a {"type":"partner_spell",...} packet to our own avatar.
// Symmetric -- host and client both send and both receive.
void mp_handle_partner_spell( const std::string &msg );

// Host: ask the stop-activity queries a partner's friendly-fire hit deferred out
// of packet processing.  Called from the main loop (client_resolve_pending_ui).
void mp_host_resolve_pending_ui();

// Host: apply a {"type":"client_hp",...} packet to the proxy.  Runs in
// handle_remote_action, which process_mp_events() drains before
// grant_client_turn() and therefore before serialize_remote_player_state() --
// so the absolute HP the host broadcasts back already includes this, and the
// round-trip is consistent instead of fighting itself.
void mp_handle_client_hp( const std::string &msg );

} // namespace cata_mp

#endif // CATA_SRC_MP_MAGIC_H
