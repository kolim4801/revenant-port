# revenant-port — Master Plan

Bootstrap baseline, **2026-11-17**. Planning and web survey only; no engine or format
implementation is claimed. Binding policy: [AGENTS](../../AGENTS.md),
[LEGAL](../../LEGAL.md), [decisions](../../DECISIONS.md).

## 0. Scope and evidence rules

Build a new **C11/SDL2 engine for Linux x86_64 and ARM64**, with Khadas VIM1S as the
minimum target. Preserve all features/content of the owner's GOG edition, subject
to the explicit transport replacement: **local couch multiplayer only, no network
stack** (D-004). D-003 approves controller access to every screen, menus-only
touch, one shared multiplayer screen with an invisible boundary guard, and a
first-class map editor. Mouse/keyboard is the reference. “Couch coop” includes all
verified original multiplayer rule sets, including adversarial play.

D-015 (owner-approved **2026-11-27**) authorizes strictly opt-in, post-parity
[Endless Mode](ENDLESS-MODE.md) at L6. Vanilla 1.22L parity (L0–L5) retains its
original content and balance, default ruleset, state hashes and save compatibility.
Additions outside D-003 and D-015 require a prior owner decision. The shared-screen
and graphical parity constraints continue to apply.

The [research notes](../formats/research-notes.md) hold web facts and source URLs.
Source IDs below refer to that register. **W** = web-supported feature family;
**Q** = a required investigation, not a claim that the original has the feature;
**A** = owner-authorized addition. No W row is owner-copy verified yet. Proposals
below are our design, not descriptions of original internals.

## 1. Game, edition and exhaustive parity inventory

### 1.1 Identity and baseline

