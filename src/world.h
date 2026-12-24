#pragma once
#include <cstdint>
#include <vector>

// Shared physics-world knowledge for the physics_fixes parts (physics thread only).

int body_group(const void* collision_object);
bool body_groups_valid(); // false if the constraint layout didn't check out
// Lets this thread call body_group() while the physics thread is inside a step (solver workers).
void world_mark_reader_thread();

enum GhostOwner { kGhostNotCharacter = 0, kGhostCharacterWalking = 1, kGhostCharacterSeated = 2 };
GhostOwner ghost_owner(const void* ghost_collision_object);

void world_step_begin(const void* world);

void broadphase_step_begin(void* world);

void box_contacts_step_begin(const void* world);

bool physics_step_running();
uint64_t physics_step_starts();

// Increments at every stepSimulation (one game tick); the physics thread that owns the groups.
uint64_t world_step_id();
unsigned long world_physics_thread();

void puppet_step_begin(const void* world);
void puppet_step_end(); // after the step: each character's capsule origin, for the next step's "moved by the game" test
bool puppet_skip_pair(const void* a, const void* b);
void puppet_note_cleared();
bool puppet_skip_ghost(const void* scene_ghost);
bool puppet_ghosts_on();
// The local (non-puppet) characters seen by the last scan: -1 unknown (cull off, host, scan failed), 0 none,
// 1 all seated, 2 at least one not seated.
int puppet_local_state();
// This PC's own character's speed (m/s) at the last scan, -1 unknown (cull off, host, no own character, unreadable).
float puppet_own_speed();

// The multiplayer work inside the physics step, in network_fixes (network_hooks.cpp here calls it).
void touch_step_begin(const void* world);
double network_fixed_step(double elapsed, int max_substeps, double native_fixed);
void network_step_end(const void* world, double fixed, int steps);

bool catchup_skip_step(const void* world);
bool catchup_scanned_this_step();
bool catchup_refine_ok(); // physics thread: may network_fixes' finer push steps run (false while far behind)

void sanity_after_step(const void* world);
// fall_guard.cpp: after each stepSimulation (physics thread), on a client: loose objects falling through the world stop.
void fall_guard_after_step(const void* world);
// frozen_hold.cpp: before each stepSimulation (physics thread), on a client: frozen far vehicles' wheel spheres held.
void frozen_hold_before_step(const void* world);
void fallen_trunks_before_step(void* world); // fallen_trees.cpp: trunk sync (client)
// rider_watch.cpp: after each stepSimulation, on a client: this PC's character's one-tick velocity jumps (log only).
void rider_watch_after_step();
// connector_query.cpp: its 5 s line (physics thread; counters only).
void connector_query_log();

// This PC's own player character (local_player.cpp), refreshed every tick on the update thread. False while there is
// none (menu, not spawned) or it wasn't seen for 2 s. character (optional) gets the character object. Any thread.
bool local_player_pos(double out[3], const void** character = nullptr);
// The host tick: the host's own tick on the host, the tick being replayed on a client (local_player.cpp). Same number on
// every PC for the same simulated tick. False until the game's tick object has been seen.
bool host_tick(uint32_t& tick);
// Rings of the "by distance" log lines: 0 under 0.5 km, 1 0.5-1 km, 2 1-2 km, 3 2 km and more.
constexpr int kDistRings = 4;
extern const char* const kDistRingNames[kDistRings];
int distance_ring(const double pos[3], const double player[3]);

constexpr int kMaxPlayers = 64;
int players_snapshot(double out[][3], int max, int* remote = nullptr); // count; -1 = none known
int player_ring(const double pos[3]); // ring of the nearest player, -1 = no player known
void lod_step_begin(const void* world);
void narrowphase_step_begin(void* world);
// Narrowphase (any thread during the step): a pair with a far seated crew body ([lod] crew=1).
bool lod_skip_pair(const void* a, const void* b);
void lod_note_cleared();
void lod_seats(std::vector<const void*>& crew, std::vector<const void*>& players);
// Physics thread, after lod_step_begin: the Bullet bodies of seated non-player characters and of player characters
// (yours and remote players'), sorted.
void lod_parts(std::vector<const void*>& crew, std::vector<const void*>& players);
// Physics thread, after lod_step_begin: every character of the last scan with its role (0 this PC's own, 1 another
// player, 2 seated non-player = crew, 3 standing non-player) and its position.
struct LodCharacter {
    const void* ch;
    int role;
    double pos[3];
};
void lod_characters(std::vector<LodCharacter>& out);

namespace census_kinds { enum Kind : unsigned char; }
bool lab_census();
void census_kinds_step_begin(const void* world);
census_kinds::Kind census_kind_of(const void* collision_object);
bool census_pin_skip(const void* bullet_ghost);
bool crew_pin_enabled();
void crew_pin_step_begin(const void* world);
bool crew_pin_skip_ghost(const void* bullet_ghost);
// seat_pin.cpp: any seated character's seat joint is the known one (read only); its first capsule's scene copy put on
// the seat (update thread, a live character). Both false while seat pin is off or not ready.
bool seat_pin_joint_ok(const void* character);
bool seat_pin_place_any(const void* character, double& moved);
int census_vehicle_tier(uintptr_t vehicle);

namespace far_logic { struct Cand; }
void far_physics_candidates(std::vector<far_logic::Cand>& cands); // update thread: vehicle bodies allowed this tick
void far_physics_step_begin(void* world, double time_step, int max_sub, double fixed);
void far_physics_step_end(void* world, int steps, uint64_t cycles);
int far_physics_pair(const void* a, const void* b); // narrowphase (any thread): 1 = skip the pair
int far_physics_island(void* const* bodies, int n, bool (*is_dynamic)(const void*)); // solver: 0 none, 1 held, 2 mixed
bool far_physics_hold_substep();   // a sub-step on which held units are skipped
int far_physics_long_scale();      // n on the sub-step that steps held units with n x dt, else 0
void far_physics_note_units(int skipped, int long_units);
void far_physics_solver_fallback(); // the solver took the game's own path in this sub-step
bool far_physics_on();
bool solver_units_mode();           // solver_log.cpp: islands are solved as this mod's units (parallel or serial)

// Lightweight client (vehicle_mt.cpp): physics of vehicles frozen on this client (their Bullet bodies, published once per
// tick by the vehicle loop while the physics thread is idle; double-buffered).
bool lightweight_client_pair(const void* a, const void* b); // narrowphase (any thread): two frozen, or frozen and static
void lightweight_client_note_cleared();                      // a skipped pair had contact points, now cleared
bool lightweight_client_island(void* const* bodies, int n, bool (*is_dynamic)(const void*)); // solver: every dynamic body frozen
void lightweight_client_note_island(int nconstraints);       // an island the solver left out
// solver: 0 = off; 1 = count islands of host-moved copies only (observe); 2 = also leave them out (this tick's policy)
int lightweight_client_copies_mode();
void lightweight_client_note_copies(int nconstraints, bool skipped);

// Temporary pallet contact-to-solver diagnostic (network_fixes).
void touch_solver_begin(const void* world);
bool touch_solver_native();
void touch_solver_setup(void* solver, void** bodies, int nb, void** manifolds, int nm);
void touch_solver_finish(void* solver);
void touch_solver_end();

void character_launch_begin(const void* world,double elapsed,double fixed);
void character_launch_end(const void* world);
