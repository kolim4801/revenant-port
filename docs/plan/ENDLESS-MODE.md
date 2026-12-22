# Milestone L6 — Optional Endless Mode

Specification baseline **2026-11-27**, owner-approved under [D-015](../../DECISIONS.md).
This clean-room design applies to a strictly opt-in ruleset after vanilla 1.22L
parity ships. The [Master Plan](MASTER-PLAN.md) owns the feature inventory and the
[Roadmap](../../ROADMAP.md) owns dispatches and acceptance gates.

## 0. Governance, Isolation & Non-Negotiables

Activation requires `Modules/Endless.rvm` and an explicit Endless ruleset toggle
at session creation or load. Vanilla 1.22L remains the default for L0–L5, with
identical rules, canonical state hashes and vanilla saves. Endless definitions,
progression and presentation apply only to an Endless session. Follow the
[clean-room policy](../../LEGAL.md) and the [module archive notes](../formats/archives.md).

Endless reuses the owner's installed `.i3d`, `.i2d`, tilesets and audio, with
lightweight palette, tint and outline overlays in GLES2 and software. The release
redistributes zero original assets and ships zero new art or audio assets. Aim
for roughly 90% clean-room `.rvm` module content, `.def` tables and room chunks
authored in `revenant-editor` (F-032, F-043), and roughly 10% mode-gated C11 hooks.

