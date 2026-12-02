//
// Wipeout X
//

#include "g_local.h"

#define WOX_FLAG_CLASSNAME "item_wipeoutx_flag"
#define WOX_FLAG_PICKUP_DELAY 0.75
#define WOX_FLAG_TOSS_RETURN_DELAY 1.0
#define WOX_FLAG_DROP_RETURN_DELAY 15.0

typedef struct wox_ammo_s
{
	float shells, nails, rockets, cells;
} wox_ammo_t;

typedef struct wox_flag_spawn_s
{
	vec3_t origin;
	const char *name;
} wox_flag_spawn_t;

typedef struct wox_map_flag_spawns_s
{
	const char *mapname;
	const wox_flag_spawn_t *spawns;
	int spawn_count;
} wox_map_flag_spawns_t;

// Flag spawn locations.
static const wox_flag_spawn_t dm3_flag_spawns[] = {
	{ { 580, -32, -166 }, 	"center/mega" },
	{ { 254, -704, 327 }, 	"ra" },
	{ { -492, 500, 120 }, 	"sng top" },
	{ { -861, 378, -15 }, 	"sng low" },
	{ { 1829, -910, -23 }, 	"ya" },
	{ { 1377, -28, -167 }, 	"bridge" },
	{ { 1363, 381, -391 }, 	"water" },
	{ { 508, 931, 40 }, 	"lifts" }
};

// Add each supported map and its complete list of possible flag locations here.
static const wox_map_flag_spawns_t wox_flag_spawn_configs[] = {
	{ "dm3", dm3_flag_spawns, sizeof(dm3_flag_spawns) / sizeof(dm3_flag_spawns[0]) },
	{ NULL, NULL, 0 }
};

static char *wox_flag_model = "progs/w_g_key.mdl";
static int wox_round_winner;

// Sequence numbers preserve kill order even when several players die in one frame.
static unsigned int wox_death_sequence;
static unsigned int wox_death_order[MAX_CLIENTS + 1];

// Latch the extra respawn step at death, independently of later flag changes.
static qbool wox_respawn_penalty[MAX_CLIENTS + 1];
// Escape rewards depend on possession at death even when the delay penalty is disabled.
static qbool wox_attacker_had_flag[MAX_CLIENTS + 1];

// Remember possession across drops so passes and same-team recoveries stay silent.
static int wox_flag_team;
// Track the first claim separately because prewar carriers may not have a team yet.
static qbool wox_flag_claimed;

// Keep the thrower after the physics owner is cleared so death during flight extends the return.
static gedict_t *wox_flag_thrower;
static float wox_flag_return_time;
static float wox_flag_return_delay;

// There is only one flag, so one snapshot follows its current carrier.
static wox_ammo_t wox_carrier_ammo;

// Use a square 72-unit footprint around the cloth, preserving the pole's full height.
static const vec3_t wox_flag_pickup_mins = { -36, -16, -2 };
static const vec3_t wox_flag_pickup_maxs = { 36, 56, 80 };

static void WOX_CheckFlagRespawn(gedict_t *flag);

static void WOX_ClearFlagReturn(void)
{
	wox_flag_thrower = NULL;
	wox_flag_return_time = 0;
	wox_flag_return_delay = 0;
}

static void WOX_StartFlagReturn(gedict_t *thrower)
{
	WOX_ClearFlagReturn();
	if (cvar("k_wox_flagrespawn"))
	{
		wox_flag_thrower = thrower;
		wox_flag_return_delay = thrower ? WOX_FLAG_TOSS_RETURN_DELAY : WOX_FLAG_DROP_RETURN_DELAY;
	}
}

static qbool WOX_FlagStopped(gedict_t *flag)
{
	// Ground contact distinguishes a settled grenade from a momentary pause in its arc.
	return ((int)flag->s.v.flags & FL_ONGROUND) && VectorCompareF(flag->s.v.velocity, 0, 0, 0);
}

void WOX_Precache(void)
{
	// Use the CTF flag model when installed, with CTF's stock Quake fallback.
	wox_flag_model = can_exec("progs/flag.mdl") ? "progs/flag.mdl" : "progs/w_g_key.mdl";
	trap_precache_model(wox_flag_model);
	trap_precache_sound("misc/flagtk.wav");
	trap_precache_sound("doors/runetry.wav");
	trap_precache_sound("misc/secret.wav");
}