Developer, publisher and catalogue rights attribution are sourced in
[research §1](../formats/research-notes.md#1-identity-rights-notice-and-gog-edition).
The root-document attribution discrepancy is **OPEN-001**; this plan does not alter
those files. Owner possession is confirmed. **OWN-1: extract + manifest the GOG
copy** is the first data-dependent task; installer version and exact installed
content remain **OPEN-002**.

Full feature parity is the requirement, but an exact named content census cannot
honestly be completed from a web survey. The tables below are an exhaustive
**coverage checklist**, with unknown lists explicitly tracked. L1 must expand each
aggregate into named records from the installed data/manual and observed screens.
An unexpanded aggregate cannot pass L5. Do not treat advertised advancement levels
as a world-level count, or a viewer's asset count as a playable roster.

### 1.2 Gameplay and content coverage

All rows are **planned**, except Q rows whose existence/scope is **open**. “Probe”
means a reproducible owner-copy observation plus an implementation acceptance check.

| ID | Coverage obligation / investigation | Evidence | Delivery and completion evidence |
|---|---|---|---|
| F-001 | Campaign from new game through every reachable ending; main story and optional branches | W: research §4, S02/S18 | L3/L5; complete walkthrough and quest-state census, OPEN-011 |
| F-002 | Every world area, interior, floor, transition and campaign/module variant | W: S12/S18; exact census Q | L1 census, L3 load all; reachability and transition probes |
| F-003 | Locke's complete player behavior and progression | W: S03/S16 | L2 basics, L3 full; attribute and advancement probes |
| F-004 | All NPCs, enemies, bosses, factions, encounter and spawn variants | W: S02/S18; roster Q | L3; named roster, animation/behavior coverage, OPEN-011 |
| F-005 | All dialogue, choices, services, quest conditions and scripted sequences | W: S18 | L3/L4; branch coverage without publishing dialogue text |
| F-006 | Mouse movement, direct movement, facing, targeting and interaction | W: S16; exact semantics Q | L2; keyboard/mouse timing and selection probes |
| F-007 | Camera projection, following, occlusion, scrolling and any supported camera controls | W: S03; control census Q | L2/L4; reference scene comparisons, OPEN-015 |
| F-008 | Combat entry/exit, basic attacks, combinations, training and finishers | W: S03 | L2/L3; every move and required timing window |
| F-009 | Defense, evasive movement, hit interruption, range, collision and target selection | W: S03/S16; formulas Q | L3; attacker/defender probe matrix |
| F-010 | All weapon categories, ranged actions, projectiles and ammunition found in data | Q: OPEN-011 | L3; enumerate then test every supported action family |
| F-011 | Spell construction, recipes, talismans, casting and spell variants | W: S03/S16/S18 | L3; every recipe/effect, costs, failure and targeting probes |
| F-012 | Attribute allocation, skill learning/use, training conditions and level limits | W: S16 | L3; controlled progression probes; OPEN-011 |
| F-013 | Health, mana, stamina or other resources; regeneration, temporary effects and resistances | Q: OPEN-011 | L3; enumerate counters and status lifecycles |
| F-014 | Equipment, visible appearance, containers, stacking, pickup/drop/use and inventory constraints | W: S17/S18; detailed rules Q | L3; every item class and transaction invariant |
| F-015 | Shops, pricing, stock, currency and level-dependent services | W: S03/S18; detailed rules Q | L3; merchant census and boundary cases |
| F-016 | Exploration interactions: locks, puzzles, switches, doors, hazards and hidden content | W: S16/S20; full list Q | L3; interaction census and quest regression probes |
| F-017 | AI perception, pursuit, navigation, attacks, retreat and any social behavior | Q: OPEN-011 | L3; measured state transitions, no invented behavior |
| F-018 | Death, retry, corpse/loot handling, resurrection and persistence | W: research §5; SP rules Q | L3/L5; distinguish SP and each MP ruleset |
| F-019 | Difficulty settings, gameplay options, cheats/debug capabilities that ship | Q: OPEN-011/017 | L1 enumerate, L3/L5 preserve verified behavior |
| F-020 | Complete scripts/events, timers, item and quest dependencies | W: S08 | L1 semantics, L3 interpreter; all observed commands covered |

### 1.3 Screens, presentation, persistence and tools

Q entries prevent a missing screen being mistaken for an intentional omission.
Menu names and availability are to be transcribed as identifiers, not copied UI text.

| ID | Coverage obligation / investigation | Evidence | Delivery and completion evidence |
|---|---|---|---|
| F-021 | Startup, main menu, new game, loading, return, quit and error flows | Q: OWN-2 | L2/L3; complete screen/navigation graph |
| F-022 | In-game menus, save/load, slot operations, pause, resume and confirmation flows | Q: OWN-2 | L3; reversible and destructive-action probes |
| F-023 | HUD, status/statistics, inventory/equipment, spells/construction and map screens | W: S12/S14/S16; exact graph Q | L3; all controls and tooltips reachable |
| F-024 | Dialogue, trading, training, quest information and every conditional popup | W: S03/S18; exact graph Q | L3; branch, focus and input tests |
| F-025 | Options: bindings, audio, video, gameplay, language and launcher-equivalent settings | Q: OWN-2/OPEN-017 | L3/L4; every setting accounted for |
| F-026 | All sprites, models, animation states, materials, depth, lighting, effects and equipment appearance | W: research §3/4 | L2/L4; complete asset-family decoding and visual comparisons |
| F-027 | Music, speech, effects, ambient sound, mixing and original associations | W: research §3 | L4; event/cue census, track mapping, OPEN-008 |
| F-028 | Intro, interstitial and ending movies, skip/pause behavior and audiovisual timing where present | W: S03/S14; list Q | L4; every verified clip/transition, OPEN-009 |
| F-029 | Fonts, text encoding, localized UI/subtitles/voice and credits | W: S01/S14; exact content Q | L4; all installed languages, OPEN-010/018 |
| F-030 | Native persistence, original save compatibility and portable state | Q: OPEN-007 | L3/L5; import/export matrix and crash-safe writes |
| F-031 | Original editor's reachable editing/test/save operations | W: research §6 | L1 audit, L5 parity; OWN-4 |
| F-032 | User module selection, required dependencies and community content loading | W: research §5/6; compatibility Q | L5; separate mount, validation, play/save/reload |

### 1.4 Multiplayer and authorized additions

| ID | Coverage obligation / investigation | Evidence | Delivery and completion evidence |
|---|---|---|---|
| F-033 | Original player capacity and full selectable roster, with duplicate selection rules | W: research §5 | L1/OWN-3, L5; four-player baseline, OPEN-012 |
| F-034 | All original lobby, character-management and local admission equivalents | W: research §5 manual checklist | L5; screen/field-by-field matrix |
| F-035 | Every original cooperative/adversarial rule, module and in-session control | W: research §5; patch distinction unresolved | L5; OPEN-013 closure and rule-combination probes |
| F-036 | Per-player progression, world/session persistence and character persistence | W: research §5 | L3 state foundation, L5 parity |
| F-037 | Text interaction, groups and player administration through local UI | W: research §5 | L5; preserve applicable semantics without transport |
| F-038 | Mouse/keyboard remains the reference, including native gamepad behavior if found | W/Q: S16, OWN-2 | L2/L3; original action graph mapped |
| F-039 | Controller navigation of **all** engine/editor screens and gameplay actions | A: D-003 | L0 plumbing, L3/L5 complete reachability |
| F-040 | Touch operates **menus only**; no gameplay movement/aim/attack gestures | A: D-003 | L3/L5; event-context exclusion tests |
| F-041 | One local session, one shared screen, multiple devices, all original MP offerings | A: D-003/D-004 | L2 foundation, L5 full 2–4 player matrix |
| F-042 | Invisible screen guard, explicit camera ownership, per-player HUD | A: D-003 | L2 prototype, L5 door/respawn/resize stress tests |
| F-043 | First-class released map editor: create/edit/read/write/test/package levels | A: D-003 | L1 format contracts, L2 shell, L5 complete mod workflow |
| F-044 | Normal/Nightmare/Hell Ascension tiers, Champion/Unique packs, rotating Surges (Terror Zones) and deterministic world-seed reroll | A: D-015 | L6; tier carryover, seeded packs and Surge rotation |
| F-045 | Data-driven Magic/Rare/Set/Unique itemization, Revenant-native combo/talisman affixes, socketed Talisman-Words, Misthaven Transmutation Altar and Account Shared Stash | A: D-015 | L6; seeded loot, ordered recipes and atomic stash transactions |
| F-046 | Deterministic sector-stitched Abyssal Labyrinth dungeons, Waystone modifiers, Floor Guardians and 3-Key Uber Boss Circuit | A: D-015 | L6; floor validation, progression and circuit rewards |
| F-047 | Level 30→99 XP curve, per-archetype Mastery Trees (Locke/Navarro/Morganna/Bayne) and Respec Tokens | A: D-015 | L6; XP, proficiency and respec progression checks |
| F-048 | Dynamic `/players N` scaling (1–4 coop / 1–8 solo), Hardcore permadeath and Hall of the Fallen, offline deterministic seeded challenges and editor-extensible Endless pools | A: D-015 | L6; scaling, persistence, replay and editor pool checks |

### 1.5 Census and closure contract

OWN-2 expands F-001–032 with stable child IDs, asset/module identifiers, source
edition/hash, conditions for reaching the feature, observed behavior, implementation
slice, probe and status. Required named lists: areas/transitions; quests/branches;
characters/enemies/bosses; weapons/armor/items; skills/moves; spells/talismans;
screens/options/bindings; audio cues/movies; script operations. OWN-3 adds the full MP
roster, maps, rules and menu fields. OWN-4 adds editor commands and format requirements.
Store prose and identifiers, not dialogue, scripts, images or original tables.

Statuses: open → observed → specified → implemented → parity-verified. “Not present”
needs an edition-specific observation and rationale. A discovered feature receives a
child ID before work; no silent deletion. L5 requires **parity verification for
all vanilla (non-D-015) rows and children in §1**, covering F-001–F-043 today
and any newly discovered vanilla features, with no
unresolved completeness blockers. A web survey alone cannot satisfy this gate.
L6 gates all D-015 Endless Mode rows (F-044–F-048) and any D-015 children.

## 2. RE methodology and threat model

### 2.1 Evidence pipeline

1. OWN-1 fingerprints installer, installed tree and optional extras using SHA-256,
   recording edition/language, file class and extraction tool/version. Operate in
   private storage outside the repo; original installation stays read-only. Follow
   hash → extract → verify → classify; never guess formats from suffixes alone.
2. Black-box observations first: menus, controlled input sequences, isolated saves,
   original editor round trips and deterministic-looking behavior probes. Record
   conditions, build hash, repeated measurements, uncertainty and counterexamples.
3. Use bounded format inspections and one-variable changes on private copies.
   Record endianness, sizes, fields, relationships and invariants in new prose.
   Disassembly is last-resort notes-only research, never an implementation template.
4. Implementation consumes independently reviewed prose specifications, not original
   source, disassembly, decompilation, scripts or community tool internals. Every
   fact has provenance and confidence. Unknown fields remain unknown.
5. Later C11 tools create synthetic test inputs and structural checks. Compare output
   with the owner reference privately. Record failures before widening a parser or
   writing a heuristic. No Python; all builds/temp files use `build/` or
   `TMPDIR=/var/tmp`.

Format-note contract: edition/hash context; sources; semantic field tables (no C
struct copies); byte order; lengths/counts/limits; references; compression observations;
read/write invariants; malformed-input policy; reproducible probes; OPEN IDs and
dependent F IDs. No binary excerpts, decompiler pseudocode or original code links.

### 2.2 Threats and controls

| Threat | Control and evidence |
|---|---|
| Original-source contamination through modern ports/viewers | Research §2 names the hazard; exclude source-derived internals. Independently re-establish needed facts from owner files. Record any incidental exposure; do not relabel it clean-room. |
| Reconstructing copyrighted expression in “notes” | Describe behavior and schemas only; no dialogue, scripts, raw tables, asset dumps, original function maps or pseudocode. Review diffs for this boundary. |
| One person researching and implementing | Separate research/specification/implementation phases and provenance records. This is a procedural barrier, not a claim of independent personnel; one repo/one agent remains binding. |
| Fixtures leaking game content | Default public fixtures are synthetic. LEGAL §5-derived owner fixtures stay private and outside tracked/distribution paths; every export is audited. |
| Malformed archives/mods/saves | Checked arithmetic; allocation/decompression budgets; path traversal/symlink rejection; strict references; bounded script execution; no native plugins or shell commands. |
| Edition drift or fan-patch behavior mistaken for baseline | Hash and label every reference run; compare pristine GOG first; community patches remain separate evidence. |
| Documentation claims becoming accidental feature cuts | OPEN IDs block closure, not implementation scope; all discovered features enter §1. |

No commits/staging are part of this pass. Future commits obey the root review gate
(codex-oauth + gpt-6.1-sol); an API outage warns, a confirmed FAIL blocks. This plan
does not validate `check-clean`: L0 must review the available implementation and run
the gate. Separate workspace activity added scaffolding during this documentation
pass; reconcile its tests and coverage before marking any L0 requirement complete.

## 3. Engine architecture and format workstreams

### 3.1 Module boundaries

| Module | Responsibility |
|---|---|
| `src/core` | Checked math, allocation budgets, stable IDs, logging, tick clock, seeded RNG, hashing, settings and serialization primitives |
| `src/platform` | SDL2 lifecycle/window/events/timing, Linux paths, file access and device capabilities |
| `src/render` | Shared scene representation, projection/depth, GLES2 backend, C11 software rasterizer and presentation |
| `src/fmt` | Bounded archive/resource/level/script/save readers and validated writers from clean-room notes |
| `src/sim` | Authoritative world, combat, items, progression, quests, script scheduler and local-session state |
| `src/ai` | Deterministic navigation/perception/decision logic using sim-owned state |
| `src/ui` | Screens, text, layout/focus, per-seat views and authoring widgets |
| `src/input` | Device-to-seat ownership, action mapping, menu focus and tick-stamped commands |
| `src/vfs` | Read-only base data, selected module overlays, resource identity and bounded caches |
| `src/audio` | Decoders/mixer, streamed music/video audio and presentation events |
| `src/editor` | Editable level document, selection/commands, validation, writing and isolated play tests |

SDL2 is the platform dependency; CMake/Ninja and clang/gcc are the build toolchain.
No C++, Python, SDL_net, online services or third-party engine. Extra dependencies
need a written size/licence justification and decision before adoption, including
installer unpackers, ZIP libraries and codecs; none is silently approved here.

### 3.2 Rendering and determinism

Hybrid scene support is required: do not assume sprites alone can reproduce animated
3D actors (research §4). Use an explicit GLES2 context for depth-tested geometry and
sprite/scene composition. SDL2's renderer API is a **2D** API, so merely selecting its
`opengles2` driver is not a replacement for the game's 3D rendering requirements.
Where used for 2D presentation, request that driver on ARM; the independent software
path renders the same scene into a CPU framebuffer. Avoid mixing SDL_Renderer state
with an unmanaged GL context. [SDL2 documentation](https://wiki.libsdl.org/SDL2/SDL_CreateRenderer)

Proposed internal presentation baseline: 640×480, aspect-preserving output scaling.
No new field-of-view/content reveal. Geometry, occlusion, color treatment, lighting,
animation and effects must be measured before choosing simplified representations.
Software fallback preserves content and rules; it is not an excuse to omit actors or
effects. OPEN-015 validates the projection and the on-device driver stack.

Fixed-tick sim from L0: provisional **30 ticks/s for synthetic tests**, not a claim
about the original clock. OWN-2 resolves observed timing before gameplay constants
freeze (OPEN-016). Integer/fixed-point authoritative math, explicit rounding/overflow,
stable iteration, seeded named RNG streams and tick-based script scheduling. Rendering
interpolates snapshots; audio, GPU completion, frame rate and wall-clock timestamps
cannot change sim results. Cross-architecture replay hashes include RNG, timers,
pending commands and camera/leash state. See [ARCHITECTURE](../../ARCHITECTURE.md).

### 3.3 Formats, audio and video sequence

| Stream | Deliverable and gate | Blocker |
|---|---|---|
| FMT-0 | This sourced survey; positive/negative findings and provenance | Done as survey only |
| FMT-1 | Installer/data manifest, archive/VFS identity and safe extraction contracts | OWN-1, OPEN-002/003 |
| FMT-2 | Definitions, script grammar and semantic event probes | OWN-1/2, OPEN-006 |
| FMT-3 | I2D/image/UI/font inventory and decoder notes | OWN-1, OPEN-004/010 |
| FMT-4 | Level geometry, depth/collision, sector/object references, writer contract | OWN-1/4, OPEN-005 |
| FMT-5 | Models, textures, attachments and animation/event notes | OWN-1/2, OPEN-004 |
| FMT-6 | Audio containers/codecs, cues, mixing and streaming behavior | OWN-1/2, OPEN-008 |
| FMT-7 | Video container plus video/audio codecs and playback/skip behavior | OWN-1/2, OPEN-009 |
| FMT-8 | Save/session/character schemas and portability contract | OWN-1/2/3, OPEN-007 |

Audio callback receives bounded event/PCM queues, never authoritative mutable state.
Stream large assets; do not preload all music/movies. Decoder selection follows
actual headers. Optional dynamically loaded codecs may be evaluated, but all shipped
media must work at the release gate: “optional dependency” cannot mean optional
parity. Follow LEGAL §6; never bundle optional codec libraries or statically link
LGPL libraries in releases. Record installation/missing-codec diagnostics and licence
review in D-009 follow-ups. No transcoded game data in releases.

## 4. Input workstreams

**Reference input:** enumerate every original action and screen before mapping.
Preserve pointer selection, movement, combat timing, modifiers, drag/drop and text
entry where observed. Quantize world targets at the sim boundary; preserve raw menu
coordinates outside sim. All bindings are action-based rather than code-path-specific.

**Controller:** per-seat device assignment, stick deadzones, digital focus graph,
pointer-equivalent inventory operations and local text-entry interface. Every popup,
lobby field, confirmation, save selector, option and editor screen must be reachable.
No aim assist, combat automation, new movement rules or extra abilities are approved.
New devices never steal an assigned seat; unplug pauses admission/input safely and
offers local reassignment. Do not invent an AI replacement for a missing player.

**Touch:** only menu-context hit testing, scrolling, sliders, buttons and text entry.
Gameplay and editor world viewports are excluded from touch manipulation; editor menus
may accept touch. Suppress touch-synthesized mouse events when a gameplay context is
active. Closing a menu while a finger is held cannot issue movement or an attack.
Tests cover modal transitions, focus loss, multiple fingers and touch/mouse overlap.

**Acceptance:** traverse the complete screen graph using mouse/keyboard and using
only a controller, including text/filename entry. Menu touch traversal must never
generate a gameplay command. Seat arbitration and event ownership are tested with
keyboard/mouse plus multiple controllers. No online identity or account system.

## 5. Couch multiplayer and mandatory screen guard

### 5.1 Reference behavior and session model

Research §5 is the initial blueprint, **not** a complete retail MP specification.
OWN-3 resolves OPEN-012/013 before L5 implementation freezes. Start with four local
seats and the four publicly identified archetypes; data enumeration must preserve
every selectable entry and all verified duplicate/customization rules. Content,
combat, character progression, admission and session options come from the original.
Transport/address discovery becomes local device/session selection only. Keep other
original functions, including local text interaction and applicable administrative
controls. No packet formats, network sockets or emulated matchmaking are needed.

One authoritative sim owns a session, module hash, rule settings, world state,
stable player IDs and per-player characters/inventories. Seat/device bindings are
local configuration; tick-indexed logical commands are replay input. Host authority,
UI focus and camera ownership are distinct. Session saves include all participating
characters and world state; character exports are separate validated transactions.
Device IDs are never persisted as gameplay identity.

### 5.2 Camera-owner policy (proposed local adaptation)

The host's first active living character owns the camera initially. The owner may
request transfer to an active visible player; the recipient accepts through a local
action. Transfer occurs at a tick boundary in stable player-ID order. On death,
departure or device loss, freeze camera movement first, then select the lowest-ID
eligible living connected seat; pause the session if none is eligible. Host rights
do not transfer with the camera. Fixed scripted cameras also obey the visibility
constraint; incompatible scripts are an OPEN-019 blocker.

Keep the camera's reference projection and zoom; do not zoom out indefinitely or
split the view. A fixed safe rectangle reserves the maximum per-player HUD area so
opening menus cannot shrink the leash unexpectedly. Temporary dialogs overlay it
without changing the simulation's clipping rectangle.

### 5.3 Leash math and feasibility

Let `P_c(x,y,z)` be the measured world-to-view projection at camera position `c`.
Let `R=[left+margin,right-margin] × [top+margin,bottom-margin]` be the unobscured
play rectangle in logical pixels. For player `i`, erode R by a conservative projected
actor envelope `B_i` (including allowed animation extent). The feasible region is
`V_i(c) = {p : P_c(p)+B_i is contained in R}` intersected with valid collision space
on the player's current level. This is a **screen-space** boundary, not a radial
distance from the leader; height and projection matter.

Each tick, sweep a non-owner's requested movement from the last valid position.
Clip at the earliest world collision or V boundary, retain allowed tangential motion,
and discard the outward component. Use fixed-point intersections, defined rounding
and stable contact tie-breaks. Never independently clamp projected X/Y then teleport
through geometry. Apply the same invariant to knockback and other displacement;
projectiles/AI keep their original rules. Log whether the leash altered a trajectory
for parity diagnosis, not as a visible wall in the game.

For camera movement, derive the **set of camera positions that keeps every active
player visible**. Choose the point closest to the owner's desired follow position
within that set and the level's camera limits. Camera movement never drags stationary
players through walls. If the owner reaches the view boundary while another player
prevents scrolling, constrain the owner's movement too. The required non-owner guard
cannot work if the owner is allowed to invalidate the shared view unconditionally.
The invariant is established before rendering, including first spawn, restore and
resize, and is serialized for deterministic replay.

### 5.4 Doors, chokepoints and discontinuities

At narrow passages, collision wins; players move through in deterministic order with
ordinary collision rules. A leading player waits when further movement would make
the shared view infeasible. No automatic pulling, ghosting, teleport catch-up or
opening a door on another player's behalf. A door may close only according to its
original collision/script semantics; an incompatible scripted separation is a probe
failure requiring OPEN-019 resolution, not permission to delete the script.

For a transition that changes the level/camera discontinuously, gate local activation
until all participating active players can enter the transition's documented valid
landing area. Preserve original destination, eligibility, costs and trigger order;
use stable non-overlapping placements validated by collision. Death/respawn/teleport
must use an original-valid destination and satisfy shared visibility. **If the
original allows simultaneously separated levels or a far-away respawn with no such
placement, exact parity and one-screen visibility conflict.** Record the precise
case under OPEN-019 and seek an owner decision; do not silently substitute regrouping,
new respawn rules or omitted content. This can block L5.

### 5.5 Per-player interface and acceptance

One world viewport; compact, seat-labeled status strips for each participant, with
the same resource information and action access as solo play. Each player owns their
cursor/focus, inventory and character panels; conflicts over world objects resolve
through sim commands in a documented order. Host controls remain host-only. Large
panels use a focus queue if necessary, without losing another seat's pending action.
Pause semantics are measured (OPEN-017/013), not assumed from solo play.

Gate: 2/3/4 seats, every roster entry and rule family, save/reload, join/leave,
controller loss/reassignment, leader death/transfer, knockback, small rooms, stairs,
doors, portals, scripted cameras and both render paths. A 30-minute deterministic
session must keep all active actor envelopes within R and reproduce state hashes on
x86_64/ARM64. No off-screen player, invisible collision bypass or lost progression.

## 6. First-class map editor

Ship `revenant-editor` alongside the engine; it shares platform, input, UI, render,
VFS and format libraries. Its public contract is **read and write the documented
original level/module formats**, not convert everything into an unrelated new format.
Original-engine compatibility is tested privately wherever the reference supports
opening the output. No asset redistribution or dependence on an original tool binary.

Required authoring capabilities: new/open/save/save-as; sector/level geometry and
height/depth/collision editing; tile/object selection, placement, transforms and
duplication; entity/item/monster placement and properties; triggers/scripts and links;
lighting/ambient settings; spawn/transition editing; validation; undo/redo for authoring
transactions; deterministic isolated play-test launch and return. Enumerate additional
original operations in OWN-4; this list cannot replace that audit. Editor input follows
§4, including controller reachability and menus-only touch.

Data flow: base data + selected module → checked readers → editable level document →
validation → original-format writer → staged module → engine load/play-test. The
document uses stable local IDs, resource references, sectors, placements, trigger
relationships and lighting; it is distinct from live sim state. Play-test receives a
snapshot, fresh seed and isolated save namespace, so tests cannot overwrite campaign
saves or mutate the authoring document.

Writer safety: validate references, counts, collision, script links and target version;
preserve verified opaque fields where possible. Unknown records that cannot survive
an edit losslessly make that operation read-only with a precise diagnostic. No silent
field dropping or claim of full writer support. Atomic saves, explicit destination,
backup/recovery and reopen/semantic-equivalence checks are required. Full release
requires resolving every field used by supported content (OPEN-005/006/014).

Community modules live under a user mod directory and are explicitly selected in the
module UI. Mount base data then that module's validated dependencies/overrides with
deterministic precedence. Record module hashes in sessions/saves; reject missing or
incompatible dependencies. References resolve against the user's legal game install.
Packaging includes only mod-authored content for which the author has rights; it must
not gather the base game assets automatically. No downloader/workshop/account system.

Gate: author a small asset-free synthetic level, then privately edit a representative
owner level; save, reopen, launch, interact with a trigger/light/placed entity, save a
session and reload. Run through both renderers and controller navigation. Test a
community module separately from campaign data. Editor is a release deliverable,
not a post-release backlog promise.

## 7. VIM1S budgets — acceptance criteria

Manufacturer specification: S905Y4, four Cortex-A35 cores at 2 GHz, Mali-G31 MP2,
2 GB LPDDR4 and 16 GB eMMC. Driver/OS suitability is **OPEN-015**, not implied by
the GPU name. [Khadas specification](https://dl.khadas.com/products/vim1s/specs/vim-series-comparisons.pdf)

These are **project targets**, not measured performance or inherited game facts.
They apply to required content including the maximum local player count. A synthetic
L0 pass establishes instrumentation only. No budget regression without an owner-approved
decision; initial values are D-007 and may only change through that process.

| Metric at 640×480 logical resolution | Hard acceptance target |
|---|---|
| Gameplay process RSS, steady / peak including load and movies | ≤192 MiB / ≤384 MiB |
| Cgroup memory, including file cache; swap | ≤512 MiB; no swap |
| Texture/resource cache allocation | ≤64 MiB; explicit eviction, no whole-install preload |
| GLES2 gameplay | ≥30 presented fps over each 60-second window; p95 frame interval ≤33.4 ms, p99 ≤50 ms |
| Software gameplay | ≥25 presented fps over each 60-second window; p95 ≤40 ms, p99 ≤66.7 ms |
| Sim + AI + scripts + guard | p95 ≤8 ms/tick, p99 ≤12 ms; no skipped simulation ticks |
| CPU gameplay | ≤1.5 core equivalents GLES2, ≤2.0 software averaged over 60 seconds |
| Cold launch to interactive menu / level-load request to controllable scene | ≤5 s / ≤5 s on eMMC, excluding initial extraction |
| Save request to completed atomic write | ≤1 s for maximum measured session; no state loss |
| Editor RSS steady / peak, excluding separate play-test process | ≤256 MiB / ≤384 MiB; combined editor/play-test peak ≤640 MiB |
| Editor interaction | p95 visible response ≤100 ms; viewport follows renderer targets for representative level |
| Stripped engine / editor binaries | ≤12 MiB / ≤16 MiB, SDL2 dynamic |
| Installed project footprint beyond owner game data/system deps | ≤100 MiB; derived cache separately bounded to ≤128 MiB |
| Static-menu idle CPU | ≤1% of one core averaged over 60 seconds; event-driven redraw |

Measurement protocol: release C11 build, exact compiler/options/commit or tree hash,
OS/kernel/driver, storage, governor, thermal/cooling state, resolution/backend and
data/module hashes. Record peak RSS and cgroup memory separately. Use five cold
launch/load runs; report maximum and warm figures separately. Capture at least ten
minutes after warmup for busy combat, effects, maximal-seat multiplayer and transitions;
report percentiles, stalls and CPU, not only averages. Animated menus get their own
frame budget; “idle” means genuinely static UI.

First gate uses a native ARM64 proxy with cgroup `memory.max=512 MiB`, swap disabled,
CPU quota of two cores and recorded CPU affinity. Proxy GPU and A35 performance are
not equivalent; proxy success is necessary but insufficient. Editor combined testing
uses a 768 MiB cgroup limit. **OWN-5** supplies real VIM1S runs at L4, with completed
multiplayer/editor at L5, and with dense four-seat Endless combat and floor
generation at L6. Thermal throttling and software fallback must be
tested on-device. Missing hardware leaves the gate open; it cannot be marked passed.

## 8. Roadmap L0–L6 and dispatch contract

Detailed slices and gates are in [ROADMAP](../../ROADMAP.md). Every slice is one
writer, **at most about 35 tool calls**, bounded scope, and one reviewable result;
target ≤45 minutes of active work. Stop before the cap, record evidence and remaining
work, then dispatch a numbered continuation. Never dispatch “all formats” or “all
campaign content” as a single slice. Tests and updates count toward the cap.

| Milestone | Contents | Gate |
|---|---|---|
| L0 | C11/CMake/Ninja skeleton; clean gate; SDL2 platform; GLES2/software synthetic scene; action mapping; fixed ticks/RNG/hash; ARM64 budget harness | Asset-free builds and both render paths, repeatable sim hash, instrumentation and `check-clean` green |
| L1 | OWN-1 extraction/manifest; source census; OWN-2/3/4 probes; FMT-1–8 notes in bounded families | Exact edition, expanded inventory and evidence-backed contracts; unresolved fields tracked, no unsupported “complete” claim |
| L2 | First real area, actors/movement/basic combat/HUD; local-seat/guard prototype; editor document shell | Representative area playable; synthetic coop/editor checks; ARM64 proxy budgets measured |
| L3 | Complete SP gameplay systems, scripts, all areas/quests, save semantics, menus/input | Campaign finishable; every SP gameplay row and child tested; determinism and save round trips |
| L4 | Audio/video/font/localization/visual parity, software parity and real VIM1S gates | Media complete; all required device budgets passed; performance evidence recorded |
| L5 | Original MP offerings locally, all characters/rules, screen guard, complete editor/mod workflow, content closure and release polish | All vanilla (non-D-015) §1 rows and children verified, including F-001–F-043 and any newly discovered vanilla features; no completeness OPEN blocker; VIM1S retest including coop/editor; clean release artefacts |
| L6 | Opt-in Endless Mode module and mode-gated C11 hooks | Vanilla L5 unregressed; all D-015 rows (F-044–F-048) and any D-015 children verified across 1–4 seats as applicable; cross-arch determinism; editor pool compatibility; real VIM1S OWN-5 retest under §7 and Endless budgets |

Copy-independent L0 and synthetic L2 preparation may proceed before OWN gates.
All copy-dependent work has explicit OWN prerequisites in ROADMAP. The organizer's
live CHECKLIST is the dispatch surface when installed; do not assume its synchronization
from this document. This pass edits neither it nor the organizer.

## 9. Risks, OPEN register and owner-copy gates

### 9.1 Owner-copy and hardware gates

| ID | Required action/evidence | Unblocks |
|---|---|---|
| OWN-1 | **Extract + manifest the already-owned GOG copy** in private storage; record language/version and installed/bonus file classes | FMT work, L1 data inventory |
| OWN-2 | Reference SP/manual/menu/settings walkthrough and repeatable behavior/media/save probes | Named content census and SP parity |
| OWN-3 | Reference MP sessions and all character/lobby/rule/persistence screens on the baseline build; no port networking work | Exact local replacement specification |
| OWN-4 | Reference editor launch, command census, controlled create/edit/save/reopen and play-test observations | Level writer and editor parity |
| OWN-5 | Actual VIM1S with recorded OS/driver/storage/cooling; L4, L5 and L6 runs | Hardware acceptance, never replaced by proxy |

These are evidence gates, not requests to buy/reacquire the game. Authorized inspection
can be automated later where practical; owner interaction is needed only for unavailable
paths, reference sessions or hardware. This docs-only pass performs none of them.

### 9.2 Open questions

| ID | Question / risk | Closure evidence |
|---|---|---|
| OPEN-001 | Cinematronics in root docs conflicts with Cinematix in sources | Record owner resolution of attribution; update binding docs only in appropriate scope |
| OPEN-002 | Exact GOG build/language/patch/bonus/wrapper content | OWN-1 manifest + reference version screen |
| OPEN-003 | Archive families, variants and safe extraction requirements | FMT-1 owner-file signatures and bounded-reader tests |
| OPEN-004 | Image/model/animation/texture/depth schemas and event semantics | FMT-3/5 independent prose notes + private visual probes |
| OPEN-005 | Level sectors/geometry/collision/object links and lossless writer | OWN-4/FMT-4 round trips and semantic diffs |
| OPEN-006 | Definition/script grammar, scheduling, references and persistence | FMT-2 command census + black-box event probes |
| OPEN-007 | Original save/session/character layouts and bidirectional compatibility | FMT-8, crash/reload/import/export matrix |
| OPEN-008 | Audio codecs, cues, mixing and GOG music mapping | File signatures and reference cue comparisons |
| OPEN-009 | Movie containers, all stream codecs and playback behavior | FMT-7 signatures + every clip tested |
| OPEN-010 | UI resources/font metrics/encoding/layout | OWN-2/FMT-3 screen and glyph coverage |
| OPEN-011 | Complete named SP content and mechanics | OWN-2 expands §1; no aggregate-only completion |
| OPEN-012 | Final MP roster/capacity, duplicates and character customization | OWN-3 selection census and maximum-seat reference session |
| OPEN-013 | 1.22/1.22L coop coverage, modules, team/adversarial rules, pause and persistence | Version-labeled MP probe matrix; resolve earlier-review conflict |
| OPEN-014 | Original editor distribution/exposure and complete operations | OWN-4 + recovered official documents if lawfully accessible |
| OPEN-015 | Projection/depth model and VIM1S OS/GLES2/SDL display stack | Visual probes + actual device backend measurements |
| OPEN-016 | Original timing versus proposed fixed tick; integer math fidelity | Measured animation/combat/script timing across reference frame rates |
| OPEN-017 | Complete option/action/screen graph, pause/cheats/debug behavior | OWN-2 every reachable screen and setting accounted for |
| OPEN-018 | Installed language completeness and fallback behavior | OWN-1/2 locale-specific census, no invented translations |
| OPEN-019 | Shared-screen incompatibilities with doors, scripts, separate areas, teleports or respawns | Reproducible case; feasible guard policy or explicit owner decision before deviation |
| OPEN-020 | Needed extractor/compression/media dependencies and licences/sizes | D-009 follow-up with measured cost and dependency review |
| OPEN-021 | Full public-source/editor-doc recovery and provenance | S22/S23 follow-up without importing source-derived code |
| OPEN-022 | Reference defects versus intentional compatibility | Version-tagged observation and owner decision before behavioral “fix” |
| OPEN-023 | Endless stat, XP, drop, resistance and combo/talisman affix calibration | Compare against OWN-2 vanilla formulas and verify deterministic, mode-gated progression and loot for F-044/F-045/F-047/F-048 |
| OPEN-024 | Modular Sector Stitcher connector grammar, collision/navigation validation and four-seat shared-screen leash feasibility in stitched rooms | Validate F-046 editor templates, seeded floor routes and four-seat transitions in the stitched grid |

Major risks are source contamination, an incomplete inventory, writer data loss,
cross-architecture drift, hidden shared-screen conflicts and failing VIM1S budgets.
Mitigations are the evidence boundaries, per-feature probes, atomic/preserving writers,
determinism gates, OPEN-019 and early measurements above. Unknowns never justify
silently reducing parity or declaring a release complete.