Zero network stack (D-004). All local seats share one screen with the mandatory
camera leash (F-042) and no split screen. Every Endless screen supports controller
navigation (F-039). Touch is confined to menus (F-040), and mouse/keyboard remains
the reference. The simulation uses fixed ticks and explicitly seeded `splitmix64`
streams (D-010). Khadas VIM1S limits in D-007 and
[Master Plan §7](MASTER-PLAN.md#7-vim1s-budgets--acceptance-criteria) apply throughout.

## 1. Ascension Difficulty Tiers & Rotating Surges (F-044)

Creating a standard Endless character (Softcore or Hardcore) or performing a
read-only Softcore vanilla `.chr` import initializes `endless_chr` with Normal
unlocked and Nightmare and Hell locked until earned through campaign completion.
Campaign completion unlocks the next Ascension tier in order, Normal → Nightmare
→ Hell. In standard Endless sessions, every active participating character must
hold the session tier unlock in its own `endless_chr` sidecar and match the
session's Softcore or Hardcore mode. Refuse admission to any seat that fails
either check. Ranked seeded challenges use the isolated admission rules in §5.
Completing a tier's campaign unlocks the next Ascension tier atomically for all
active, living participating characters in that session. Any eligible living
Endless character who still lacks the unlock, including one who temporarily sat
out, can earn it later by defeating that tier's final campaign boss while active
and living in a fresh session instance (new world or rerolled seed) or in a
repeatable tier-boss encounter on that tier.

Softcore Endless can carry an existing vanilla `.chr` forward through a
read-only import using the character/session split
(`Save/Chars/` versus `Save/Single/` and `Save/Multi/`). Keep each tier's world
progress independent from character progression. Use the Endless character sidecar
for tier unlocks and any progression beyond the vanilla character format. See the
[save and character notes](../formats/saves-characters.md).

Higher tiers raise monster HP, damage and aggression, apply player resistance
penalties and raise item-level (`ilvl`) ceilings. Roll Champion and Unique enemy
packs deterministically from the world seed and encounter identity. The modifier
pool includes Extra Fast, Elemental/Aura Enchanted, Mana Burn, Stone Skin,
Guard-Breaker and Teleporting. Teleports must satisfy collision and the shared-screen
constraints before they resolve.

Rotating Surges (Terror Zones) elevate one Ahkuilon area at a time. The pool covers
`forest`, `ruins`, `cave`, `dungeon`, `labyrinth`, `keep`, `tower`, `arakna` and the
`Deathmatch1` through `Deathmatch6` wave gauntlets. A Surge raises the encounter
level to `max_party_level + 2..5`, using the highest active party level and a
seeded bonus from two through five. Derive the rotation from the seed and saved
simulation progression. At world setup, players can keep or deterministically
reroll the 64-bit world seed. Persist the selected seed and reroll state.

## 2. Deep Itemization, Talisman-Words & Transmutation (F-045)

Define the rarity ladder in `.def` data. Use the
[script and definition notes](../formats/scripts.md) for the format boundary.

| Rarity | Color | Properties |
|---|---|---|
| Normal | White | Base item properties |
| Magic | Blue | 1–2 seeded affixes |
| Rare | Yellow | 3–6 seeded affixes |
| Sets | Green | Themed pieces and set bonuses for Locke, Navarro, Morganna, Bayne and Ahkuilon |
| Uniques / Relics | Gold | Build-defining effects |

Revenant-native affixes modify combo timing windows, add area damage, leech or
nova procs to finishers, restore mana or counter with a spell on a perfect block,
trigger a spell on the third combo hit, grant `+Talisman Mastery`, shorten
spell-weave recovery or grant free talisman charges. Qualifying events resolve in
the fixed-tick combat order and draw from the seeded gameplay streams.

Socketed bases have one to four sockets. Talisman drops ascend through Cracked,
Pure, Ancient and Primordial. A Talisman-Word activates when the base item type
matches and its socket contents exactly match the recipe's ordered sequence.

The Misthaven Transmutation Altar supports three-to-one talisman tier upgrades,
rare affix rerolls, socket punching and targeted archetype crafts. Validate all
inputs, costs and output capacity before consuming ingredients. In standard
Endless, the Account Shared Stash is local to the account and partitioned by the
character's immutable mode.
Living characters access only their mode's versioned atomic stash sidecar
(`endless_stash_sc` or `endless_stash_hc`). Items and currency never transfer
between modes. Commit stash transfers and Altar transactions, including 3-Key
activation, through the standard atomic commit in §6. Ranked challenges use only
carried challenge-character inventory for Altar transactions and 3-Key activation
and commit within the isolated challenge save scope (§§5–6).
Vanilla `.chr` and `.sav` retain their existing formats and contents.

## 3. Seeded Endless Dungeons ("The Abyssal Labyrinth") & Uber Circuit (F-046)

At floor load, a deterministic C11 Modular Sector Stitcher assembles valid `MAP`
sector grids from clean-room room and corridor templates authored in `revenant-editor`.
Templates use the installed Cave, Dungeon, Labyrinth, Ruins, Keep, Tower and Arakna
tilesets. Try at most `K = 8` stitched layouts in order, deriving each attempt's
seed from `(world_seed, floor_depth, attempt_index)` with indices 0 through 7.
Apply the saved Waystone modifiers and validated template pool to each attempt.
Use the pool order pinned by the resolved content-hash manifest in
`endless_session` (§6) to regenerate floors bit-exactly after reload.
On validation failure, advance to the next attempt. If all eight fail, select
the tileset's designated single-anchor fallback floor deterministically. Each
tileset must provide a prevalidated fallback. Validate every candidate, including
the fallback at load, for valid connectors and collision geometry, a collision-free
entrance spawn for up to four active seats inside the shared-screen leash, and a
navigable route from the entrance through the Floor Guardian spawn and arena to
the floor exit with four-seat shared-screen leash clearance. Spawn the Guardian
on a validated reachable tile and place its deeper Waystone and all other loot
on validated reachable tiles along or accessible from that route.
If fallback validation fails, including for corrupt custom content, abort the
transition before mutating session state. Keep the current floor and saved
checkpoint playable, with Waystones and gameplay RNG state intact. Publish only
a validated floor. Bound assembly and validation work per attempt and reserve
time for the fallback and safe abort within the shared 5 s load ceiling. The
under-500 ms generation target covers all attempts and fallback combined.
Stream sectors and resources through
the existing VFS within the 64 MiB texture/resource cache. See the
[map and sector notes](../formats/maps.md).

Waystones govern access to deeper floors. There is no fixed final story floor.
Monster-level and stat scaling use checked saturating integer arithmetic with
ceilings calibrated under OPEN-023 so arbitrarily deep runs cannot overflow.
Cursed lighting, haste and extra-elites modifiers can increase
danger in exchange for higher Magic Find and higher talisman drop tiers. Floor
Guardians drop deeper Waystones, talismans and Relic Keys.

Hell campaign bosses and Floor Guardians supply the three Relic Keys for the 3-Key
Uber Boss Circuit. At the Misthaven Altar, validate the full deterministic circuit
layout before consuming any keys. Require a collision-free entrance spawn for
up to four active seats inside the shared-screen leash and a navigable route
with four-seat leash clearance from that spawn through every boss arena, boss
spawn, encounter trigger and intra-circuit transition. Verify that the Soulstone
Charm and other reward placements are reachable and that players can reach and
use the return portal or exit to Misthaven. If any check fails, abort with all
three keys and session state intact. In standard Endless, consume all three
keys and open the Uber Portal in the same atomic commit that advances
`world_claim_seq` in `endless_session` and in the global Endless session
ledger entry keyed by `session_id`. Include participating `endless_chr`
sidecars and `endless_stash_*` when touched. The §6 ledger match is required on
load or resume regardless of roster, so a rolled-back checkpoint cannot erase
the opened portal while the keys remain spent. Ranked activation uses the
isolated transaction in §6. Reuse installed boss and
arena maps for multi-boss encounters. Clearing
the circuit awards the unique Soulstone Charm with `+all skills`, `+resistances`
and a passive aura.

## 4. Extended Progression & Buildcraft to Level 99 (F-047)

Preserve vanilla leveling pace through level 30. From 30 to 99, apply an
exponential Diablo II-style XP curve in Endless. Level 99 is the hard Endless
character-level cap. On reaching it, saturate XP at the level-99 threshold using
checked arithmetic, persist the capped value deterministically and stop further
level-ups. Abyssal Labyrinth depth progression, gear and Talisman-Word crafting,
and Mastery respecs remain endlessly replayable. Per-archetype Mastery Trees for
Locke, Navarro, Morganna and Bayne build on skill-improves-with-use progression.
Tree paths cover Finisher/Bleed Duelist, Shield-Counter Bruiser, Spellsword
Combo-Weaver, Elemental Chain-Caster and Summoner.

Award one free Respec Token per unlocked difficulty tier. Additional tokens can
drop from repeatable boss encounters. Respecs reallocate Endless Mastery choices
while preserving skill proficiency earned through use.

## 5. Couch-Coop Scaling, Hardcore & Offline Seeded Challenges (F-048)

Dynamic `/players N` scaling adjusts enemy HP, XP and `no-drop` rates. Couch coop
automatically uses the active seat count from one to four. Solo sessions may set
`/players 1..8`. Apply scaling changes at deterministic session boundaries and
record them in the replay input.

Set an immutable Hardcore flag in `endless_chr` at character creation or
read-only Softcore vanilla `.chr` import. Both modes' standard character
creation and read-only Softcore import initialize `endless_chr` with Normal
unlocked and Nightmare and Hell locked until earned through §1 campaign completion.
Standard Hardcore Endless characters start fresh at level 1.
Softcore and Hardcore progression are
strictly separate. Hardcore sessions admit only living Hardcore Endless
characters, and Softcore sessions admit only Softcore Endless characters.
In standard sessions, each active seat must also individually hold the session
tier unlock in its `endless_chr` sidecar (§1).
On Hardcore death, immediately persist the permanent-death flag in the
authoritative character record (`endless_chr` or the isolated challenge character
record) in one atomic transaction with the local Hall of the Fallen entry and any
permitted coop corpse-loot transfer. The optional corpse-loot rule may transfer
only carried items to eligible living Hardcore party members. Loading an earlier
checkpoint preserves the permanent lockout.

Offline seeded challenges use a declared seed and ruleset with replay digests
built on the L0–L5 determinism foundation. Ranked challenges run in an isolated
challenge session and save scope. They never write permanent Ascension unlocks,
characters or items back to normal `endless_chr` or `endless_stash_*` sidecars.
Declare the `entry_policy` as either `fresh_ssf` or `preset_id`. The default
`fresh_ssf` starts each seat with a brand-new level-1 Endless character and
default starting gear.
The `preset_id` policy uses a ranked challenge preset pinned in the resolved
content-hash manifest (§6). Declare
`starting_tier` as Normal, Nightmare or Hell. `fresh_ssf` defaults to Normal.
For either entry policy, the declared tier grants temporary access exclusively
within the isolated challenge session. Disable Account Shared Stash for the
entire ranked run and prohibit mid-run character imports, seat swaps and external
stash access. The Misthaven Altar and 3-Key activation use only carried
challenge-character inventory and the isolated commit in §6. Every ranked entry
in a bucket must start with bit-identical character state for each corresponding seat, with
zero hidden gear, skill or stash advantage. Seeded sessions using `open_import`
or enabling Account Shared Stash are strictly unranked local personal runs and
follow the standard mode and tier admission rules in §1.

Every ranked challenge declaration specifies an explicit `objective_type`,
the applicable end parameter (`target_floor` or `tick_limit`), and a
deterministic `ranking_metric`:

| `objective_type` | End condition | `ranking_metric` |
| --- | --- | --- |
| `campaign_clear` | Complete the campaign for the declared `starting_tier`, or end as `failed` on permanent Hardcore all-seats lockout before completion. | Fewest simulation ticks among verified completions. |
| `uber_clear` | Complete the 3-Key Uber Boss Circuit, or end as `failed` on permanent Hardcore all-seats lockout before completion. | Fewest simulation ticks among verified completions. |
| `abyssal_race` | Clear the declared `target_floor` in the Abyssal Labyrinth, or end as `failed` on permanent Hardcore all-seats lockout before completion. | Fewest simulation ticks among verified completions. |
| `abyssal_timed` | Reach the declared `tick_limit` in the Abyssal Labyrinth, or end early as a scorable attempt on permanent Hardcore all-seats lockout. | `(cleared_floors DESC, combined_party_xp DESC, milestone_tick ASC)` |

For `abyssal_timed`, `cleared_floors` is a nonnegative integer and is 0 if no
floor was cleared before `tick_limit` or permanent Hardcore all-seats lockout.
`combined_party_xp` is the nonnegative total deterministic XP earned during
the challenge across all participating seats, subject to each seat's level-99
XP cap. `milestone_tick` is the simulation tick when `cleared_floors` first
reached its final value, with `milestone_tick = 0` when `cleared_floors = 0`.
Equal tuples tie in rank. Order tied entries for local display by canonical
replay digest, then by entry sequence.

The engine enforces forward-only single-slot persistence and the ranked
session crash lock (§6), with no manual save branching, multiple checkpoint
slots or UI reload of older checkpoints. Ranked leaderboard verification replays
one continuous deterministic trace from tick 0 (`starting_state_hash`) to the
actual terminal tick (objective completion, `tick_limit`, or permanent
Hardcore all-seats lockout for any of the four objectives). On all-seats
lockout, the terminal challenge-end commit sets `in_progress = false`,
advances `save_seq`, and records the Hall of the Fallen entries for deaths
at that tick (§6). Only verified objective completions qualify for the three
completion leaderboards. An early `abyssal_timed` attempt is scored from the
verified trace through the lockout tick. Verification checks the seed, ruleset,
resolved content-hash manifest, `sim_compat_version` and input-to-digest
integrity, and derives both replay validity and the ranking score strictly from
that verified trace.

Key each ranked local leaderboard bucket by
the complete declared configuration, including `objective_type`, the applicable
`target_floor` or `tick_limit`, `ranking_metric`, `challenge_seed`, `starting_tier`,
Hardcore or Softcore mode, Waystone and other ruleset flags, participant
archetypes, `entry_policy`, `preset_id` when used, the resolved
`starting_state_hash`, all other declared starting-state fields,
`sim_compat_version` and the full ordered resolved content-hash manifest (§6).
For either `fresh_ssf` or `preset_id`, compute `starting_state_hash` over the exact
resolved initial character state in seat order, including each seat's archetype,
initial stats, skills, Masteries, equipment and starting level.
Include the active seat count and the solo `/players N` setting when applicable.
If the challenge permits scaling
changes, include their declared values and boundaries in the ranking key so
runs with different scaling or difficulty settings never share a bucket. Replay
verification and ranking operate entirely offline.

Use the F-032 module-selection path and F-043 editor workflow for custom room
chunks, boss arenas and affix, Unique and Talisman-Word `.def` packs. Validate
dependencies, connector compatibility, definition references and deterministic pool
ordering before play. Packages reference owner-installed resources and contain
only clean-room additions.

## 6. Architecture, Persistence Isolation, VIM1S Budgets & Open Calibration

Keep C11 hooks behind the Endless ruleset in `src/sim` for authoritative rules
and floor-load stitching, `src/ai` for encounter modifiers, `src/fmt` for validated
definitions and sidecars, `src/render` for overlays and `src/ui` for selection and
local menus. Reuse the existing engine boundaries. See [Architecture](../../ARCHITECTURE.md).

Keep versioned atomic `endless_chr`, `endless_stash_sc`, `endless_stash_hc` and
`endless_session` sidecars in an Endless-only save namespace. Allow read-only
vanilla `.chr` import only for standard Softcore Endless. Create standard Hardcore Endless
characters fresh at level 1. Creating a standard Endless character (Softcore or
Hardcore) or performing a read-only Softcore vanilla `.chr` import initializes
`endless_chr` with Normal unlocked and Nightmare and Hell locked until earned
through §1 campaign completion. In standard Endless, each character's current
`endless_chr` is authoritative for carried inventory, equipment, currency and
progression, including individual Ascension tier unlocks. It also records the
immutable Hardcore flag and permanent death status. For standard sessions,
validate each active seat's mode and tier unlock before admission and publish
shared tier awards atomically as specified
in §1. Use the isolated challenge save scope in §5 for ranked sessions.
On every standard or isolated ranked session load or resume, re-run live
admission for each participating seat against its current authoritative character
record (`endless_chr` or the isolated challenge's current character record).
Before restoring a seat, recheck its current permanent-death flag, immutable
Softcore or Hardcore mode and, for standard sessions, individual Ascension tier
unlock. Refuse to restore a Hardcore character currently marked permanently dead
even if the checkpoint recorded that character as alive. In multi-seat standard
Hardcore sessions, dead seats stay locked out and only eligible living Hardcore
seats may continue. Refuse resume if none remain. In ranked Hardcore challenges,
dead seats stay locked out for the run, with replacements and checkpoint
resurrection prohibited.

In standard Endless, store shared inventory and currency in the corresponding
mode's stash sidecar. Stash transfers and Altar transactions atomically commit
the participating `endless_chr` sidecars and the mode's `endless_stash_*`
sidecar when stash items or currency are touched. Transactions that change
portal or world state also follow the session-ledger commit below. Recover
interrupted transactions without consuming or duplicating items. Each commit
that touches the stash advances a monotonic per-mode `stash_tx_seq` recorded in
`endless_stash_*` and mirrored on each affected `endless_chr`. On load or resume,
validate each character's sequence
against its latest transaction in the stash ledger so stale character copies
cannot co-load with newer stash state to duplicate deposits or resurrect consumed
items. Unrelated stash transactions do not advance a character's mirrored sequence.

In isolated ranked challenges, the Misthaven Altar and 3-Key activation operate
strictly on carried challenge-character inventory. With Account Shared Stash
disabled, atomically commit only the isolated challenge character record and
isolated challenge session state, including portal changes. These transactions
never read or write standard `endless_chr` or `endless_stash_*` sidecars.

Before advancing tick 0 on ranked challenge start or any tick on ranked resume,
atomically persist `in_progress = true` in the local offline challenge ledger.
When committing a ranked checkpoint, atomically replace the single authoritative
save slot and advance the run's monotonic `save_seq` in that ledger outside the
save file. Clear `in_progress` to `false` only in a clean save-and-exit commit
or a challenge-end commit, atomically with advancing `save_seq`. Other
checkpoints leave `in_progress` set.
Permanent Hardcore all-seats lockout is a terminal challenge-end commit for
all four objectives. Atomically set `in_progress = false`, advance `save_seq`,
and persist the final death flags and corresponding Hall of the Fallen entries
in that commit. Before objective completion, record `campaign_clear`,
`uber_clear`, and `abyssal_race` as `failed` and exclude them from ranked
completion leaderboards. Before `tick_limit`, close `abyssal_timed` as a
scorable attempt using the verified trace through the lockout tick (§5).
If the ranked save slot is missing, unreadable or corrupt, abort resume with an
explicit diagnostic and mark any orphaned ledger entry closed and disqualified.
Continuation requires a valid checkpoint. If the slot is valid and readable
but its ledger entry is missing or its `save_seq` is rewound or otherwise
mismatched, record permanent ranked leaderboard disqualification in the local
offline challenge ledger and allow continuation only as an unranked local run.
If `in_progress` is still `true` on a subsequent load or resume after a crash,
power loss or forced termination, permanently disqualify the run in the ledger
before allowing any continuation. A valid checkpoint can then continue only as
an unranked local run.

The offline local-trust boundary (D-004, zero network stack) applies to local
leaderboards and the local `in_progress`, `save_seq`, `stash_tx_seq` and `world_claim_seq`
checks. These are local trust-based deterministic records that govern in-engine
save/load behavior on a single host. They cannot prevent or detect out-of-band
OS filesystem restores that roll back both the save files and local ledgers together.

The global Endless session ledger holds the authoritative latest monotonic
`world_claim_seq` keyed by `session_id`. Atomically create each standard
`endless_session` and its ledger entry with a unique `session_id` and
`world_claim_seq = 0`, including when explicitly starting a fresh run or
rerolling the world seed.

Every standard world-state mutation coupled with character or stash state
advances `world_claim_seq` in one atomic commit of the Endless session ledger,
`endless_session`, participating `endless_chr` sidecars and `endless_stash_*`
when touched. This covers boss kills, Floor Guardian and Uber clears, quest and
Ascension tier unlocks, persistent reward and loot claims, Waystone consumption
and floor transitions, Misthaven Altar and 3-Key Uber Portal activation, and
any other portal or world-state mutation.

On every standard load or resume, require `endless_session.world_claim_seq`
to match the latest ledger value for its `session_id` regardless of which
eligible characters are seated. Reject missing ledger entries and any
sequence mismatch so a roster swap or a rolled-back checkpoint cannot reopen
paid claims or erase an opened Uber Portal while keys or items remain spent.

`endless_session` stores world, floor, seed and quest state, including RNG state,
rule flags and floor hashes. On load or resume it never overwrites or rewinds
carried inventory, equipment, currency or progression from the current
`endless_chr` using an older session checkpoint. Pin
`sim_compat_version` (the compatibility version for deterministic simulation,
rules, stitcher and RNG schema) alongside the complete resolved content-hash
manifest in `endless_session`. Pin the base data manifest hash,
the `Modules/Endless.rvm` hash and the ordered content hashes of every mounted
Endless `.def` pack, editor room and boss template pool, and ranked challenge
preset definition that is mounted or used. Include the resolved per-seat
starting-state snapshot hashes in seat order for ranked challenges, covering
archetype, initial stats, skills, Masteries, equipment and starting level.
Keep mounted entries in resolved mount order.
On session load or resume and during offline replay verification, require the
pinned `sim_compat_version` to match the running engine and the full ordered
content-hash manifest to match the current mounts, any selected ranked preset
definition and the resolved starting-state snapshots. Resolve those snapshots
from the current challenge configuration and content. Editing a preset under the
same `preset_id` changes its definition hash and therefore the full manifest hash
and leaderboard bucket key, keeping scores separate and rejecting resume with
the edited preset. Reject a version mismatch with
a diagnostic reporting the pinned and running versions. Reject a manifest mismatch
with a diagnostic identifying differing, missing, extra or reordered content.
Also validate mode compatibility and integrity on load or resume. This keeps
regenerated floors, loot tables and replay digests bit-exact across reloads.
Publish linked updates as a single recoverable transaction so an interrupted
write leaves a consistent prior state. Vanilla `.chr` and `.sav` remain byte-compatible.
Verify that a module present with the toggle off leaves vanilla hashes and saves
identical to a run without the module.

Apply all Master Plan §7 budgets. The floor generation target is under 500 ms with
a hard ceiling of 5 s, within the same 5 s request-to-controllable-scene limit.
The texture/resource cache stays at or below 64 MiB. Gameplay RSS stays at or below
192 MiB steady and 384 MiB peak. Dense four-seat elite combat, including simulation,
AI, scripts, affixes and the leash, must stay at or below 8 ms/tick p95 and 12 ms/tick
p99. Measure first under the cgroup-limited ARM64 proxy and retest both renderer
paths on a real VIM1S under OWN-5 for L6 acceptance.

- **OPEN-023** tracks Endless stat, XP, drop, resistance and combo/talisman affix
  calibration against the vanilla formulas established by OWN-2.
- **OPEN-024** tracks the sector-stitcher connector grammar, collision/navigation
  validation and feasibility of the four-seat shared-screen leash in stitched rooms.