static void WOX_PlayGlobalSound(const char *sample)
{
	gedict_t *p;

	// Local playback reaches every player and spectator without position or distance filtering.
	for (p = world; (p = find_client(p));)
	{
		stuffcmd(p, "play %s\n", sample);
	}
}

static qbool WOX_FlagActive(void)
{
	// Allow prewar practice and keep the match flag through each round pause.
	return (isWipeoutX() && (match_in_progress == 0 || match_in_progress == 2) && !match_over);
}

static qbool WOX_CanCarryFlag(gedict_t *p)
{
	// Prewar players need not be ready; matches still require a living round participant.
	return (p->ct == ctPlayer && ISLIVE(p) && (!match_in_progress || (p->ca_ready && p->in_play)));
}

gedict_t *WOX_FlagCarrier(void)
{
	gedict_t *flag, *carrier;

	// Report current possession, never the last team to hold a dropped flag.
	if (!WOX_FlagActive() || !(flag = find(world, FOFCLSN, WOX_FLAG_CLASSNAME))
		|| flag->cnt != FLAG_CARRIED)
	{
		return NULL;
	}

	carrier = PROG_TO_EDICT(flag->s.v.owner);
	return WOX_CanCarryFlag(carrier) ? carrier : NULL;
}

void WOX_RefreshCarrierAmmo(gedict_t *p)
{
	// Spectators copy inventory items, so use actual possession to grant the bonus.
	if (!WOX_FlagActive() || !(p->ctf_flag & CTF_FLAG) || !WOX_CanCarryFlag(p))
	{
		return;
	}

	// Picking up the flag during the pause must keep unlimited GL ammo too.
	if (ca_round_pause)
	{
		W_RefreshUnlimitedAmmo(p, true);
		return;
	}

	// GL uses ca_ammo_grenades and must continue spending its own ammunition.
	W_RefreshUnlimitedAmmo(p, false);
}

static void WOX_ClearCarrier(gedict_t *p)
{
	// A new round may already have spawned this player and cleared their flag bit.
	if (p->ctf_flag & CTF_FLAG)
	{
		// Restore only the boosted pools; grenades fired while carrying stay spent.
		p->s.v.ammo_shells = wox_carrier_ammo.shells;
		p->s.v.ammo_nails = wox_carrier_ammo.nails;
		p->s.v.ammo_rockets = wox_carrier_ammo.rockets;
		p->s.v.ammo_cells = wox_carrier_ammo.cells;
		W_UpdateCurrentAmmo(p);
	}

	// Remove possession, the back-mounted model, and the HUD flag indicator.
	p->ctf_flag &= ~CTF_FLAG;
	p->s.v.effects = (int)p->s.v.effects & ~EF_FLAG1;
	p->s.v.items = (int)p->s.v.items & ~IT_KEY2;

	// A pause-time toss must not briefly replace unlimited ammo with the saved counts.
	if (WOX_FlagActive() && ca_round_pause)
	{
		W_RefreshUnlimitedAmmo(p, true);
	}
}

void WOX_ResetFlag(void)
{
	gedict_t *flag = world;

	// Discard the previous round's result, possession history, and death order.
	wox_round_winner = 0;
	wox_flag_team = 0;
	wox_flag_claimed = false;
	WOX_ClearFlagReturn();
	wox_death_sequence = 0;
	memset(wox_death_order, 0, sizeof(wox_death_order));
	memset(wox_respawn_penalty, 0, sizeof(wox_respawn_penalty));
	memset(wox_attacker_had_flag, 0, sizeof(wox_attacker_had_flag));

	// Remove both carried and dropped flag entities, clearing any carrier first.
	while ((flag = find(flag, FOFCLSN, WOX_FLAG_CLASSNAME)))
	{
		if (flag->cnt == FLAG_CARRIED)
		{
			WOX_ClearCarrier(PROG_TO_EDICT(flag->s.v.owner));
		}

		ent_remove(flag);
	}
}

