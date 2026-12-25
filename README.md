# mod-zombie-outbreak

A world event for [AzerothCore](https://www.azerothcore.org/) (WotLK 3.3.5a) with
[mod-playerbots](https://github.com/mod-playerbots/mod-playerbots). A zombie plague breaks out in a
random zone. Players, random bots and NPCs catch it, spread it, and race to find the cure.

## How an outbreak plays out

1. **It starts.** A GM starts the event, or the scheduler does, but only when a real player is
   online. A random zone is picked and the world is told. The first player or bot to enter combat
   there becomes patient zero.
2. **It spreads.**
   - **Infected players and bots** get a debuff, zombie visuals and two temporary skills:
     - **Bite** leaps at a target up to 25 yd away and infects it.
     - **Feast** (Cannibalize) eats a corpse to heal.
   - **NPCs** catch it from bites, and from standing near anyone infected. Infected NPCs hunt
     nearby players, bots and NPCs and bite them; with nothing to bite they shamble around.
   - **Bots:** infected random bots drop what they're doing and hunt.
   - **Chat:** infected players and bots groan and their chat gets mangled.
   - **Announcements:** the world hears every time the infection reaches a new zone.
   - **Capitals:** they aren't safe.
   - **Being infected has no other downside.**
3. **The cure.**
   - **The quest:** Apothecary Grimsby, who is immune and stands in Stormwind and Orgrimmar, offers
     "Replicate the Immunity".
   - **Samples:** you get Infected Samples by killing infected players and bots in the open world.
   - **Turning it in:** five samples make you immune for the rest of the event. The first turn-in
     on the server ends the spreading.
4. **The aftermath.**
   - **NPCs** are cured and walk home.
   - **Infected players and bots** stay infected until someone throws an **Apothecary's Cure** at
     them. Grimsby sells it once the cure has been discovered, and it has unlimited throws.
   - **Bots spread the cure:**
     - Some healthy bots go and buy it.
     - Every cured bot gets one on the spot.
     - Bots with a cure hunt down infected bots, and now and then announce that they're coming
       for an infected real player.
     - Every infected bot also goes and gets cured on its own within an hour (configurable with
       `Bots.SelfCureMin/MaxMinutes`); offline infected bots are cured over the same time.
       Infected real players still have to get the cure themselves.
5. **It ends** when nobody is infected any more. If nobody finishes the quest, the spreading stops
   after 7 days by default. Infected characters stay infected across logouts and restarts, and a
   running outbreak resumes after a restart.

## Requirements

- AzerothCore with **mod-playerbots**, patched with
  [`patches/mod-playerbots-outbreak.patch`](patches/mod-playerbots-outbreak.patch). The patch adds
  three small hooks to `RandomPlayerbotMgr`, and the module won't compile without them:
  - **Keep bots online:** while an outbreak spreads, bots stay logged in even with
    `Playerbots.DisabledWithoutRealPlayer`.
  - **Keep infected zones active:** bots in those zones stay active with no real player nearby.
  - **Chat filter:** lets the module mangle bot guild, channel, party and raid chat.
- The world database SQL in `data/sql/db-world/`. Apply it yourself; it isn't picked up
  automatically.

## Installation

1. Patch mod-playerbots:
   ```sh
   cd modules/mod-playerbots
   git apply ../mod-zombie-outbreak/patches/mod-playerbots-outbreak.patch
   ```
2. Clone this module into `modules/` and rebuild the worldserver.
3. Apply the world SQL:
   ```sh
   mysql -u root -p acore_world < modules/mod-zombie-outbreak/data/sql/db-world/zombie_outbreak_cure.sql
   ```
   This adds:
   - **NPC:** Apothecary Grimsby (entry 601100), with spawns in Stormwind and Orgrimmar.
   - **Quest:** "Replicate the Immunity" (30500), with its availability conditions.
   - **Shop:** his vendor list, which only sells the cure once it has been discovered.
   - **Items:** it repurposes unused items 2462 (Apothecary's Cure) and 5438 (Infected Sample). The
     client only shows icons and lets you use items it already knows, so the module doesn't add
     new item IDs.
4. Copy `conf/mod_zombie_outbreak.conf.dist` to `mod_zombie_outbreak.conf` in your config directory
   and adjust it.
5. Optional: give players the addon (see below).

## Commands

| Command | Who | What it does |
|---|---|---|
| `.outbreak` / `.outbreak info` | everyone | Phase, zone, time left, % of players and NPCs infected, infected in your zone |
| `.outbreak start [zoneId\|here]` | GM | Start an outbreak (random zone from `ZombieOutbreak.Zones` if none given) |
| `.outbreak end` | GM | End the spreading now, as if the timer ran out |
| `.outbreak stop` | GM | Hard stop: end the spreading and cure everyone |
| `.outbreak status` | GM | Detailed status: counts, zones reached, bots by role |
| `.outbreak infect` / `.outbreak cure [all]` | GM | Infect or cure your target (or everyone) |
| `.outbreak time <minutes>` | GM | Change the time left in the spreading phase |
| `.outbreak zones` | GM | List the configured start zones |
| `.outbreak debug [on\|off]` | GM | Log bites, leaps and bot decisions to the server log |
| `.outbreak schedule [run]` | GM | Show what the scheduler is waiting for, or run one check now (conditions and chance apply) |

## Configuration

Every feature can be switched off. `conf/mod_zombie_outbreak.conf.dist` documents every option. The
groups are:

| Group | What it controls |
|---|---|
| `Enable`, `Zones`, `DurationMinutes`, `Auras`, `Announce.*` | The event itself, start zones, length, visuals, world messages |
| `Bite.*`, `Feast.*`, `Groans.*`, `Chat.*` | Zombie skills and flavour |
| `Cure.*` | Quest, immunity, samples (from players and bots, optionally from NPCs), the throwable cure |
| `Npc.*`, `Proximity.*`, `MaxInfectedNpcs*` | Which NPCs can catch it, how it spreads, their AI, optional caps |
| `Schedule.*` | Automatic outbreaks (off by default) |
| `Bots.*`, `WakeBots*` | Bot hunting, the cure economy, keeping bots online and active |
| `Addon.*` | The status feed for the client addon |

## Client addon (optional)

`addon/ZombieOutbreak` is a small 3.3.5 addon. Players copy the folder into
`Interface/AddOns/`. While an outbreak is on, it shows a movable panel with:
- the phase, outbreak zone and time left
- the % of players and NPCs infected
- whether you or your zone are infected

It also shows a raid warning when you enter a zone with infected units.
`/outbreak show | hide | lock | unlock | reset` controls the panel. The server sends the data as
addon whispers (prefix `ZOMBIEOB`).

## Notes

- **Saved state:** infection is saved per character in `character_settings` (source
  `mod-zombie-outbreak`). The running event is saved in world states 30500–30505.
- **Not infectable:** Grimsby, bosses, pets and summons, critters, and anything inside dungeons,
  raids, battlegrounds or arenas.
- **Players who installed the addon earlier** may need to delete the client's `Cache` folder after
  you change the quest or items.

## License

[GNU AGPL v3](LICENSE). The patch in `patches/` modifies mod-playerbots, which is GPL v2 or later.
