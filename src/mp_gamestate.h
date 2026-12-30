#pragma once
#ifndef CATA_SRC_MP_GAMESTATE_H
#define CATA_SRC_MP_GAMESTATE_H

#include "activity_type.h"
#include "character_id.h"
#include "coordinates.h"
#include "enums.h" // object_type — used by mp_client_dispatch_grab_if_changed
#include "type_id.h" // itype_id — used by mp_log_craft_tool_shortfall
#include <cstdint>
#include <functional>
#include <map>
#include <string>

class npc;
class Character;
class Creature;
class item;
class item_location;
class item_pocket;
class monster;
class player_activity;
class spell;
struct WORLD;
enum action_id : int;

namespace cata_mp {

// Called once per game turn from do_turn() — drains the event queue and
// processes connect/disconnect/action events from remote players.
void process_mp_events();

// RAII scope guard for UI that builds item_location references into a live
// map/vehicle item stack and then blocks on a keypress (pickup, examine,
// advanced inventory). Both process_mp_events() (host) and
// client_process_incoming() (client) can run re-entrantly while such a menu
// is blocked waiting for input — see sdltiles.cpp's mp_pump_if_host() and
// handle_action.cpp's per-poll network pump. If an incoming message mutates
// the exact item stack the open menu is displaying, its cached
// item_location entries go stale mid-menu and a subsequent unguarded
// dereference (inside upstream pickup/inventory UI code, which has no
// reason to expect concurrent mutation) crashes. While any guard is alive,
// tile/vehicle-cargo item mutations are deferred instead of applied
// immediately; they run once the last guard goes out of scope, back in a
// valid non-reentrant context. See ROADMAP for the 2026-07-26 crash report
// this guards against.
class mp_ui_item_ref_guard
{
    public:
        mp_ui_item_ref_guard();
        ~mp_ui_item_ref_guard();
        mp_ui_item_ref_guard( const mp_ui_item_ref_guard & ) = delete;
        mp_ui_item_ref_guard &operator=( const mp_ui_item_ref_guard & ) = delete;
};

// True while any mp_ui_item_ref_guard is alive. Mutation sites that touch a
// map tile's or vehicle cargo part's item stack should check this and defer
// via mp_defer_item_apply() instead of mutating immediately.
bool mp_ui_holds_item_refs();

// Queues fn to run once the last mp_ui_item_ref_guard goes out of scope.
// Only meaningful to call while mp_ui_holds_item_refs() is true.
void mp_defer_item_apply( std::function<void()> fn );

// Drains deferred item applies once nothing holds item references. Needed because
// a short-activity hold ends with the activity, not with a guard destructor.
void mp_drain_deferred_item_applies_if_free();

// MP DIAGNOSTIC 2026-08-17 — SIGSEGV in inventory_selector::process_input, twice.
//
// mp_ui_item_ref_guard is instantiated in exactly four places, all in
// handle_action.cpp (pickup, examine, aim, pickup_switch). The INVENTORY SELECTOR
// is not one of them, so while game_menus::inv::consume() has a selector open,
// mp_ui_holds_item_refs() reads false and the host_inv apply runs
// inv->clear() + add_items_bulk immediately — invalidating every item_location the
// selector is holding. The next keypress dereferences one and segfaults.
//
// This pair is a PROBE, not the fix: mp_inv_ui_open() reports whether a selector
// is up, and the item-apply sites log when they mutate while one is. If the log
// confirms it, the fix is to promote this into a real mp_ui_item_ref_guard inside
// inv_internal() — one RAII line covering every inventory menu at once, rather
// than the guard being bolted onto call sites one at a time forever.
class mp_inv_ui_probe
{
    public:
        mp_inv_ui_probe();
        ~mp_inv_ui_probe();
        mp_inv_ui_probe( const mp_inv_ui_probe & ) = delete;
        mp_inv_ui_probe &operator=( const mp_inv_ui_probe & ) = delete;
};
bool mp_inv_ui_open();

// Drops item_locations cached in global UI state whose targets MP has just
// destroyed. Call after any authoritative item replacement — see the definition.
void mp_prune_dead_item_ui_refs();

// Returns a JSON string describing the remote player's current position,
// HP, and nearby visible tiles. Sent to the client after each action.
// skip_tile_scan=true omits the radius-20 tile scans and emits an empty
// "tile_changes" instead. Used by the "wait" ack (942 of 945 acks during a long
// activity), which mutates no world state and exists only to carry moves=0 —
// yet was rebuilding the entire world, tile scans included, at ~58ms a time.
// The grant broadcast still performs a full scan every turn, so changes are still
// delivered; at worst by one turn later (~120ms) than before.
std::string serialize_remote_player_state( bool skip_tile_scan = false );

// Heartbeat-measured network RTT for the co-op panel (io thread → game thread).
// Client side measures it directly; host side reads the value the client mirrors.
int mp_client_measured_rtt_ms();
int mp_host_partner_rtt_ms();

// Returns true if the given character_id belongs to a remote player NPC.
// Used by monmove() to skip AI processing for human-controlled NPCs.
bool is_remote_player( character_id id );

// True if `id` belongs to the MP partner's proxy NPC — works on either side.
// (host: matches the client's proxy; client: matches the host's proxy.)
bool is_partner_npc( character_id id );

// Suppress relaying messages emitted inside this scope to the partner.
//
// The relay forwards anything add_msg'd with a "You " prefix, on the assumption
// that it describes something the avatar DID.  Some messages are pure local UI
// advisories about a menu the player just opened, and mean nothing to the other
// player: opening the cast dialog prints one "cannot_cast_message" per magic
// school with no currently-castable spell, so the partner sees "<name> can'ts
// cast that spell right now!" every time you press # — before any spell is even
// chosen, and mangled by the third-person verb conjugation on the way.
//
// Suppression is by PROVENANCE, not by matching the rendered text.  The existing
// exclusions in the capture functions compare English literals against strings
// add_msg has already translated, so they silently stop working in a translated
// UI (see the 2026-08-23 ROADMAP entry).  A scope has no such problem.
class mp_local_msg_scope
{
    public:
        mp_local_msg_scope();
        ~mp_local_msg_scope();
        mp_local_msg_scope( const mp_local_msg_scope & ) = delete;
        mp_local_msg_scope &operator=( const mp_local_msg_scope & ) = delete;
        mp_local_msg_scope( mp_local_msg_scope && ) = delete;
        mp_local_msg_scope &operator=( mp_local_msg_scope && ) = delete;
    private:
        // Message count at scope entry.  Only [entry, exit) is suppressed --
        // an earlier version raised a single floor at scope exit, which also
        // swallowed anything emitted before the scope but not yet drained by
        // the relay (a real combat line in the same window would have been
        // lost).
        unsigned long long start = 0;
};

// Host: wraps npc::add_msg_player_or_npc.  The client's proxy is an npc, so SP
// picks the NPC variant ("The %1$s lunges at <npcname>, but they dodge!") and
// the relay could only swap the name, leaving "lunges at you, but they dodge"
// and "penetrating their armor".  For the proxy, this queues SP's own PLAYER
// variant for the client instead ("but you dodge!", already translated) and
// keeps the NPC variant emitted inside the scope off the relay, so the client
// gets one line, not both.  The host still sees the NPC variant.  No-op for
// any other npc, and on the client.
// Client: wraps the client's own action (do_turn's handle_action() call).  A
// sound the client's game makes inside it, or inside the activity loop (see
// mp_client_note_activity_loop_start), is the client's doing (a gunshot, a
// spoken spell, a thrown item landing) and is forwarded for the host's
// monsters to hear.  Sounds its world simulates outside these windows are not:
// the host's world makes its own.
class mp_client_action_scope
{
    public:
        mp_client_action_scope();
        ~mp_client_action_scope();
        mp_client_action_scope( const mp_client_action_scope & ) = delete;
        mp_client_action_scope &operator=( const mp_client_action_scope & ) = delete;
        mp_client_action_scope( mp_client_action_scope && ) = delete;
        mp_client_action_scope &operator=( mp_client_action_scope && ) = delete;
    private:
        bool active = false;
};

class mp_proxy_msg_scope
{
    public:
        mp_proxy_msg_scope( const Character &who, const std::string &player_msg );
        ~mp_proxy_msg_scope();
        mp_proxy_msg_scope( const mp_proxy_msg_scope & ) = delete;
        mp_proxy_msg_scope &operator=( const mp_proxy_msg_scope & ) = delete;
        mp_proxy_msg_scope( mp_proxy_msg_scope && ) = delete;
        mp_proxy_msg_scope &operator=( mp_proxy_msg_scope && ) = delete;
    private:
        bool active = false;
        unsigned long long start = 0;
};

// True once per GAME turn rather than once per do_turn() call, so per-turn work
// is not repeated while a player is locked and the calendar is frozen.  Always
// true in single player.  See the definition for the measurement behind it.
bool mp_should_run_per_turn_upkeep();

// Progress suffix for the co-op parity fix: the partner's HUD already shows a
// percentage for a timed activity, so the player doing it should see the same
// number.  Returns "" in single player and whenever the activity has no
// meaningful duration, so SP display is untouched.
std::string mp_activity_percent_suffix( int moves_total, int moves_left );

// Shift the "was I hit?" narration baseline for one bodypart by `delta`, so the
// host's echo of an HP change the CLIENT itself caused is not reported as
// incoming damage.  Narration only; does not change HP.
void mp_hp_baseline_adjust( const std::string &bp_str, int delta );
// Host: the client-reported HP change just applied to the proxy (client_hp) is
// not damage, so keep it out of the FF hurt hold's per-part baseline.
void mp_hurt_baseline_adjust( const bodypart_id &bp, int delta );

// A monster friendly to one player must be friendly to the other.
//
// SP draws a hard line between "the avatar" and "an NPC" when deciding whether
// a friendly monster stays friendly: monster::attitude() grants MATT_FRIEND to
// the avatar unconditionally, but to an NPC only when the monster is not of
// species ZOMBIE ("Zombies don't understand not attacking NPCs").  That rule is
// right for a bystander NPC and wrong for a co-op partner, who is a player
// wearing an NPC proxy — so an Animist's summoned undead would maul their own
// teammate while behaving perfectly toward the summoner.
//
// True when `guy` is the other player's proxy in an active co-op session.
// False in single player, so SP behavior is untouched.
bool mp_partner_shares_friendly( const Character &guy );

// True when the partner (on the other end of the connection) is currently
// in an interruptible "wait several minutes" activity.  Reads the activity
// id last broadcast over the wire — works in either direction (client sees
// host's wait; host sees client's wait).
bool is_partner_in_wait_activity();

// True when the partner reported themselves RED — no free turn, waiting on the
// grant/lockstep cycle.  Carried explicitly on the wire in both directions
// because it cannot be derived locally: under lockstep the two calendars are
// the same clock, so "has the partner had turns" is unanswerable from timing
// alone.  Used by the intent hint to know when a staged arrow is still true.
bool mp_partner_is_waiting();

// Minimum moves_total for the partner's activity to surface the "Help with
// task" bump-menu entry.  Below this threshold the activity is short enough
// that the menu interaction friction outweighs the helper bonus.  ~10000
// moves ≈ 100 turns ≈ ~100 seconds real-time under MP lockstep cadence.
constexpr int HELPER_MIN_MOVES_TOTAL = 10000;

// True when the partner is currently in the helper activity (ACT_HELP_PARTNER),
// committed to helping with our long task.  Read by Character::get_crafting_helpers()
// to decide whether to include the partner proxy NPC in the SP helper list
// (which feeds skill / proficiency / time-bonus math).
bool is_partner_helping_us();

// True when the partner's current activity is one that SP's helper system
// supports (crafting, construction, vehicle, butchery, disassembly).  Reading
// is intentionally excluded — its "learn alongside" semantics need separate
// design.  Used by the bump-menu gate.
bool partner_activity_accepts_help();

// Total moves required by the partner's current activity (act.moves_total),
// snapshotted by the partner's actor::start() and propagated each tick.  Read
// by the bump-menu predicate.  Zero when partner is idle.
int partner_activity_moves_total();

// Last progress percent (0-100) the partner reported for their current
// activity.  Used by the helper's local wait popup to mirror the lead's
// actual progress (otherwise the helper's popup tracks ACT_HELP_PARTNER's
// long fallback duration and reads as 1% throughout the entire help).
int partner_activity_pct();

// True when both avatars are committed to non-interactive activities (host
// has an activity AND partner has an activity per the heartbeat).  When true,
// wait_for_client_action() drops its 16ms per-iter throttle so turns advance
// as fast as the network round-trip allows — long crafts/sleeps don't
// require watching a 1Hz progress bar for 8 game-hours.  Activity completion,
// distraction prompts, or manual interrupts all break burst mode naturally.
bool mp_in_burst_mode();

// Host-only: queue a one-shot "wake_client" signal that piggy-backs on the
// next serialize_remote_player_state broadcast.  Client consumes it and
// cancels its own wait activity.  Used by the host's tap-on-shoulder
// dispatch when the host is interrupting the client's wait.
void mark_wake_client_pending();

// Host-only: queue a one-shot signal that the host swapped with / pushed the
// client this turn (host-initiated, performed locally on the host).  The next
// state broadcast carries the flag; the client renders the observer message
// ("<host> swaps places with you.") locally from the proxy's real name, so no
// rendered text crosses the wire.
void mark_partner_swap_pending();
void mark_partner_push_pending();

// Current partner-separation tier (0 = close, 1 = mild warn, 2 = urgent
// warn / leeway, 3 = pause).  Read by do_turn to auto-pause the calendar
// at tier 3.
int get_separation_tier();

// Returns the partner NPC (proxy of the OTHER player) from this side's POV,
// or nullptr if not connected. On the host that's the client's proxy; on
// the client that's the host's proxy. Used by the tile renderer to draw a
// direction indicator when the partner is off-screen.
::npc *get_partner_npc();

// Co-op limit on teleports: there is one reality bubble, so a teleport that
// leaves the pair more than MP_SEPARATION_LIMIT apart splits the session (the
// client keeps playing at the destination while its host-side body stays put).
// True, after logging and telling the player, when `who` (the local player,
// or on the host the client's proxy) would land that far from their partner.
// Called beside SP's DIMENSIONAL_ANCHOR refusal in teleport::teleport_to_point
// and after the destination pick in teleporter_list::translocate.  Short hops
// near the partner pass.  False outside a live co-op session.
bool mp_teleport_refused( const Creature &who, const tripoint_abs_ms &dest );

// Called by game::cleanup_dead just before dead monsters leave the creature
// tracker.  Host: records how each synced monster died (with or without
// drops), so removed_monsters can tell the client a kill from a banishment
// from a monster that merely left the bubble.  Client: captures the kill
// report for any synced monster the client killed locally, so it still
// reaches the host on the next action even though the monster itself is gone
// by then.  No-op outside a co-op session.
void mp_pre_remove_dead();

// Client: true when game::revive_corpse() must not revive anything locally.
// Corpse revival is the host's world event: the host revives the real corpse and
// the risen monster arrives through monster sync, its corpse's removal through
// tile sync.  Run locally it raised the client's own copies — measured
// 2026-10-14: after an 8.6-hour shared wait, "A nearby corpse rises" x33 on the
// client while the host (idle, sending no packets for 23 s) raised ~3, and the
// next sync culled 32 mon_zombie(local).  False outside client mode.
bool mp_client_skips_corpse_revival();

// Client: general guard for the red/red deadlock class.  Called from do_turn's
// locked branch, just before the blocking handle_action(), i.e. when the client
// sits at its top-level prompt with moves <= 0 and no activity.  If the newest
// grant was never answered (moves were spent by something other than an action —
// measured 2026-10-14: a passed pistol wielded on arrival, 89 -> -39), the host is
// waiting on an answer this client will never send; send the idle wait.  No-op
// when an ack is pending, the grant was answered, or not in client mode.
void mp_client_locked_grant_guard();

// Client: a spell's effect on a synced monster is being sent to the host as an
// op (mp_on_monster_spell_op).  Re-baseline the hit report so the same change
// isn't ALSO reported as damage: a polymorph's hp rescale, or a banished
// monster counted as a full-HP kill.  `killed` drops the baseline and arms the
// pending-kill guard so the host's in-flight "still alive" broadcasts don't
// re-spawn it before the op lands.
void mp_client_monster_op_sent( const monster &mon, bool killed );

// Host: send this monster's full record on the next broadcast even if it looks
// unchanged.  After a client op the host's monster may NOT have changed (an
// immune monster refused the effect), and the client's copy, which already
// applied the op locally, would otherwise keep the change until the next
// keyframe.
void mp_server_mon_force_resend( uint32_t nid );

// Client: a B3a op just sent spell effect `eff` for monster `nid`.  Counts it as
// already reported, so the local-effect capture (B5/B10 step 2) doesn't send
// the same effect a second time.
void mp_client_note_op_effect( uint32_t nid, const efftype_id &eff );

// The NPC counterparts (2026-10-22): resend host NPC `id`'s record (an npc_effect op
// it refused), and count an npc_effect op as reported for copy `host_id`.
void mp_server_npc_force_resend( int id );
void mp_client_note_npc_op_effect( int host_id, const efftype_id &eff );

// Client: true when monster::die should NOT run this monster's death spell
// (`eoc` false) or death EOC (`eoc` true) in the client's world, because the
// host runs the same death and owns what it creates.  A death spell that
// spawns, revives, upgrades or splits monsters, or fires a world event, would
// otherwise do it twice: once host-side (synced back as real monsters) and
// once here (client-local copies the cull then removes, or worse, a revive or
// upgrade the host never did).  Spells that only act on creatures and fields
// in the area (bile, gas, acid pools, explosions) still run, because the
// client's own body is client-authoritative and that local cast is today the
// only way such an effect reaches the client avatar.  Death EOCs never run
// client-side.  False outside client mode.  Body in mp_magic.cpp.
bool mp_skip_monster_death_effect( const monster &mon, bool eoc );

// Host: true while wait_for_client_action() is blocking — i.e. the host has
// no moves and is waiting for the client to ack the current turn.  Used to
// gate which keys are handled during the wait (zoom etc.).
bool is_host_waiting_for_client();

// Host: true once the client has acked the current host turn.  Cleared by
// grant_client_turn().  Used by get_player_input()'s TIMEOUT escape so the
// host's blocking handle_action call unwinds the moment the partner acks,
// instead of sitting idle until the next host keypress.
bool client_acted_this_turn();

// True when the partner is in an interactive activity (ACT_AIM/FIRSTAID/
// AUTOATTACK/AUTODRIVE) — i.e. running a local UI that won't send a wait until
// it resolves.  Used by the host wait so it neither enters nor stays in the
// blocking input poll while the partner aims (mirror of the client staying
// responsive while the host aims).
bool partner_in_interactive_activity();

// Drain the server recv queue and apply each state message to the local avatar.
// Called once per game turn from do_turn() when in client mode.
void client_process_incoming();

// Held around the network drains target_ui's input loop runs (ranged.cpp): a
// creature those drains remove stays allocated until the next drain outside the
// guard, since target_ui keeps raw pointers to its target and target list.
struct mp_aim_drain_guard {
    mp_aim_drain_guard();
    ~mp_aim_drain_guard();
    mp_aim_drain_guard( const mp_aim_drain_guard & ) = delete;
    mp_aim_drain_guard &operator=( const mp_aim_drain_guard & ) = delete;
};

// game::cleanup_dead for MP code; skipped inside an mp_aim_drain_guard, where the
// dead wait for SP's own cleanup_dead at the next turn boundary.
void mp_cleanup_dead();

// Run blocking UI that was deferred out of the network-recv path (e.g. the smash
// "Keep smashing?" prompt).  Call from do_turn() right after
// client_process_incoming(), where a top-level UI context is valid.
void client_resolve_pending_ui();

// do_turn() callout for a SLEEPING client.  SP skips the whole input block for a
// sleeper, so between host grants the client spun on a frozen clock with the window
// dead.  Keeps the window alive and waits for the next packet instead.
void mp_client_asleep_wait();

// sounds.cpp callout: record a sound made in the host's world so the client can
// hear it through its own SP sound processing.  Host-only; a no-op elsewhere.
void mp_note_sound( const tripoint_bub_ms &p, int vol, int category,
                    const std::string &description, bool ambient,
                    const std::string &id, const std::string &variant, bool footstep );

// Block until the server has sent the initial position and the avatar has been
// teleported to the host area.  Call once after the game world is loaded but
// before the first do_turn(), so the player never sees their scenario start tile.
// Times out after ~5 seconds if no position arrives.
void client_wait_for_initial_position();

// Cached at main() startup from the binary's on-disk mtime, e.g.
// "May 25 19:26:00". Used to keep the build identifier in the window
// title across mp_update_window_title() calls (mode changes) without
// re-stat'ing argv[0] every time.
extern std::string g_mp_build_stamp;

// Host-only: tick any player_activity the proxy NPC holds (e.g. a
// move_items_activity_actor assigned by the post-step hauling hook).
// do_turn.cpp's main NPC loop continues past remote-player NPCs so they
// don't run AI; this gives their assigned activities the do_turn()
// they'd get on the avatar's path.
// (class npc is already forward-declared at global scope above.)
void mp_tick_proxy_activity( ::npc &guy );

// Co-op first aid: called each turn from firstaid_activity_actor::do_turn. If the
// patient is the co-op PARTNER proxy and it has walked out of melee reach (or is
// gone), cancel the activity with a message. No-op in SP, for self-heals, and for
// real companion NPCs (SP has no per-turn range check — its do_turn is empty —
// because NPC patients hold still; a real player can walk off). 2026-07-19.
void mp_firstaid_cancel_if_partner_out_of_range( ::player_activity &act, ::Character &who,
        character_id patient );

// Client-only: invoke from the wrapper around the SP grab() handler in
// handle_action.cpp's ACTION_GRAB case.  Snapshot the avatar's grab state
// before running SP grab(), then call this with the pre-snapshot; we forward
// the delta to the host so its proxy NPC mirrors the grab.  No-op for the SP
// case (cancelled prompt → state unchanged) and outside client mode.
void mp_client_dispatch_grab_if_changed( object_type pre_type,
        const tripoint_rel_ms &pre_point );

// Client-only: parallel to the grab dispatcher.  Invoke from the wrappers
// around ACTION_HAUL and ACTION_HAUL_TOGGLE after running the SP handler;
// forwards a toggle_haul action to the host when is_hauling() actually flipped.
void mp_client_dispatch_hauling_if_changed( bool pre_hauling );

// DIAGNOSTIC (2026-08-20, "can't craft in a moving car" report).
// craft_activity_actor::check_if_craft_okay() bails on two quite different
// conditions — the craft item_location resolving to nullptr, and the craft
// simply being more than one tile away — but both emit the *same* player-facing
// "You no longer have the in progress craft in your possession" text, so the
// player log cannot tell them apart. In the reported session six aborts landed
// four-while-the-truck-was-moving and two while parked, which is the shape of
// two separate bugs wearing one message. Call this from the failure branch to
// record which one fired and how far apart the two ended up.
void mp_log_craft_possession_lost( bool item_missing, const tripoint_abs_ms &craft_pos,
                                   const tripoint_abs_ms &crafter_pos );

// DIAGNOSTIC 2026-08-26 — see the call site in crafting.cpp for the full report
// this exists to settle: a shared vehicle-cargo craft's "insufficient charges"
// message appeared identically on both host and client, first-person, with no
// relay-log line on either side. Logs who this side's simulation believes is
// advancing the craft, and with what charge count, so two logs from the same
// repro can be compared directly. No-op outside MP.
// `from` is the usage_from branch that fired ("player", "map" or "both").  The
// 2026-08-26 version instrumented only the player branch, which is why the
// 2026-08-27 hotplate repro produced 75 player-visible messages and zero log
// lines: a tool sitting in vehicle cargo is MAP inventory, so it takes a branch
// that had no diagnostic on it at all.
void mp_log_craft_tool_shortfall( const Character &crafter, const item &craft,
                                  const itype_id &tool_type, int count_needed,
                                  const char *from );

// DIAGNOSTIC 2026-08-28 — the three callouts above are in the WRONG function.
// The 2026-08-28 repro produced 12 host / 140 client "insufficient hotplate
// charges" messages and ZERO CRAFT-TOOL-SHORTFALL lines, so nothing the
// 2026-08-27 pass instrumented is what fires. The message the players actually
// see comes from consume_step_tool_targets()'s shortfall lambda on the
// step-bucket path, reached through the PASSIVE (unattended) craft tick — which
// is why a hotplate touched hours and several game-loads earlier still
// complains: step_tool_allocs is serialized onto the craft item itself
// (item.cpp set_step_tool_allocs), so the tool choice outlives the session.
//
// Both sides printed the first-person "You have ..." variant and never
// "<npcname> has ...", so each side's resolve_consume_crafter() resolved to its
// OWN avatar for what looks like one shared craft. resolve_crafter() matches on
// get_avatar().getID() == crafter_id, and character ids are per-world
// sequential while the client runs its own world — so the two avatars can hold
// the SAME id and each side answers "that's me." Every logger below prints both
// avatar_id and crafter_id so a single repro settles that outright.
//
// which: 0 = usage_from::player, 1 = map, 2 = both.  have_player / have_map are
// passed in because the caller has already built the map inventory on this
// path; the 2026-08-27 logger reported only carried charges, which always read
// 0 on a map-sourced tool and said nothing.
void mp_log_step_tool_shortfall( Character &who, const item &craft,
                                 const itype_id &tool_type, int needed, int which,
                                 int have_player, int have_map, bool pin_to_map,
                                 const tripoint_bub_ms &origin, int radius,
                                 const char *site );

// The "You no longer have the %s" sibling: a selected non-charged tool that must
// merely be PRESENT went missing.  Fires from consume_step_tool_targets()'s
// presence sweep and from verify_step_tools(); `site` says which.
void mp_log_step_tool_missing( Character &who, const item &craft,
                               const itype_id &tool_type, bool pin_to_map,
                               const tripoint_bub_ms &origin, int radius,
                               const char *site );

// Who this side believes is paying for a passive craft, and where it is sourcing
// from.  One callout inside craft_consume_passive_step_tools() covers all three
// craft_actualize_* entry points that funnel into it.  Logs unconditionally, not
// just on failure: the question is whether BOTH sides claim the same craft, and
// the runs where nothing is short are the control.
void mp_log_step_source( const item &craft, const item_location &loc,
                         const Character *consumer, const Character *present_char,
                         const tripoint_bub_ms &origin, int radius, bool pin_to_map );

// Client-only: "direct your character" menu, bound to ACTION_LOOT while in
// client mode (the plain SP loot() the host uses would run against the
// client's own non-authoritative local zone_manager/map and do nothing
// real). Lets the client tell their own proxy NPC to work a zone activity
// using zones the host has already drawn — phase 0 of the loot-zones-in-coop
// design; the host stays the only zone editor for now. Never assigns any
// activity locally.
void mp_client_request_zone_activity();

// Enrich a client action JSON with the current client_light and client_bleed fields.
// Call before any direct client_send() to ensure the server always receives light/bleed state.
std::string client_enrich_action( const std::string &json );

// Client only: call immediately after client_send() to suppress stale moves>0
// state packets until the server sends moves=0 (its action acknowledgement).
// Prevents TCP-buffered pre-ack grants from re-unlocking the client.
void client_mark_action_sent();

// Client only: returns true if we have sent an action and are waiting for the
// server's acknowledgement (moves<=0 packet).  Used by do_turn() to block the
// game loop and by mp_dispatch to avoid double-sending while ack is pending.
bool is_client_waiting_for_ack();

// Client: the wait key.  Runs SP pause() on the client's own character and returns
// the packet to dispatch.
std::string mp_client_pause_json();

// Host: called just before a grab escape spills `pocket` onto the ground.  When `who`
// is the partner's proxy, tells the client to drop its own copies of the contents.
void mp_pre_pocket_spill( const Character &who, const item_pocket &pocket );

// Save the last smash action JSON so it can be re-queued for "keep smashing".
void client_set_autosmash_json( const std::string &json );

// Client: true when the smash target holds a revivable corpse, so the caller should
// pulp it locally through SP's smash() instead of dispatching a smash to the host.
bool client_pulps_locally( const tripoint_bub_ms &p );

// Client only: after any action that consumed avatar moves, send a "wait" to
// the server so the grant/ack cycle advances.  If pre_moves is provided, only
// fires when the avatar has fewer moves now than it did before the action
// (i.e. moves were actually spent).  Pass INT_MAX to fire unconditionally.
// Also resyncs worn items and clears local moves to 0.
void mp_client_post_action( int pre_moves = INT_MAX );

// Ensure the MP debug HUD overlay is active. Safe to call every turn.
void ensure_mp_hud();

// True when running as a dedicated headless server (--server flag).
// Suppresses avatar input and display-related paths in the game loop.
bool is_server_mode();
void set_server_mode( bool enabled );

// True in any multiplayer role: host (--host) or dedicated server (--server).
bool is_mp_mode();

// True when running as an in-process host (--host flag, listen server in background thread).
bool is_host_mode();
void set_host_mode( bool enabled );

// True when this instance is hosting (listen server running), regardless of
// whether it is also a headless dedicated server.
bool is_hosting();

// Called from the main loop when a world is unloaded (quit-to-menu). Resets
// per-world MP state — currently the stale-NPC sweep guard — so re-entering any
// world in the same process re-runs the orphan-proxy cleanup instead of
// skipping it (the one-shot guard otherwise leaves phantom proxies from a prior
// load-in; reproduced 2026-06-03).
void mp_on_world_exit();

// Host: the world's overmap seed (g->get_seed()), captured on the game thread.
// Sent to the client in the join 'welcome' so it can match the host's terrain.
unsigned int mp_host_world_seed();
void mp_set_host_world_name( const std::string &name );
std::string mp_get_host_world_name();
// Host: capture the host avatar OMT each turn for the join 'welcome'.
void mp_capture_host_omt( const tripoint_abs_omt &p );
bool mp_host_omt_valid();
tripoint_abs_omt mp_host_omt();
// Welcome JSON field ",\"host_omt\":[x,y,z]" (or "" if not captured). Net-thread safe.
std::string mp_host_omt_welcome_field();
// Welcome JSON field ",\"mods\":[...]" — the host's active mod list, ordered (or
// "" if not captured). The client rebuilds its co-op world with this exact set so
// recipes/professions/terrain match. Net-thread safe.
std::string mp_host_active_mods_field();
// True once a host turn has captured the welcome snapshot (world name, mods,
// position) -- false while the host is still loading its world. Net-thread safe.
bool mp_host_welcome_ready();
// Client: the host's OMT from the welcome — start_game spawns here in client mode
// instead of the character's scenario start_location (invalid if not a client join).
tripoint_abs_omt mp_client_spawn_omt();
// Client: stash + pre-parse the join 'welcome' at connect time (seed/omt/names),
// then adopt the seed at start_game time (after its rng_bits() reset) so worldgen
// matches the host. Without this the welcome is only processed on the first
// do_turn — after start_game already built the overmap with a random seed and
// spawned at the character's own scenario start (ocean-spawn / "different
// overmap" co-op join regression, 2026-06-21).
void mp_store_pending_welcome( const std::string &msg );
void mp_client_prepare_spawn();
// Client: world name received from the host's 'welcome' message.  Empty until
// after mp_menu_join_session() returns successfully.
std::string mp_client_host_world_name();
void mp_set_client_host_world_name( const std::string &name );
// Host's character name, plumbed to the client's join dialog ("whose game").
void mp_set_host_player_name( const std::string &name );
std::string mp_get_host_player_name();
std::string mp_client_host_player_name();
void mp_set_client_host_player_name( const std::string &name );

// True when hosting and the host avatar has an active wait activity (ACT_WAIT,
// ACT_WAIT_STAMINA, etc.).  Used by do_turn to skip monmove() so monsters
// freeze while the host fast-forwards, giving the client time to act freely.
bool host_is_in_wait_activity();

// True when do_turn() should run `calendar::turn += 1_turns;` this iteration.
// In SP and host mode, always true.  In client mode, true only when moves > 0
// (i.e. the host just granted a turn) — otherwise the calendar races forward
// at ~10 turns/sec while the client sits in its locked input poll.  Named
// callout so the SP file in do_turn.cpp holds a single boolean check instead
// of an inline MP block — keeps merge-conflict surface minimal.
bool should_advance_calendar();

// True when the given activity id (e.g. "ACT_CRAFT", "ACT_READ") is one where
// the avatar is committed to ticking turns without per-turn user input — i.e.
// safe to fast-forward through.  Excludes interactive activities (firstaid
// where the player picks a target each tick, aim, etc.).
bool is_passive_activity( const std::string &activity_id_str );

// True when both the local avatar and the partner are in passive activities
// (per is_passive_activity).  Used to drop strict lockstep when both sides are
// idle in a long task (both crafting, both reading, host crafting + client
// helping, etc.) so wall-clock progress matches SP fast-forward speed.
// Re-evaluated every turn — naturally exits when SP's activity cancellation
// fires on either side (hostile in sight, low HP, player input, etc.).
bool should_fast_forward();
// Why should_fast_forward() is returning false, "" when it is true. Names the side
// and the activity — a complete explanation, since the gate is a pure AND of two
// independent per-side predicates with no pairwise term.
std::string mp_ff_decline_reason();

// MP DIAGNOSTIC 2026-08-14 — per-turn phase timing for game::do_turn().
//
// Two ~120ms gaps per turn were measured in a two-player craft (one between
// grant_client_turn and HOST-INPUT-GATE, one between the tile broadcast and
// DO-TURN-EXIT) with no log markers between them to attribute the cost. These
// bracket the turn so the next run reports where the time actually goes instead
// of us inferring it.
//
// mp_turn_phase_begin() resets at the top of the turn (so an early return can't
// leave stale marks), mp_turn_phase() records a named checkpoint, and
// mp_turn_phase_flush() emits ONE line of deltas — but only when the turn
// exceeded threshold_ms, so fast turns don't flood the log. All no-op outside
// an MP session.
void mp_turn_phase_begin();
void mp_turn_phase( const char *name );
void mp_turn_phase_flush( int threshold_ms );

// Redraw gate for game::handle_progress_ui()'s long-action progress popup.
//
// Returns TRUE when this is an MP session (host or client), meaning the caller's
// SP calendar-based gate must NOT be used — and sets `due` to whether a redraw is
// owed right now under a wall-clock cap.  Returns FALSE in SP, leaving `due`
// false, so SP keeps its existing calendar gate untouched.
//
// The point is to decouple redraw rate from simulation rate.  The calendar gate
// ties the two together; at 1_turns that forced a full frame every game turn and
// the frame cost then paced the simulation.  See mp_gamestate.cpp for the
// measurements.
bool mp_progress_redraw_gate( bool first_redraw, bool &due );

// MP DIAGNOSTIC 2026-08-14 — instrumentation for "MP crafting is ~10x slower than
// SP" (ROADMAP).  game::handle_progress_ui() times its redraw path and hands the
// numbers here; keeping the emission (throttle, formatting, running averages) in
// this file leaves do_turn.cpp carrying only thin named callouts — merge rule 4.
// No-ops outside an MP session.
void mp_log_progress_ui( bool wait_redraw, bool gate_fired, int rate_turns,
                         double ms_redraw_gated, double ms_redraw_popup,
                         double ms_refresh, double ms_total );

// do_turn.cpp callouts: the host's per-turn input gate and the client's locked-loop
// handle_action() pair, each logged only when its state changes.
void mp_log_host_input_gate( const Character &u, bool enter_loop );
void mp_log_locked_ha( const Character &u, bool entering );

// Called at the last statement of game::do_turn() while a long action runs.
// Logs once per 100 turns with the turn rate (was a bare per-turn marker).
// No-ops outside an MP session.
void mp_log_do_turn_exit();

// Client only: called when our own avatar finishes a spell, with how far that
// spell could have reached (range + aoe).  The next client tile-change scan
// widens to cover it, so ground the spell changed outside the default 10-tile
// box still reaches the host.  See mp_take_spell_tile_reach().
void mp_note_spell_tile_reach( int reach );

// Client only: returns true when the client host-NPC proxy occupies the given
// absolute map position.  Used by handle_action to block walk-through-host.
bool is_client_host_at( const tripoint_abs_ms &abs );

// Client only: the host is authoritative for the client avatar's z-position.
// All vertical movement (ramps, ledge falls) arrives via host teleport, so the
// client avatar must never run its own gravity_check / try_fall against the
// local shadow map — which lags map_sync and frequently still shows t_open_air
// on the destination z when the teleport lands, producing a spurious "You fall
// down 1 story!" and impact damage on a perfectly valid ramp crossing.  SP's
// walk_move(via_ramp) never falls; this restores that behavior for the client.
// Returns true when the caller should skip the fall.
bool client_suppress_self_gravity( const Character &who );

// Server only: broadcast a host_died packet to connected clients so they can
// show a "waiting for respawn" message instead of a raw disconnect spam.
// Call this before the death screen takes over.
void notify_client_host_died();

// v1 graceful session-end handshake.  Call from the SP save+quit path when an
// MP session is active — broadcasts a session_ending packet to the partner so
// they see a graceful "your partner is leaving — game saved" message and
// (host only) trigger an auto-save, instead of a raw TCP disconnect.  No-op
// outside MP modes.  Includes a brief sleep so the TCP write completes
// before the caller's socket teardown.
void mp_notify_session_ending();

// Co-op save handshake.  Call immediately after the SP quicksave() runs: the
// host confirms the authoritative save; the client also asks the host to save
// the shared world (save_request -> save_done) so the two stores stay in step.
// No-op outside MP modes.
void mp_after_quicksave();

// Silent, host-only: persists world-tied co-op state (currently the kill tally)
// on every real save-to-disk. Called from game::save() itself (game_io.cpp) so
// it fires regardless of which UI path triggered the save. No-op on the client
// and outside MP modes — see "Co-op save model" in ROADMAP.md (host = single
// source of truth; the client never persists this locally).
void mp_after_world_save();

// Call when the host picks "New character" (even into an existing/reused
// world) so the co-op kill tally starts at 0 for this playthrough instead of
// inheriting a stale mp_kill_tally.json left by a previous playthrough in the
// same world. Does NOT fire on "Load saved world" — that path is meant to
// resume the persisted tally.
void mp_kill_tally_mark_new_character();

// Templates wire-sync on join: enumerate the local ~/Library/.../templates/
// dir, send the list to the partner, then exchange any templates the other
// side is missing.  Symmetric — both host and client send their list on
// connect; both receive, diff, request, respond.  Result: both players see
// the union of their template libraries the next time they open Custom
// Character → Load Template.  Local templates with the same name as a
// received one always win (no overwrite).
void mp_templates_sync_on_join();

// Main-menu integration: arms host mode (server thread is spawned later, on
// the first do_turn after world load — see mp_start_pending_host_thread).
// Silent on success (caller drives the next UI step); pops only on error.
// Returns true if host mode is armed (including the no-op "already armed").
bool mp_menu_start_host_session();

// Effective host listen port.  Precedence: CDDA_MP_PORT env (Option A) →
// menu/persisted field (Option B) → 8080 floor.  Single source for the
// run_server() bind, the arm-log, and the co-op status text so they can't drift.
uint16_t mp_host_port();

// Main-menu integration: prompts for a host address (with optional :port),
// probes, connects, sets client mode.  Silent on success; pops an error
// and returns false on cancel or connection failure.
bool mp_menu_join_session();
// The join flow returned to the main menu without entering a world: close the
// connection and leave client mode, so nothing else started from the menu (Play
// Now, New Game, Load) joins the host.  No-op when not in client mode.
void mp_abandon_client_join();

// Main-menu integration: disarm a previously armed (but not-yet-started)
// host session.  No-op if host mode isn't armed.
void mp_menu_cancel_host();

// Refresh the SDL window title to reflect the current MP role (SP/HOST/CLIENT).
// main.cpp sets it once at startup from CLI flags; menu-armed mode changes
// need to call this so the title updates after Host/Join is picked from the UI.
void mp_update_window_title();

// Co-op block appended to the debug "Generate game report" output (debug.cpp).
std::string mp_game_report_section();

// Client-only: ensure a minimal scratch world exists so the client's
// character-creation flow doesn't force the user into worldgen when they
// have no local worlds.  The client will be teleported to the host's world
// after spawn — the local world is just scaffolding for the avatar object.
// Returns the scratch WORLD* (creates it on first call), or nullptr on
// failure.  Idempotent: subsequent calls reuse the existing scratch world.
::WORLD *mp_ensure_client_scratch_world();

// Per-world MP marker (save/<world>/mp_world.json).  Written once per session
// when the world is loaded under host or client mode.  Solo sessions never
// touch it — so its presence (or absence) tells the picker which worlds have
// co-op history.  The implicit fallback (mp_world_has_history) also accepts
// older worlds that pre-date the marker by checking for mp_player_*.json or
// mp_npc_cleanup.json files.
struct mp_world_marker {
    std::string first_seen_iso;
    std::string last_seen_iso;
    std::string last_role;          // "host" or "client"
};
mp_world_marker mp_world_marker_load( const std::string &worldname );
bool mp_world_has_history( const std::string &worldname );
// One-line plain-text badge for picker display, e.g. "  (co-op, host)".
// Empty when the world has no co-op history.  Caller chooses the color.
std::string mp_world_marker_badge( const std::string &worldname );

// MP 2026-08-30 — MOD-COMPATIBILITY GATE (client-side, join flow).
//
// A character whose world carries mods the HOST does not have cannot work in the
// host's world: the host must instantiate every item by itype_id and has no
// template for them.  Measured 2026-08-30 — a Magiclysm character joined a
// vanilla host, its `rune_animist` crashed the host outright, and after the crash
// guard landed the same character simply had no tradeable inventory.  There is no
// repair for this; the item cannot exist host-side.  So gate it at selection.
//
// True when `worldname`'s mod set MATCHES the host's, in both directions (a world
// lacking a host mod fails too, see 2026-10-12 in the .cpp).  `missing_out`
// receives the reason for the UI label: "needs: <mods the host isn't running>"
// and/or "missing: <host mods the world doesn't have>".
// Returns true (permissive) when the host advertised no mod list at all — an
// older host, where blocking would be a guess.
bool mp_world_mods_ok( const std::string &worldname, std::string &missing_out );

// Host-side: true when the partner proxy's inventory is known to be INCOMPLETE
// because worn_sync carried item ids this world cannot resolve and they had to be
// dropped.  Anything that reads the proxy's inventory as if it were the truth —
// trade above all — must refuse rather than silently present a partial one.
bool mp_partner_items_incomplete();

// ---------------------------------------------------------------------------
// PEER MODAL INTERLOCK (2026-08-30)
//
// Fast-forward is the only regime in which one side can bank turns and keep
// going while the other is stopped, and a blocking modal is how a side stops
// without saying so.  Measured on the host log for 5cbef82ccb: the client sat on
// a proficiency dialog while the host's lead climbed 189 -> 349 -> 509 -> 717
// turns, MP_FF_HOLD_MAX_MS firing every 2s and bursting 160 turns each time.
//
// The FF lead window cannot fix that on its own.  A client inside a modal and a
// client whose lead accounting is broken look identical from the far side --
// both simply stop reporting -- so any finite valve resumes bursting with the
// dialog still open, and an infinite one reintroduces the deadlock the valve
// exists to prevent.  The missing information is the modal itself, so send it.
//
// Symmetric on purpose: b97599beee measured BOTH halves of this, the host's own
// "Keep practicing?" modal letting the client train on for seven more seconds.
//
// Scope-guard one of these over a blocking modal loop.  It tells the far side on
// entry and releases on exit, including on exception.  Nesting is counted, so
// only the outermost pair reaches the wire, and a guard constructed outside an
// MP session is inert.
class peer_modal_hold
{
    public:
        peer_modal_hold();
        ~peer_modal_hold();
        peer_modal_hold( const peer_modal_hold & ) = delete;
        peer_modal_hold &operator=( const peer_modal_hold & ) = delete;
    private:
        bool counted = false;
};

// True while the far side has told us it is sitting in a blocking modal.  Both
// should_fast_forward() and mp_in_burst_mode() return false while it is set,
// which drops the pair back into ordinary lockstep -- proven code whose lead is
// 0 by construction, which is exactly the property that makes every non-FF
// dialog stop both players correctly -- rather than adding a second timing rule.
bool mp_peer_modal_held();
// Host-time co-op validation for a world the host is about to host.  A world
// made via the standalone World > Create World path never went through the
// co-op create-screen's mod/NPC restrictions, so re-check it here.  Fills
// block_reasons (incompatible mods — must not host) and warn_reasons (warn
// mods + random NPCs enabled — may break).  Returns true if there is at least
// one BLOCK reason.  Client/join callers should NOT call this — the host owns
// the shared world and has already validated it.
bool mp_world_coop_block( const std::string &worldname,
                          std::vector<std::string> &block_reasons,
                          std::vector<std::string> &warn_reasons );
// SP Load -> picked a co-op world.  If the world has MP history, pops a
// chooser (Solo / Arm Host / Cancel) and arms host mode when chosen.
// Returns true if the caller should continue loading the world, false to
// cancel.  No-op (returns true) when the world has no history.
bool mp_load_promote_prompt( const std::string &worldname );
// Called from process_mp_events on first turn of each session per world.
void mp_world_marker_update();

// Recent-hosts history persisted under config/mp_recent_hosts.json so the
// Join screen can offer one-tap reconnect to known partners.
struct mp_recent_host {
    std::string host;
    uint16_t port;
    std::string label;          // optional user-typed identifier
};
std::vector<mp_recent_host> mp_recent_hosts_load();
void mp_recent_hosts_save( const std::vector<mp_recent_host> &hosts );
// Insert/promote an entry to the front; dedup on host+port; cap at 8.
// If label is empty, preserves any existing label for the same address.
void mp_recent_hosts_remember( const std::string &host, uint16_t port,
                               const std::string &label );

// Banner text shown above the main menu when an MP session has been started
// from the menu (or via --host / --client flags).  Empty when neither host
// nor client mode is active — caller falls back to its default footer copy.
std::string mp_menu_coop_status_text();

// Server only: grant the remote player one turn's worth of moves and broadcast
// the updated state so the client knows it can act.  Call once per game turn,
// at the top of do_turn(), before the host enters its input loop.
void grant_client_turn();

// Server only: block until the remote player has submitted at least one action
// this turn, then return.  Times out after 30 s so a slow/disconnected client
// never freezes the host permanently.  Call just before monmove().
void wait_for_client_action();

// Server only: record the duration of the last monster/NPC AI turn (in ms) for
// display on the debug HUD.  Call from do_turn() immediately after monmove().
void set_last_monmove_ms( int ms );

// Host only: record the host's most recent input action (e.g. "move_n", "wait")
// so the Co-op HUD's "Queued" row reflects the host's last key, not the client's.
void set_last_host_action_label( const std::string &label );

// Server only: capture avatar-generated messages since pre_msg and queue them
// for the client with "You" → host character name substitution.
// Call from do_turn() after each handle_action() when a remote player is connected.
// pre_msg is a Messages::appended_total() snapshot (monotonic), not size().
void host_capture_avatar_msgs( unsigned long long pre_msg );
// Capture ALL messages from vehmove() and queue them for the remote client as
// their own messages (vehicle collision/status messages the driver should see).
void host_capture_vehmove_msgs( unsigned long long pre_msg );

// Per-tile vehicle position broadcast, called from map::vehmove after each
// successful vehproceed step.  Sends a slim "vehicle_step" packet with just
// pos/face/turn_dir/vel for in-bubble vehicles so the client renders each
// intermediate tile instead of teleporting to the final position.  No-op
// when not hosting.
void host_broadcast_vehicle_step();

// Server only: broadcast the full remote_player_state after a successful host
// action (handle_action returned acted=true).  Mirrors srv_emit_ack's
// post-mutation broadcast for client actions: each host action that mutates
// world state must push the new state to the client immediately, otherwise
// the client only sees host position/world updates at grant boundaries and
// can miss intermediate states when the host takes multiple actions per
// grant cycle.  No-op when not hosting or no remote player connected.
void host_broadcast_post_action();

// TEMP diag (GH #19, "client always slower than host"): called from do_turn
// after the host's handle_action() moved the avatar.  Logs HOST-MOVE-STEP, plus
// HOST-MOVE-COST / HOST-MOVE-COST-EFFECTS for a plain one-tile walk in the same
// shape as the client's CLI-MOVE-COST and the proxy's SRV-MOVE-COST lines, and
// counts the step into the MOVE-PACE tally.  No-op when not hosting.
void mp_note_host_step( const tripoint_abs_ms &pre_pos, int pre_moves );

// npc::move_to (npcmove.cpp): true when `critter` is the co-op client's proxy,
// so a host-world NPC treats it as SP NPCs treat the player — asks "let me
// pass" but never shoves it.  The proxy is an npc, so otherwise move_to pushes
// it like any fellow NPC (move_away_from), and the host moving the proxy
// teleports the client.  Logs NPC-PASS-CLIENT when it applies.
bool mp_npc_treats_as_player( const npc &mover, const Creature &critter );
// NPC phase 2 (A5): true for the host-side proxy of the remote client — npc::on_attacked
// counts it like the avatar so a ranged hit angers a neutral NPC, as when the host shoots it.
bool mp_is_client_proxy( const Creature &c );
// NPC phase 2 (A6): top of npc::die — true = a client-side copy of a host NPC, death
// suppressed and reported to the host instead.
bool mp_client_npc_copy_dies( npc &n, Creature *killer );

// melee.cpp: true when `attacker` is the co-op client's proxy and itself sees
// `target`.  SP picks a hit's full text ("You chop …" vs "You hit something.")
// by whether the PLAYER sees the target; on the host the player is the host's
// character, so the client's own hits read "You hit something." whenever the
// host couldn't see the fight (measured 2026-10-19).  (Misses use plain
// is_remote_player: SP always tells the attacking player "You miss.".)  Logs
// MELEE-VIEW when it changes the outcome.
bool mp_remote_attacker_sees( const Character &attacker, const Creature &target );

// TEMP diag (GH #19): "speed=99 base=100 bonus=-1 [Pain:-7 Thirst:-3 …]", the
// same speed_bonus_effects the character sheet lists.  Appended to the
// HOST/SRV/CLI-MOVE-COST lines: the host's copy of the client was granting
// from speed 110 while the client's own sheet said 99 (2026-10-19).
std::string mp_speed_breakdown( const Character &c );

// Call every do_turn iteration regardless of whether the host acted.  Flushes
// a broadcast on a wall-clock cadence (MP_IDLE_BROADCAST_MS) so an idle host
// (zero input for an extended stretch) doesn't stall queued state — e.g. a
// client's veh_snapshot_req resend — behind host_broadcast_post_action()'s
// acted-only gate.  No-op when not hosting, no remote player, or called again
// before the cadence elapses.
void host_broadcast_idle_tick();

// Set by do_turn at turn start (before the activity loop runs) to the avatar's
// current activity id, or empty if idle.  client_enrich_action reads this so
// the value sent to the host is the activity that was active at the start of
// the turn, not whatever av.activity holds after the activity may have
// completed mid-turn.
void set_client_turn_activity( const std::string &activity_id_str );

// Read the cached activity id we last told the host about (via activity_start
// dispatch from assign_activity, or the per-turn pre_activity_id snapshot).
// Used to detect activities that started AND ended within a single input-loop
// iteration (typical case: vehicle interact menu assigns ACT_VEHICLE then the
// user cancels) — the natural iter_pre_act/pre_activity_id detectors miss this
// because both were NULL at their respective capture points.  Empty string
// means "we last told the host: no activity".
const std::string &get_client_turn_activity();

// Write a [cdda-mp] log line to stdout AND to ~/cdda-mp-server.log or
// ~/cdda-mp-client.log (depending on mode).  Use this for any event that
// should be readable after a session without stopping the process.  The live
// file rotates to <name>.log.1 at 8 MB.  Thread-safe.
void mp_log( const std::string &msg );

// RULE (2026-11-16): any diagnostic that can fire per turn, per packet or per
// redraw goes through one of these two, never bare mp_log, or the logs grow
// back to gigabytes (LOG AUDIT 2026-10-27).  Both pass everything through when
// CDDA_MP_LOG=verbose is set (our own same-machine debugging).
// Log `line` only when `state` differs from the last state seen under `key`.
void mp_log_on_change( const std::string &key, const std::string &state, const std::string &line );
// Log `line` at most once per `seconds` per `key`, with "(+N suppressed)".
void mp_log_every( const std::string &key, int seconds, const std::string &line );
// Both: log when `state` changes, otherwise at most once per `seconds`.
void mp_log_sampled( const std::string &key, const std::string &state, int seconds,
                     const std::string &line );
// True when CDDA_MP_LOG=verbose (read once).
bool mp_log_verbose();

// Co-op client: put one at the top of an SP function that can move the reality
// bubble (game::update_map, game::vertical_shift).  It records the host-owned
// monsters before the move; when it goes out of scope it removes the stale copies
// SP restored from off-bubble storage and asks the host for a full monster
// snapshot (mp_client_heal_monsters_after_shift).  Every way the bubble moves goes
// through those two functions: walking, riding, stairs, elevators, traps,
// teleports, being flung.  Only the outermost guard acts; on the host and in
// single player it does nothing.
class mp_bubble_shift_guard
{
    public:
        explicit mp_bubble_shift_guard( const char *via );
        ~mp_bubble_shift_guard();
        mp_bubble_shift_guard( const mp_bubble_shift_guard & ) = delete;
        mp_bubble_shift_guard &operator=( const mp_bubble_shift_guard & ) = delete;
    private:
        const char *via_;
        bool counted_ = false;
        bool outermost_ = false;
};

// DIAGNOSTIC (temporary, 2026-07-08, for issue #10 indoor-lighting divergence):
// dumps is_outside + light level for a window around the local avatar, tagged
// HOST/CLIENT, so a host-vs-client diff reveals whether the client's roof (z+1)
// is unsynced (client outside=1 where host outside=0) or it's a light-compute
// bug. Self-gated on session role; throttled + capped internally.
void mp_log_lighting_sample();

// DIAGNOSTIC (temporary, 2026-06-23, for #5 assist-distraction / client safe-mode):
// log the safe-mode / hostile decision so we can see whether the client actually
// reacts to an approaching hostile during fast-forward. Named callout (rule 4) so
// the SP site in game.cpp::mon_info_update carries only a one-line MP-guarded call.
// No-op outside MP. Throttled internally (emits only when newseen / nearest-hostile
// distance / safe_mode change) so it never floods the log during 200-turn/sec FF.
void mp_log_safemode_check( int newseen, int mostseen, int safe_mode );

// DIAGNOSTIC 2026-08-26 — interrupt PARITY between the two players.  SP evaluates
// activity distractions locally, against whatever that side can see, and cancels
// the activity independently on each machine.  Whether both sides reach the same
// verdict on the same game turn has never been measured, and the failure it hides
// is not subtle: one player's long cast breaks on an approaching zombie while the
// partner's runs on.  Body lives in mp_gamestate.cpp; do_turn.cpp is upstream-hot
// so the SP site carries a one-line call.  No-op outside MP.  Logs both the
// distraction verdict AND the hostile counts behind it, so "no distraction" can be
// told apart from "no hostiles", and keys every line to the game turn so the two
// logs line up directly.
void mp_log_distraction_check( const Character &who,
                               const std::map<distraction_type, std::string> &dists );

// Live hostiles within `radius` (chebyshev, same z) of an absolute tile, as this
// side's simulation sees them.  Presence, not visibility — both sides already hold
// the same synced monster list, so "is something hostile near my partner" is a
// local question needing no protocol.  Returns 0 outside MP.
int mp_count_hostiles_near( const tripoint_abs_ms &around, int radius );

// ---- Auto-travel in co-op (ROADMAP "★ SPEC 2026-10-28 — Auto-travel in co-op", P0) ----
//
// SP only ever pops an auto-move route step with moves in hand.  Co-op's locked
// branches broke that: the client calls handle_action() every do_turn while it
// waits for its grant (do_turn.cpp LOCKED-HA), and the host calls it from
// wait_for_client_action() after 100ms (mp_poll_input).  With a route set, that
// call pops the next tile, the step is dropped (client mp_dispatch DROP / host
// HOST-LOCKED-BLOCK), the next pop is two tiles off the real position, and SP's
// off-course check cancels the route ("Auto-move canceled").  MEASURED on the
// client: 215 of 221 pops in 5 player logs, no route past its first step.
//
// True when a route step must NOT be popped yet.  Client: no moves, or waiting
// for its ack — exactly when mp_dispatch would DROP.  Host: no moves (measured
// 2026-11-11: an idle client killed host travel after one step).
// `from_click` = game::try_get_left_click_action's second click, which pops step 1
// itself.  A held handle_action() call on the client also yields 10ms: with no
// activity and no input read, nothing else paces the locked do_turn loop, and a
// hot spin starves the network thread that delivers the grant (the same reason
// as do_turn.cpp's activity busy-loop sleep).  Logs transitions only.  No-op
// outside MP.
// Also true (P1, both sides) after it STOPS the route: the step about to be popped
// would leave the pair at or past the separation limit (68 tiles) and further
// apart than now — "Your partner is past the edge … Auto move canceled."  Without
// it, overmap travel by either player walks the client out of the host's bubble.
bool mp_hold_auto_move( Character &you, bool from_click = false );

// P1 — the per-step refusals SP runs in avatar_action::move, which the client's
// move intercept never calls.  Client only, called before a walking step is sent
// (after the vehicle-control branch; SP doesn't apply them to driving either), with
// SP's own predicates and strings, against the client's local map:
// - safe mode: g->check_safe_mode_allowed() (manual moves too — SP behaviour).
//   MEASURED 2026-11-11: client auto-walk kept SENDing with safe_mode=2 (STOP)
//   and 20+ zombies in view;
// - an auto-moving step into a hostile monster: "Monster in the way.  Auto move
//   canceled." instead of the host resolving it as an attack;
// - a step into a neutral monster with safe mode ON: "Not attacking the X -- safe
//   mode is on!";
// - an auto-moving step into any NPC, the partner included: "NPC in the way, Auto
//   move canceled." instead of opening the partner menu.
// A refused auto-move step aborts the route (SP's moved-or-abort net).  True =
// the step was refused; nothing is sent and no moves are spent.  Logs MOVE-REFUSED.
bool mp_client_move_refused( Character &you, const tripoint_bub_ms &dest );

// HA-AUTOMOVE: one line per route step popped in handle_action(), both sides:
// side, moves, ack, position vs the popped target, route left, and how many held
// calls preceded the pop.  No-op outside MP.
void mp_log_auto_move_pop( Character &you, action_id act );

// ---- Vehicle AI in co-op (ROADMAP auto-travel spec, P3a) ----
//
// Autodrive, autopilot follow/patrol and magical/animal follow run vehicle AI on
// the host's copy of a vehicle every turn: it fights a client driver, and its
// follow target is hard-coded to get_player_character().  Co-op refuses them;
// single-player keeps them (572ee1b61a had disabled all five sites for SP too).
// True while hosting or joined as a client.
bool mp_vehicle_ai_disabled();
// mp_vehicle_ai_disabled() plus "Autodrive is disabled in multiplayer." and
// cancelling who's activity.
bool mp_refuse_autodrive( Character &who );
// mp_vehicle_ai_disabled() plus "Autopilot is disabled in multiplayer."
bool mp_refuse_autopilot();

// DIAGNOSTIC (temporary, 2026-07-02, for the "host proxy vanished from client
// screen" bug): named callout (rule 4) from Creature::deal_damage (creature.cpp,
// an upstream-hot SP file) so the actual damage-dealing event on the client's
// host-overlay proxy is visible — who/what hit it and for how much — instead of
// only seeing the HP drop after the fact via the HOST-OVERLAY polling log.
// No-op unless target is client_host_npc_id; strip along with the other
// temporary host-proxy diagnostics once the root cause is confirmed + fixed.
void mp_diag_damage_dealt( Creature *source, Creature *target, int amount );

// Per-turn callouts invoked from do_turn.cpp (an SP file) so the MP per-turn
// catch-up/gating logic lives here, not inline in the SP loop (rule 4, minimize
// upstream merge conflicts). Non-client (SP/host) path = a single plain update.
// mp_do_turn_update_body: catches up the host-driven calendar's jumps (stamina
//   regen, suffers, cravings). mp_do_turn_process_turn: ticks effects/needs once
//   per elapsed game-turn (skip on locked spin, capped catch-up on jumps) and
//   discards process_turn's move regen (client moves come from server grants).
void mp_do_turn_update_body( Character &u );
void mp_do_turn_process_turn( Character &u );

// Client only: re-send the client's current worn-item list, skin tone, hair,
// and wielded weapon to the server so the remote NPC proxy stays in sync.
// Call after any wear/take-off/wield action.
void client_resync_worn();

// Client only: if the avatar has an active wait-type activity (ACT_WAIT,
// ACT_WAIT_STAMINA, etc.), dispatch a "wait" action to the server so its
// timeline advances in sync with the client's local activity.  Call once per
// game turn after the avatar activity loop has run and consumed moves.
// Pass the activity ID that was running BEFORE the loop so the dispatch still
// fires when the activity consumed moves and then called finish() this same turn.
void client_dispatch_wait_for_activity( const activity_id &pre_id = activity_id(), bool force_idle = false );

// Client only: bracket do_turn's avatar activity loop.  If the loop moved the
// avatar (a teleport spell's finish()), the new position rides the client's
// next enriched packet as act_pos and the host applies it before that action,
// instead of snapping the client back (B6).
void mp_client_note_activity_loop_start();
void mp_client_note_activity_loop_end();
// The same position capture around do_turn's in-input-loop activity runner,
// where an activity cheaper than the turn's moves (a quick cast) finishes.
// No-ops off the client.
void mp_client_note_input_loop_activity_start();
void mp_client_note_input_loop_activity_end();

// Per-spell fast-forward (B8).  Every spell runs as ACT_SPELLCASTING, which is
// interactive because finish() can open the targeting UI or a menu.  Called
// where a cast starts (Character::cast_spell, and the item-cast path with
// from_item), it records whether THIS cast can: if not, the cast is classified
// as the pseudo id ACT_SPELLCASTING_FF, which is passive and fast-forwardable
// like crafting.  from_item casts never qualify (their level isn't known here).
void mp_note_spell_cast( const Character &caster, const spell &sp, bool target_given,
                         bool from_item = false );
// The id an activity is CLASSIFIED by (is_passive_activity and friends): the
// real id, except a fast-forward-safe cast becomes ACT_SPELLCASTING_FF.
// partner=false for the local avatar's activity, true for g_partner_activity.
std::string mp_activity_class( const std::string &id, bool partner );

// Client only: emit an explicit activity-lifecycle marker to the host.  These
// are signal-only — they don't consume client moves and the host doesn't
// dispatch a handler for them.  The host uses them to open / close the
// lockstep bypass so it can run free while the client ticks a passive
// activity (drop, read, craft, wait, etc.) and re-engages lockstep the
// instant the activity ends, without relying on a stale-timer heuristic.
void client_send_activity_start( const std::string &activity_id_str );
void client_send_activity_end( const std::string &activity_id_str );

// ---------------------------------------------------------------------------
// MP DIAG 2026-08-30 — HOSTACT probe.
//
// DIAGNOSING: "can a HOST activity begin and end between two state broadcasts,
// so the client never observes the transition?"
//
// Why the question exists: the two directions of the partner-activity sync use
// different mechanisms.  client->host is EDGE driven — assign_activity emits an
// explicit activity_start action and the tick path emits activity_end, so an
// edge cannot be missed.  host->client is LEVEL driven — the host stamps
// "host_activity" into serialize_remote_player_state() and the client samples
// whatever the last packet happened to carry.  A host activity whose whole life
// falls between two broadcasts is therefore invisible to the client: no
// "<host> begins ...", no "<host> has finished ...".
//
// This is NOT the (retracted) "host never sends its activity" claim — the field
// is written at mp_gamestate.cpp, in serialize_remote_player_state().  This
// probe measures whether the SAMPLING RATE is ever too coarse for it.
//
// Reading the output — host log:
//   HOSTACT[edge-vs-sample] OPEN   id=X turn=N src=assign|poll|send
//   HOSTACT[edge-vs-sample] SENT   id=X turn=N first_send_after_ms=K
//   HOSTACT[edge-vs-sample] CLOSE  id=X turn=N lived_turns=L sends=S   <- S>0 = fine
//   HOSTACT[edge-vs-sample] DROPPED id=X turn=N lived_turns=L sends=0  <- THE BUG
// client log:
//   HOSTACT[edge-vs-sample] RECV   prev=X now=Y turn=N
//
// A single DROPPED line proves the defect and names the activity.  Zero DROPPED
// over a session with plenty of short host activities (pickup, drop, wield,
// reload) falsifies it — and note that a DROPPED for an id nobody cares about
// is not automatically worth fixing; weigh it against what the client's HUD and
// the "begins/finished" announcements actually need.
//
// Cross-check without reading individual lines:
//   grep -c 'HOSTACT.*OPEN' ~/cdda-mp-server.log   # host activity instances
//   grep -c 'HOSTACT.*RECV' ~/cdda-mp-client.log   # transitions the client saw
// A large shortfall on the client side is the same finding in aggregate.
//
// Volume: one line per activity INSTANCE (not per turn, not per packet), plus
// one RECV per observed change.  Safe to leave in.
// ---------------------------------------------------------------------------

// Host only, true start edge.  Called from Character::assign_activity next to
// the existing client_send_activity_start() callout.  No-op off-host.
void mp_log_host_activity_start( const std::string &activity_id_str );

// Host only, per-turn poll.  Called from grant_client_turn() once a client is
// connected; detects the end (and any assign_activity path that bypassed the
// edge hook above).  No-op off-host.
void mp_host_activity_tick();

// Host only.  Called from serialize_remote_player_state() with the id it is
// about to stamp into the packet, so an instance can be told apart from one
// that never reached the wire.  No-op off-host.
void mp_note_host_activity_sent( const std::string &activity_id_str );

// Client only: returns the luminance emitted by the host player (flashlight,
// mutations, etc.) as received in the last state packet.  Used by lightmap.cpp
// to inject a point light at the host NPC position during build_map_cache().
float get_host_luminance();

// Host only: returns the luminance emitted by the remote player (client), as
// received in each action packet.  Used by lightmap.cpp to inject a point light
// at the remote NPC proxy position during build_map_cache().
float get_remote_player_luminance();

// Client only: returns the character_id of the host NPC proxy so lightmap.cpp
// can find the right NPC without knowing internal MP state.
character_id get_host_npc_character_id();

// Host only: returns the character_id of the remote player NPC proxy so
// lightmap.cpp can inject the client's light at the correct position.
character_id get_remote_player_npc_character_id();

// Client only: milliseconds since the server last granted moves to the client.
// Returns a large value if no grant has been received yet.
// Used by do_turn() to auto-send "wait" when the player is idle and the host
// is fast-forwarding through a long activity (wait, sleep, crafting).
int ms_since_last_grant();

// True when the client is in a long activity, so the expensive per-turn tiles
// redraw can be rate-capped (it doesn't need 1:1 repaints while waiting/crafting/
// reading, and skipping frees the client loop to process host grants promptly —
// otherwise a ~317ms draw runs every turn, paces the host to it, and flickers the
// turn border RED). Client-only; false on host/SP so they render normally.
bool client_render_can_throttle();
// Rate-capped (~1Hz) main-view repaint for a CLIENT in a long activity. Replaces
// the throttle that used to live inside ui_manager::redraw(), where it applied to
// every caller and starved modal dialogs of their single redraw — wedging the
// client with an unclosable, invisible message log. Keep it scoped to this call.
void mp_client_repaint_throttled();

// Client only: true when the server's last state packet indicated the host is

// Client only: true when the server has told us the proxy NPC is at vehicle controls.
// handle_action uses this to route movement keys through pldrive instead of walk.
bool client_ctrl_veh();

// Client only: immediately set the local ctrl-veh flag (without waiting for the next
// state packet).  Use when the client releases controls via the drive menu so that
// movement keys stop routing to pldrive right away.
void set_client_ctrl_veh( bool b );

// Client only: absolute map position of the vehicle the client is currently
// controlling, as broadcast by the server in the most recent state packet.
// Returns a zero tripoint when not driving.
tripoint_abs_ms client_ctrl_veh_abs();

// Host only: called by sdlsound to enqueue an sfx event for forwarding to the
// client in the next grant.  Silently ignored when not hosting.
void host_queue_sfx( const std::string &id, const std::string &variant, int vol );

// Called after npc_trading::trade() completes with a remote player proxy.
// Sends a trade_delta message so the other side's real avatar gains/loses items.
void mp_post_trade( npc &np, const std::list<item> &items_given,
                    const std::list<item> &items_taken );

// Pass a single item to the adjacent partner.  Opens the inventory picker,
// removes the item from the giver, adds it to the partner proxy, and sends
// a trade_delta so the other side's real avatar gains the item.
void mp_handle_pass_item();

// MP: high-five the adjacent partner. Small mutual morale boost (both players),
// gated on adjacency + the partner being available (idle, not mid-activity).
// A busy partner is never interrupted — the gesture just whiffs with flavor.
void mp_high_five();

// MP: relay a local yell as authoritative world-noise.  Called from game::chat()
// right after the avatar shouts.  No-op on the host (its shout already made real
// noise); on the client it sends a noise-only packet so the host reproduces the
// sound at the remote player's proxy position (monsters hear it).  vol is the
// avatar's shout volume; order=true for command yells (loudest).
void mp_relay_shout( int vol, bool order );

// MP: open the co-op text-chat prompt (ACTION_COOP_CHAT).  Sends the typed line
// to the partner and echoes it locally; shown above the info panel + message log.
void mp_open_chat();

// MP: copy the host's join address to the clipboard (ACTION_COPY_JOIN_ADDRESS).
// Streaming-privacy companion to the hide-IP option prompted at host-arm time —
// the address is never drawn on screen when hide-IP is on; this is how the host
// shares it with their partner instead (paste into a private DM/voice chat).
void mp_copy_join_address();

// Overmap note sync — call after add_note / delete_note / mark_note_dangerous
// so the partner's overmap mirrors the change.
void mp_sync_note_add( const tripoint_abs_omt &pos, const std::string &text );
void mp_sync_note_delete( const tripoint_abs_omt &pos );
void mp_sync_note_danger( const tripoint_abs_omt &pos, int radius, bool dangerous );

} // namespace cata_mp

#endif // CATA_SRC_MP_GAMESTATE_H