static int WOX_PlayerTeam(gedict_t *p)
{
	// Match CA's team numbers; zero means the player belongs to neither team.
	if (streq(getteam(p), cvar_string("_k_team1")))
	{
		return 1;
	}

	return streq(getteam(p), cvar_string("_k_team2")) ? 2 : 0;
}

static void WOX_RespawnPlayer(gedict_t *p)
{
	// Ghosts already counted this death; count fresh corpses before bypassing limbo.
	if (p->in_play)
	{
		p->round_deaths++;
	}

	// Freshly killed players may not have entered limbo yet.
	// If we don't set this, they may become a ghost instead of respawning.
	p->in_limbo = true;

	// Respawn without copying the corpse, as it would freeze its unfinished death animation.
	k_respawn(p, false);

	// Discard the pending respawn timer and preview the next death's delay.
	p->spawn_delay = 0;
	p->seconds_to_respawn = calc_respawn_time(p, 1);
	p->time_of_respawn = g_globalvars.time;
	snprintf(p->cptext, sizeof(p->cptext), "FIGHT!\n");
	G_centerprint(p, "%s", p->cptext);
}

qbool WOX_RespawnPenalty(gedict_t *p)
{
	return wox_respawn_penalty[NUM_FOR_EDICT(p)];
}

qbool WOX_AttackerHadFlag(gedict_t *p)
{
	return wox_attacker_had_flag[NUM_FOR_EDICT(p)];
}

int WOX_PlayerDied(gedict_t *p, gedict_t *attacker)
{
	gedict_t *teammate, *flag, *carrier;
	int team = WOX_PlayerTeam(p);
	qbool enemy_has_flag;

	// Only deaths during an undecided, active round can determine a winner.
	if (!WOX_FlagActive() || match_in_progress != 2 || ra_match_fight != 2 || ca_round_pause
		|| wox_round_winner || !p->ca_ready || !p->in_play || !team)
	{
		return 0;
	}

	// Record every participating death before checking whether it completes a wipe.
	wox_death_order[NUM_FOR_EDICT(p)] = ++wox_death_sequence;

	// Only active possession counts, not the last team to hold a dropped flag.
	flag = find(world, FOFCLSN, WOX_FLAG_CLASSNAME);
	carrier = flag && flag->cnt == FLAG_CARRIED ? PROG_TO_EDICT(flag->s.v.owner) : NULL;
	enemy_has_flag = carrier && WOX_CanCarryFlag(carrier) && WOX_PlayerTeam(carrier) == 3 - team;

	// Record possession separately so disabling the delay penalty does not disable escape rewards.
	wox_attacker_had_flag[NUM_FOR_EDICT(p)] = enemy_has_flag && attacker->ct == ctPlayer
		&& WOX_PlayerTeam(attacker) == 3 - team;
	// Freeze the configured penalty at death, independently of later cvar or possession changes.
	wox_respawn_penalty[NUM_FOR_EDICT(p)] = WOX_AttackerHadFlag(p) && cvar("k_wox_respawn_penalty");

	// Publish the actual delay immediately, before the scoreboard can show the old preview.
	// The ghost transition has not counted this death yet, so include it with the penalty.
	if (p->can_respawn)
	{
		p->seconds_to_respawn = calc_respawn_time(p, 1 + WOX_RespawnPenalty(p));
	}

	// This is a wipe only if none of the dying player's teammates remain alive.
	for (teammate = world; (teammate = find_plr(teammate));)
	{
		if (teammate != p && WOX_CanCarryFlag(teammate) && WOX_PlayerTeam(teammate) == team)
		{
			return 0;
		}
	}

	// The opposing team must have a living carrier at the moment of the wipe.
	if (enemy_has_flag)
	{
		// Latch possession at the final death, before any later toss or pickup.
		wox_round_winner = 3 - team;
	}

	return wox_round_winner;
}

