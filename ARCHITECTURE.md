# Architecture

Proposed design, 2026-11-17. No implementation exists from this planning pass.
[MASTER-PLAN](docs/plan/MASTER-PLAN.md) owns scope, inventory, OPEN/OWN IDs and
performance gates. [Research notes](docs/formats/research-notes.md) own sourced game
facts. The structures below describe our engine, not recovered original structures.

## Module map

All engine and tool code is C11, built with CMake/Ninja and clang/gcc. SDL2 is the
approved platform dependency. Shared modules are plain C interfaces with explicit
ownership, lengths, error returns and allocation budgets; no native object-layout
serialization. There is no network module.

| Directory | Owns | Boundary |
|---|---|---|
| `src/core` | Stable IDs, checked arithmetic, memory budgets, clocks, RNG streams, hashes, logging and serialization primitives | No SDL dependency in deterministic utilities |
| `src/platform` | SDL2 window/device lifecycle, timing, OS paths/files | Produces events and capabilities, never world decisions |
| `src/input` | Device assignments, actions, context routing, command quantization | Maps physical devices to logical player IDs |
| `src/vfs` | Base/module mounts, normalized resource IDs and cache handles | Base data read-only; explicit deterministic override order |
| `src/fmt` | Checked readers/writers for documented formats | Untrusted bytes → validated descriptors; no implicit gameplay |
| `src/sim` | World/entities, combat/items/quests, script state, session/character state, camera/leash | Sole authority over gameplay mutation |
| `src/ai` | Navigation/perception/decision systems | Uses sim-owned state and deterministic schedules |
| `src/render` | Scene extraction, projection, material/depth/lighting, GLES2/software backends | Reads snapshots; does not feed timing or GPU results into sim |
| `src/ui` | Screen/focus graphs, text layout, player panels, editor widgets | Emits logical commands; no direct entity writes |
| `src/audio` | Bounded PCM queues, mixing, streamed music/voice/movie audio | Consumes presentation events outside sim |
| `src/editor` | Editable document, authoring transactions, validation, play-test launch | Shares format libraries, never edits live campaign state |

Planned executables: `revenant-port`, `revenant-editor`, and small C11 inspection or
installation helpers under `tools/`. Their names do not imply build targets exist
today. System/library additions require D-009 follow-up decisions before adoption.

## Runtime data flow

```mermaid
flowchart LR
  G[User-owned GOG data] --> V[Read-only VFS]
  M[Explicitly selected user module] --> V
  V --> F[Checked format readers]
  F --> W[Validated world and resources]
  D[SDL device events] --> I[Context and seat input mapping]
  I --> C[Tick-stamped commands]
  W --> S[Authoritative fixed-tick simulation]
  C --> S
  S --> P[Immutable presentation snapshots]
  P --> R[GLES2 or software renderer]
  P --> U[Per-player UI]
  S --> A[Audio and movie events]
  S --> H[Canonical state hash and save snapshot]
  U --> C
```

Reference resources resolve by stable ID, not host path or pointer. The importer
verifies the privately extracted installed tree and records required versus optional
files. User data defaults are proposed as `$XDG_DATA_HOME/revenant-port/` for game
data/modules/saves, `$XDG_CONFIG_HOME/revenant-port/` for settings and
`$XDG_CACHE_HOME/revenant-port/` for bounded derived caches. Respect standard fallbacks
when variables are absent. No game content enters this repository or release.

VFS normalizes separators and defines case behavior from probes, rejects traversal,
absolute paths and escaping symlinks, checks decompression totals and rejects ambiguous
names. Only an explicitly selected module and validated dependencies override base
resources. Mount order and content hashes are saved; caches are disposable and never
the sole copy of a user document. No scanning arbitrary directories for executable mods.

## Render paths

The scene contains geometry, image layers, animated actors, depth/occlusion information,
lighting/effects and UI draw data as required by independently verified format notes.
Do not flatten the game into an image-only renderer. The public evidence for 3D actors
is in research §4; exact projection, lighting and depth remain OPEN-004/015.