int WOX_CheckRound(void)
{
	gedict_t *p;
	gedict_t *last_killed[3] = { NULL, NULL, NULL };
	int team, participating = 0, alive = 0, eliminated;

	// Leave other modes, warmup, and completed matches untouched.
	if (!WOX_FlagActive() || match_in_progress != 2)
	{
		return 0;
	}

	// Keep the recorded result through the pause without reviving either team.
	if (wox_round_winner || ca_round_pause || ra_match_fight != 2)
	{
		return wox_round_winner;
	}

	// Use each team number as a bit position to track participation and survivors.
	for (p = world; (p = find_plr(p));)
	{
		int team = WOX_PlayerTeam(p);

		if (!p->ca_ready || !team)
		{
			continue;
		}

		participating |= 1 << team;
		if (WOX_CanCarryFlag(p))
		{
			alive |= 1 << team;
		}
		// Select the latest eligible death on each team, excluding suicides and late joins.
		else if (p->can_respawn && wox_death_order[NUM_FOR_EDICT(p)]
			&& (!last_killed[team] || wox_death_order[NUM_FOR_EDICT(p)]
				> wox_death_order[NUM_FOR_EDICT(last_killed[team])]))
		{
			last_killed[team] = p;
		}
	}

	// Snapshot both wiped teams before reviving anyone, including mutual wipes.
	eliminated = participating & ~alive;
	for (team = 1; team <= 2; team++)
	{
		// Only the most recently killed eligible player on a wiped team returns.
		p = last_killed[team];
		if (!p || !(eliminated & (1 << team)))
		{
			continue;
		}

		// Name the returning player and the opponent that lacked the flag.
		G_bprint(2, "team [%s] wasn't holding the flag! %s respawns!\n",
			cvar_string(team == 1 ? "_k_team2" : "_k_team1"), p->netname);
		WOX_RespawnPlayer(p);
	}

	return 0;
}

static void WOX_GiveFlag(gedict_t *flag, gedict_t *p)
{
	int team = WOX_PlayerTeam(p);
	qbool team_changed = wox_flag_team && team && team != wox_flag_team;
	qbool first_pickup = !wox_flag_claimed && flag->cnt == FLAG_DROPPED;
	qbool team_respawned = false;
	gedict_t *teammate;

	// Any successful pickup cancels the pending flag return.
	WOX_ClearFlagReturn();

	// Save this carrier's ammo before granting the temporary unlimited supply.
	wox_carrier_ammo.shells = p->s.v.ammo_shells;
	wox_carrier_ammo.nails = p->s.v.ammo_nails;
	wox_carrier_ammo.rockets = p->s.v.ammo_rockets;
	wox_carrier_ammo.cells = p->s.v.ammo_cells;

	// Hide the world flag while the client displays it on the carrier's back.
	flag->cnt = FLAG_CARRIED;
	flag->s.v.solid = SOLID_NOT;
	flag->s.v.movetype = MOVETYPE_NONE;
	flag->s.v.owner = EDICT_TO_PROG(p);
	VectorClear(flag->s.v.velocity);
	VectorClear(flag->s.v.avelocity);
	setmodel(flag, "");

	// CTF's possession bits supply the carried model and teaminfo HUD icon.
	p->ctf_flag |= CTF_FLAG;
	p->s.v.effects = (int)p->s.v.effects | EF_FLAG1;
	p->s.v.items = (int)p->s.v.items | IT_KEY2;
	WOX_RefreshCarrierAmmo(p);

	// Commit possession before respawns can trigger any further game callbacks.
	wox_flag_team = team;
	wox_flag_claimed = true;

	// Sound the first world pickup and team changes, while automatic assignment stays silent.
	if (first_pickup || team_changed)
	{
		WOX_PlayGlobalSound("misc/flagtk.wav");
	}
	// Taking possession from the enemy immediately returns eligible dead teammates.
	if (team_changed && match_in_progress == 2)
	{
		for (teammate = world; (teammate = find_plr(teammate));)
		{
			if (teammate->ca_ready && teammate->can_respawn
				&& WOX_PlayerTeam(teammate) == team && !WOX_CanCarryFlag(teammate))
			{
				WOX_RespawnPlayer(teammate);
				stuffcmd(teammate, "play misc/secret.wav\n");
				team_respawned = true;
			}
		}
	}
	// Notify the flag taker only when their takeover actually revived a teammate.
	if (team_respawned)
	{
		stuffcmd(p, "play misc/secret.wav\n");
	}

	// Keep round pauses free of pickup chatter, including team takeover announcements.
	if (!ca_round_pause)
	{
		if (team_changed)
		{
			G_bprint(2, "Team [%s] takes the flag!%s\n", cvar_string(team == 1 ? "_k_team1" : "_k_team2"),
				team_respawned ? " Team respawn!" : "");
		}
		else
		{
			G_bprint(2, "%s has the flag!\n", p->netname);
		}
	}
}

static qbool WOX_TryPickupFlag(gedict_t *flag, gedict_t *p)
{
	// Allow pickups in prewar, combat, and round pause; wait for FIGHT during the countdown.
	if (!WOX_FlagActive()
		|| (match_in_progress && !ca_round_pause && ra_match_fight != 2)
		|| flag->cnt != FLAG_DROPPED
		|| !WOX_CanCarryFlag(p))
	{
		return false;
	}

	// Prevent the thrower from immediately catching their own toss.
	if (flag->s.v.owner == EDICT_TO_PROG(p) && g_globalvars.time < flag->attack_finished)
	{
		return false;
	}

	WOX_GiveFlag(flag, p);
	return true;
}

static void WOX_FlagTouch(void)
{
	// Physics touches attempt pickup without adding bounce sounds or rotation.
	WOX_TryPickupFlag(self, other);
}

static void WOX_CheckFlagPickup(gedict_t *flag)
{
	gedict_t *p;
	int axis;

	// Keep pickup bounds independent of the point hull used for bouncing.
	for (p = world; (p = find_plr(p));)
	{
		// Reject players whose bounds miss the flag's pickup bounds on any axis.
		for (axis = 0; axis < 3; axis++)
		{
			if (p->s.v.absmax[axis] < flag->s.v.origin[axis] + wox_flag_pickup_mins[axis]
				|| p->s.v.absmin[axis] > flag->s.v.origin[axis] + wox_flag_pickup_maxs[axis])
			{
				break;
			}
		}

		// Overlap on all three axes lets any part of the flag model be touched.
		if (axis == 3 && WOX_TryPickupFlag(flag, p))
		{
			return;
		}
	}
}

static void WOX_FlagThink(void)
{
	// Remove the flag and carrier markers when the match or mode ends.
	if (!WOX_FlagActive())
	{
		WOX_ResetFlag();
		return;
	}

	if (self->cnt == FLAG_DROPPED && g_globalvars.time >= self->attack_finished)
	{
		// End the physics-owner grace period; the toss-return rule tracks its thrower separately.
		self->s.v.owner = EDICT_TO_PROG(self);
	}

	// Check the full pickup bounds because the bouncing hull is only a point.
	if (self->cnt == FLAG_DROPPED)
	{
		WOX_CheckFlagPickup(self);
		// Give pickups priority over the return timer when both happen on the same think.
		if (self->cnt == FLAG_DROPPED)
		{
			WOX_CheckFlagRespawn(self);
		}
	}

	// Check moving flags frequently so brief overlaps still register as pickups.
	self->s.v.nextthink = g_globalvars.time + (self->cnt == FLAG_DROPPED ? 0.01 : 0.1);
}

static qbool WOX_SelectMapFlagSpawn(vec3_t origin)
{
	gedict_t *spot = NULL, *p;
	int i, count = 0;

	// A configured map uses only its explicit flag locations, with equal probability.
	for (i = 0; wox_flag_spawn_configs[i].mapname; i++)
	{
		const wox_map_flag_spawns_t *config = &wox_flag_spawn_configs[i];

		if (streq(mapname, config->mapname) && config->spawn_count > 0)
		{
			const wox_flag_spawn_t *location = &config->spawns[i_rnd(0, config->spawn_count - 1)];

			VectorCopy(location->origin, origin);
			G_dprint("Wipeout X: flag spawn %s on %s\n", location->name, mapname);
			return true;
		}
	}

	// Unconfigured maps fall back to their normal deathmatch spawn locations.
	for (p = world; (p = find(p, FOFCLSN, "info_player_deathmatch"));)
	{
		if (i_rnd(1, ++count) == 1)
		{
			spot = p;
		}
	}
	if (!spot)
	{
		spot = find(world, FOFCLSN, "info_player_start");
	}
	if (!spot)
	{
		return false;
	}

	VectorCopy(spot->s.v.origin, origin);
	return true;
}