The accelerated path creates a GLES2 context through SDL2 and implements the needed
geometry/sprite shaders. SDL2's 2D renderer with the `opengles2` driver may be used for
a separate 2D presentation path, but is not the 3D engine. The software path uses a
C11 rasterizer with the same scene/material semantics, then uploads or blits its CPU
framebuffer through SDL2. Backend selection must work without a GPU; fallback retains
all required content. SDL's API distinction is documented by
[SDL_CreateRenderer](https://wiki.libsdl.org/SDL2/SDL_CreateRenderer).

Use 640×480 logical presentation initially, aspect-preserving scaling, common clipping
and deterministic world-to-view math for gameplay targeting/leash calculations. GPU
float interpolation is presentation-only. Reference image comparisons allow explicitly
measured rasterization tolerance; actor ordering, visible content and gameplay state
must agree. No enhanced lighting, HD assets or increased world visibility are approved.
Enforce [MASTER-PLAN §7](docs/plan/MASTER-PLAN.md#7-vim1s-budgets--acceptance-criteria)
for both backends, including software frame time and peak loading memory.

## Deterministic simulation

Tick phases are fixed: gather ordered commands → validate session actions → advance
scripts/AI → resolve gameplay/motion/collision → apply shared-screen constraints →
commit state/events → hash/snapshot. Collision and leash solving must be integrated
where constraints interact; a late visual clamp is insufficient. Establish precise
event precedence through behavioral probes rather than assuming this proposal matches
the original scheduler.

Start synthetic testing at 30 ticks/s; OPEN-016 determines the final timing contract.
The loop uses an integer time accumulator, bounded catch-up work and render skipping
under overload, **never skipped sim ticks or frame-dependent simulation**. Persistent
overload is a failed performance gate. Inputs are ordered by tick, player ID and
per-player sequence; simultaneous object transactions have defined tie-breaks.

Authoritative coordinates/calculations use bounded integer/fixed-point arithmetic,
explicit rounding and overflow checks. No native pointer order, unordered iteration,
unseeded random calls, wall clock, platform float behavior or worker completion order
in authoritative results. RNG streams have documented algorithms and saved state;
adding a cosmetic effect cannot consume combat randomness. Resource loading completes
at controlled barriers, not arbitrary mid-tick callbacks.

Canonical state serialization covers entities, inventory, quests, AI, script stacks,
timers, RNG, pending deterministic events, session rules, player identities and
camera/guard state. It excludes device handles, audio cursor, GPU state and interpolation.
Synthetic replays must hash identically across x86_64/ARM64, clang/gcc, both backends,
frame rates and save/reload boundaries. Vanilla uses replay machinery for internal
verification. D-015 also authorizes replay digests for local Endless challenges.

## Save strategy

Provide two boundaries: original-format compatibility adapters and an explicit
versioned native snapshot. Original session/character/SP behavior is an OPEN-007
obligation; adopting a native format does not waive import or export requirements.
Do not invent retail offsets or claim original save compatibility before OWN-2/3 and
FMT-8 establish it. Keep original files untouched and write exports to a new path.

Native snapshots use explicit byte order, field widths, length-delimited sections,
schema version, module/base hashes, tick/RNG state and integrity checks. No raw C
struct dumps or addresses. Reference IDs are checked on load; reject incompatible
versions/content with a usable explanation. Migrations are explicit and tested with
synthetic snapshots. Detect truncated, oversized and corrupt inputs before allocating.

Writes snapshot a tick boundary, stage in the destination filesystem, flush, validate
and atomically replace the selected save. Preserve the prior valid save until success.
Character export and full-session save are distinct transactions so one cannot discard
another player's world progress. Native saves include shared-screen state; physical
devices are reassigned locally on load. Cross-architecture load must reproduce the
pre-save canonical hash.

## Local multiplayer state

A session owns its module, rule configuration, logical players, characters, shared
world and host authority. Up to four seats is the sourced starting baseline, pending
OWN-3; roster and duplicate selection follow the observed original. Devices belong
to seats, seats bind to logical players, and players control entity IDs. One keyboard/
mouse pair and multiple controllers can feed one command stream without a transport.

Camera owner, host and focused UI seat are separate state. Camera changes and guard
decisions are tick events. The guard constrains the **projected actor envelope** to
an inset logical-screen rectangle and intersects that with collision space. Camera
movement must keep all players visible without moving them through obstacles. The
complete math, handoff and transition policy is in MASTER-PLAN §5; maintain that one
policy rather than a second divergent implementation description here.

Shared-screen feasibility can conflict with original independent travel/respawn.
OPEN-019 is a release blocker until probes establish a valid policy or the owner
explicitly approves a concrete exception. Do not silently add teleport catch-up,
remove a mode or change resurrection. Per-player UI preserves all verified access
and information; device disconnection never auto-creates an AI participant.

## Editor document and engine integration

The editor document contains module metadata, level/sector IDs, geometry references,
placements/transforms, collision/depth data, entity properties, script/trigger
relationships, lights, spawns and transitions. This is a semantic model over the
original documented format; it does not assert any original struct layout. Resource
references resolve against the user's base data. Unknown records are retained only
when their round-trip preservation is independently verified.

Authoring transactions support validation and undo/redo. Writers check referential
integrity and representability in the selected original format/version. An unsupported
edit fails explicitly before writing. Saving must preserve untouched data and atomic
recovery; merely reopening with our own reader is insufficient evidence of correct
output. Compare semantic invariants and, privately, original-editor/game acceptance.

Play-test creates a validated immutable snapshot and separate session/save namespace,
then launches the same engine with a known seed. Returning from a test does not mutate
the document. Export packages contain mod-authored changes and dependency references,
not copied base assets. The engine's module-selection path runs the same validators
as the editor. First-class editor release requires the create → edit → save → reopen
→ play → session-save/reload workflow, input reachability and VIM1S measurements.

## Audio, video and concurrency

Sim emits ordered semantic events; audio owns a bounded mixer queue and performs no
allocation or blocking I/O in the callback. Streaming/decode work stays outside sim.
Movie playback can block gameplay only where the reference does; decoder clock drift
cannot alter gameplay RNG or timers. Exact codecs and music mapping remain OPEN-008/009;
no codec dependency is approved by this architecture. All original media remains a
release requirement even if a decoder is dynamically loaded.

Workers may decode resources or prepare presentation data, with explicit memory
limits and stable publication barriers. They cannot mutate sim state. One repo/one
agent applies to development; no parallel writers are part of this plan.

## Optional Endless Mode (L6, D-015)

Vanilla 1.22L is the default ruleset, with its existing state hashes and save
behavior. Endless requires both `Modules/Endless.rvm` and an explicit ruleset flag.
Keep the C11 hooks mode-gated and small. `src/sim` owns rules and floor assembly,
`src/ai` applies pack modifiers, `src/fmt` validates definitions and persistence,
`src/render` draws optional GLES2/software overlays, and `src/ui` handles selection,
controller navigation and menus-only touch. The shared-screen leash stays active
for local multiplayer.

Versioned atomic `endless_chr`, `endless_stash_sc`, `endless_stash_hc` and `endless_session` sidecars use
a separate save namespace. Read-only vanilla `.chr` import is exclusive to
standard Softcore Endless. Standard Hardcore characters start fresh at level 1.
Creating a standard Endless character (Softcore or Hardcore) or performing a
read-only Softcore vanilla `.chr` import initializes `endless_chr` with Normal
unlocked and Nightmare and Hell locked until earned through campaign completion
as specified in Endless Mode §1.
`endless_session` pins `sim_compat_version` (deterministic simulation, rules,
stitcher and RNG schema compatibility) alongside the resolved content-hash
manifest. The manifest includes the base data manifest hash, the
`Modules/Endless.rvm` hash, ordered hashes of mounted Endless definition packs
and editor room and boss template pools, ranked challenge preset definitions
when mounted or used, and resolved per-seat ranked starting-state snapshot hashes.
Session load, resume and offline replay verification require the pinned version
to match the running engine and the full ordered manifest to match the current
mounts and resolved challenge content. Reject mismatches with explicit diagnostics.
Every load or resume re-runs live seat admission against current `endless_chr`
or isolated challenge character records, including each Hardcore character's
current permanent-death flag.
Linked sidecar updates commit together or recover the previous consistent state.
In standard Endless, current `endless_chr` owns carried inventory, equipment,
currency and progression across session loads. Shared Stash transfers and
Misthaven Altar transactions, including 3-Key activation, atomically commit
participating `endless_chr` sidecars and the mode's `endless_stash_*` when stash
items or currency are touched. Portal and world changes also follow the
session-ledger commit below.
Stash updates advance a per-mode `stash_tx_seq` mirrored on affected characters
and validated against the stash ledger on load or resume.
Ranked challenges disable Account Shared Stash. Their Altar and 3-Key activation
use only carried challenge-character inventory and atomically commit only the
isolated character record and session state, including portal changes, without
reading or writing standard `endless_chr` or `endless_stash_*` sidecars.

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

The engine gives ranked challenges one forward-only save slot with no manual
branching, multiple slots or UI reload of older checkpoints. Before advancing
tick 0 on start or any tick on resume, atomically persist `in_progress = true`
in the local offline challenge ledger. Clear it only in a clean save-and-exit
or challenge-end commit, atomically with advancing `save_seq`. If the ranked save
slot is missing, unreadable or corrupt, abort resume with an explicit diagnostic
and mark any orphaned ledger entry closed and disqualified. Continuation requires
a valid checkpoint. If the slot is valid and readable but its ledger entry is
missing, its `save_seq` is rewound or otherwise mismatched, or `in_progress`
is still true on load or resume, record permanent
ranked leaderboard disqualification in the local offline challenge ledger and
allow continuation only as an unranked local run.

Every ranked declaration and local leaderboard bucket key includes
`objective_type`, the applicable `target_floor` or `tick_limit`, and a
deterministic `ranking_metric`. Rank `campaign_clear` (the declared
`starting_tier` campaign), `uber_clear` (the 3-Key Uber Boss Circuit), and
`abyssal_race` (the declared Abyssal Labyrinth `target_floor`) by fewest
simulation ticks among verified completions. Permanent Hardcore all-seats
lockout is a terminal challenge-end commit for all four objectives. Atomically
set `in_progress = false`, advance `save_seq`, and persist the final death
flags and corresponding Hall of the Fallen entries. Lockout before objective
completion produces a `failed` attempt in each of the three completion
objectives and makes it ineligible for their ranked leaderboards.

End `abyssal_timed` at the declared Abyssal Labyrinth `tick_limit` or score it
early from the verified trace through the lockout tick. Rank by
`(cleared_floors DESC, combined_party_xp DESC, milestone_tick ASC)`.
`cleared_floors` is a nonnegative integer, with 0 if no floor was cleared
before the deadline or lockout. `combined_party_xp` is the nonnegative
deterministic XP earned during the challenge across all participating seats,
subject to each seat's level-99 XP cap. `milestone_tick` is the first
simulation tick that reached the final `cleared_floors` value, or 0 for zero
clears. Equal tuples tie in rank. Order tied entries for local display by
canonical replay digest, then by entry sequence.

Ranked verification checks the seed, ruleset, manifest, `sim_compat_version`
and input-to-digest integrity while replaying one continuous deterministic
trace from tick 0 (`starting_state_hash`) to the actual terminal tick
(objective completion, `tick_limit`, or permanent Hardcore all-seats lockout
for any of the four objectives). Derive both replay validity and any ranking score strictly
from that verified trace.
Under D-004 (zero network stack), local leaderboards and the `in_progress`, `save_seq`,
`stash_tx_seq` and `world_claim_seq` checks use local trust-based deterministic
records for in-engine save/load behavior on one host. They cannot prevent or
detect out-of-band OS filesystem restores that roll back saves and ledgers together.
Vanilla `.chr` and `.sav` remain byte-compatible.

Stitch deterministic sector grids at floor load from the saved seed, modifiers and
validated editor-authored templates. Publish the grid after connector, collision,
navigation and leash checks. Stream through the existing VFS within the 64 MiB
VIM1S texture/resource cache. See [ENDLESS-MODE](docs/plan/ENDLESS-MODE.md).