static void WOX_PlaceMapFlag(gedict_t *flag, const vec3_t origin)
{
	WOX_ClearFlagReturn();

	// Initialize an upright neutral flag at the selected map location.
	flag->cnt = FLAG_DROPPED;
	flag->s.v.movetype = MOVETYPE_BOUNCE;
	flag->s.v.solid = SOLID_BBOX;
	flag->s.v.flags = 0;
	flag->s.v.groundentity = EDICT_TO_PROG(world);
	flag->s.v.owner = EDICT_TO_PROG(flag);
	flag->attack_finished = g_globalvars.time;
	flag->s.v.nextthink = g_globalvars.time + 0.01;
	setmodel(flag, wox_flag_model);
	// Keep pickup bounds separate from the grenade's point-sized bouncing hull.
	setsize(flag, 0, 0, 0, 0, 0, 0);
	setorigin(flag, PASSVEC3(origin));
	VectorClear(flag->s.v.velocity);
	VectorClear(flag->s.v.angles);
	VectorClear(flag->s.v.avelocity);
}

static gedict_t *WOX_RandomCarrier(void)
{
	gedict_t *p, *carrier = NULL;
	int count = 0;

	// Reservoir sampling gives every eligible player the same chance.
	for (p = world; (p = find_plr(p));)
	{
		if (WOX_CanCarryFlag(p) && i_rnd(1, ++count) == 1)
		{
			carrier = p;
		}
	}
	return carrier;
}

static void WOX_CheckFlagRespawn(gedict_t *flag)
{
	vec3_t origin;
	gedict_t *carrier;

	if (!wox_flag_return_delay)
	{
		return;
	}
	if (!cvar("k_wox_flagrespawn"))
	{
		WOX_ClearFlagReturn();
		return;
	}

	if (!WOX_FlagStopped(flag))
	{
		// A thrower's death or departure during flight converts the toss to a normal drop.
		if (wox_flag_thrower && !WOX_CanCarryFlag(wox_flag_thrower))
		{
			WOX_StartFlagReturn(NULL);
			flag->s.v.owner = EDICT_TO_PROG(flag);
			flag->attack_finished = g_globalvars.time;
		}
		// Both tosses and drops must settle before their return countdown begins.
		wox_flag_return_time = 0;
		return;
	}

	// Countdown and round pause do not consume return time; restart once combat begins.
	if (ca_round_pause || (match_in_progress && ra_match_fight != 2))
	{
		wox_flag_return_time = 0;
		return;
	}

	if (!wox_flag_return_time)
	{
		wox_flag_return_time = g_globalvars.time + wox_flag_return_delay;
	}
	if (g_globalvars.time < wox_flag_return_time)
	{
		return;
	}

	// Relocate this flag without resetting possession history or the round's death records.
	if (WOX_SelectMapFlagSpawn(origin))
	{
		origin[2] += 6;
		WOX_PlaceMapFlag(flag, origin);
		droptofloor(flag);
	}
	else if ((carrier = WOX_RandomCarrier()))
	{
		// Preserve the existing carrier fallback on maps with no flag or player spawn locations.
		WOX_GiveFlag(flag, carrier);
	}
	else
	{
		// Retry when a spawn location or eligible carrier becomes available.
		return;
	}

	G_bprint(2, "The flag has respawned!\n");
	WOX_PlayGlobalSound("doors/runetry.wav");
}

static void WOX_SpawnFlag(void)
{
	gedict_t *carrier = NULL, *flag;
	qbool map_spawn = cvar("k_wox_flagspawn") != 0;
	vec3_t origin;

	// A new round or initial prewar assignment starts with a fresh flag.
	WOX_ResetFlag();
	if (!WOX_FlagActive())
	{
		return;
	}

	if (map_spawn)
	{
		map_spawn = WOX_SelectMapFlagSpawn(origin);
	}
	if (!map_spawn)
	{
		// Assign a random carrier in mode zero or when the map has no spawn locations.
		carrier = WOX_RandomCarrier();
		if (!carrier)
		{
			return;
		}
	}

	// Create one neutral flag with the same pickup and lifetime callbacks in either mode.
	flag = spawn();
	flag->classname = WOX_FLAG_CLASSNAME;
	flag->s.v.skin = 0;
	flag->s.v.effects = EF_DIMLIGHT;
	flag->touch = (func_t) WOX_FlagTouch;
	flag->think = (func_t) WOX_FlagThink;
	flag->s.v.nextthink = g_globalvars.time + 0.1;
	if (map_spawn)
	{
		// Start just above the configured origin so a floor-level point is not embedded.
		origin[2] += 6;
		WOX_PlaceMapFlag(flag, origin);
		// If no floor is within reach, normal gravity continues settling the flag.
		droptofloor(flag);
	}
	else
	{
		WOX_GiveFlag(flag, carrier);
	}
}

void WOX_StartRound(void)
{
	WOX_SpawnFlag();
}

void WOX_Frame(void)
{
	gedict_t *flag = find(world, FOFCLSN, WOX_FLAG_CLASSNAME);

	// Handle mode changes and the match countdown even while no flag think is pending.
	if (!WOX_FlagActive())
	{
		if (flag)
		{
			WOX_ResetFlag();
		}
		return;
	}

	// Create the prewar flag once; carrier mode retries until an eligible player joins.
	if (!match_in_progress && !flag)
	{
		WOX_SpawnFlag();
	}
}

void WOX_PlayerDropFlag(gedict_t *p, qbool tossed)
{
	gedict_t *flag = find(world, FOFCLSN, WOX_FLAG_CLASSNAME);

	// PlayerDie and disconnect call this even when the departing player has already tossed.
	// Extend the timer before the carrier check so an instant revival cannot hide this death.
	if (!tossed && p == wox_flag_thrower && flag && flag->cnt == FLAG_DROPPED && !WOX_FlagStopped(flag))
	{
		WOX_StartFlagReturn(NULL);
		flag->s.v.owner = EDICT_TO_PROG(flag);
		flag->attack_finished = g_globalvars.time;
	}

	// Only the current carrier can drop or toss this flag.
	if (!flag || flag->cnt != FLAG_CARRIED || flag->s.v.owner != EDICT_TO_PROG(p))
	{
		return;
	}

	// Ending the mode removes the flag rather than leaving a dropped entity.
	if (!WOX_FlagActive())
	{
		WOX_ResetFlag();
		return;
	}

	// Living carriers can toss in prewar, the round countdown, combat, and the pause.
	if (tossed && ((match_in_progress && !ca_round_pause && ra_match_fight != 1 && ra_match_fight != 2)
		|| !WOX_CanCarryFlag(p)))
	{
		return;
	}

	// Replace the carried model with a bouncing world entity.
	WOX_ClearCarrier(p);
	flag->cnt = FLAG_DROPPED;
	flag->s.v.movetype = MOVETYPE_BOUNCE;
	flag->s.v.solid = SOLID_BBOX;
	flag->s.v.flags = 0;
	flag->s.v.groundentity = EDICT_TO_PROG(world);
	// Reserve the brief pickup lock for deliberate tosses, not death drops.
	flag->s.v.owner = tossed ? EDICT_TO_PROG(p) : EDICT_TO_PROG(flag);
	flag->attack_finished = g_globalvars.time + (tossed ? WOX_FLAG_PICKUP_DELAY : 0);
	flag->s.v.nextthink = g_globalvars.time + 0.01;
	setmodel(flag, wox_flag_model);
	// A grenade's point hull keeps its trajectory and bounces identical.
	setsize(flag, 0, 0, 0, 0, 0, 0);
	setorigin(flag, PASSVEC3(p->s.v.origin));

	// Deliberate tosses use grenade launch velocity; death drops pop upward.
	if (tossed)
	{
		float r1 = crandom(), r2 = crandom();

		W_SetGrenadeVelocity(flag, p, r1, r2);
	}
	else
	{
		SetVector(flag->s.v.velocity, 0, 0, 300);
	}

	// Keep grenade movement while holding the flag upright, without spin.
	VectorClear(flag->s.v.angles);
	VectorClear(flag->s.v.avelocity);

	// Drops use the longer return delay; tosses retain their thrower until pickup or return.
	WOX_StartFlagReturn(tossed ? p : NULL);

	if (!ca_round_pause)
	{
		G_bprint(2, "%s %s the flag!\n", p->netname, tossed ? "tossed" : "dropped");
	}
}
