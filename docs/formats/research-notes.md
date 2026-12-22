# Community and format survey — Revenant

Survey date: **2026-11-17**. FMT-0 bootstrap; documentation only. This is a
facts/sources/licences inventory under [LEGAL §4](../../LEGAL.md), not a format
specification. No owner files were inspected, downloaded, extracted or executed in
this pass. The owner's GOG copy is confirmed available; **OWN-1 means extract and
manifest that copy**, not acquire the game.

Evidence labels: **P** = publisher/developer document or firsthand author report;
**C** = community report; **U** = unresolved. A source establishes what its author
reports, not necessarily behavior of the owner's edition. OPEN identifiers are
defined centrally in [MASTER-PLAN §9](../plan/MASTER-PLAN.md).

## 1. Identity, rights notice and GOG edition

**P:** GOG credits **Cinematix Studios / Square Enix**, dates the Windows release
1999-10-26, and attributes copyright to **Square Enix Limited**. This verifies the
catalogue attribution requested by the owner; it is not an independent chain-of-title
investigation. The root rules' “Cinematronics LLC” attribution conflicts with GOG and
the historical publisher catalogue. Those binding files are outside this edit's
scope; the discrepancy is **OPEN-001**. Historical publishing credit is Eidos
Interactive. [GOG catalogue][S01], [Eidos catalogue][S02], [period review][S03]

**P:** The public GOG listing offers the Windows game, English and French audio/text,
and bonus **manual, concept arts and renders**. It advertises an offline installer
and currently labels the game single-player. That label does not establish that
historical multiplayer code or content is absent. No expansion, soundtrack bonus,
or separately packaged editor is identified in the listing. [GOG catalogue][S01]

**C:** GOGDB lists English and French offline installers as **1.22L**, approximately
779.1 MB and 787.5 MB respectively; bonus metadata lists one manual, ten concept-art
images and nine renders. It also records older 1.22 builds. GOGDB is an independent
index, not the owner's download manifest. Exact executable version, installer hash,
language, patch contents, bundled wrappers, music files and bonus completeness remain
**OPEN-002 / OWN-1**. [GOGDB product record][S04]

## 2. Ecosystem and prior work

| Finding | Evidence and limits | Licence/reuse status |
|---|---|---|
| Official patch history | A ModDB mirror attributes patch 1.22 to Cinematix and describes cooperative support plus fixes for Sabu scripting and disappearing saved items. Patches Scrolls lists regional 1.22 packages, Japanese 1.25 and a SoundBlaster Live EAX fix. “Final update” on the mirror is not evidence that every region ended at 1.22. [S05][S05], [S06][S06] | Original patch binaries: no reuse grant established; neither download nor incorporation needed for this survey. |
| Compatibility patches | WineHooks, formerly Peixoto's patch, records Revenant save-loading fixes. This is a compatibility layer, not evidence of a clean-room native engine. [Author changelog][S07] | Licence not audited; no dependency approved. |
| GOG community | Firsthand modding reports discuss launcher editor access and editable campaign definitions. [Modding thread][S08] | Posts remain their authors' material; facts paraphrased only. |
| Historical editor community | PJ's editor tutorial is mirrored on ModDB, credited to PJ and posted by LithTechGuru on 2025-01-13. [Tutorial][S09] | No explicit reuse licence established; no tutorial text copied. |
| Current fan/developer community | A self-identified original lead programmer announces RevenantRevisited on GOG; the Revenant Revisited subreddit also hosts development discussion. [Announcement][S10], [community introduction][S11] | Authorship claims attributed; no rights grant inferred. |
| IgorZyktin's content tools | Author documentation describes module/automap and I2D conversion tools. It is a Python project; it was not installed or run. [Project documentation][S12] | No explicit licence established from the consulted page; documentation facts only. |
| RevenantRE | depy's author description reports an RE attempt with DAT/I2D display and explicitly acknowledges use of original source. It is **not clean-room evidence for implementation**. [Author description][S13] | Licence not established; source-derived project quarantined from implementation. |
| Revenant Asset Studio | Author advertises asset viewing/export, models, scripts and resources; acknowledges original-source research. Its “Monolith Productions” attribution conflicts with S01/S02, reducing confidence. [Feature description][S14] | Licence not established; source-derived layouts and algorithms excluded. |
| Original-source modernization | RevenantRevisited is positively identified by its developer announcement. An older original-source snapshot is also discussed there and in S13. Neither is a reusable basis for this repo. [Announcement][S10] | No original-source repository or decompiler-output links are included here. No source licence or authorization inferred from public availability. |

**Negative findings, bounded to this search:** no independently verified, complete,
clean-room C11/SDL2 Linux x86_64/ARM64 port was found. No complete, independently
validated retail level writer or save specification was found in the sources consulted.
It would be false to report “no port, RE or open-source attempt exists”: the projects
above are positive findings. No separate completed clean-room decompilation effort
was verified. Search coverage is not proof of nonexistence.

Queries included `Revenant 1999 multiplayer characters editor formats`,
`Revenant Revisited original developer source port`, `Revenant file formats rvm i3d
i2d`, `Revenant File Format Scripting Reference`, and site-restricted GOG/GitHub
queries. Search results for unrelated games and characters named Revenant were excluded.
Public repository descriptions were surveyed; no repositories were cloned and no
implementation files were intentionally opened. Some indexed descriptions expose
source-derived technical material: that material is not promoted to specifications.

## 3. Community format knowledge inventory

The following are **discovery leads**, not permission to implement a decoder from
third-party code. File extensions alone do not prove encoding, version or semantics.
Every row needs owner-copy validation before its FMT workstream closes.

| Domain | Publicly reported knowledge | Unresolved owner-copy work |
|---|---|---|
| Modules/archive | IgorZyktin describes `Ahkuilon.rvm` as ZIP and automaps as small BMP images within the module. [S12][S12] | Inventory signatures, compression methods, case collisions, directory structure and all archive variants; OPEN-003. |
| Other archives | Asset Studio reports RVI/RVR/RVM as renamed ZIP; RevenantRE identifies `imagery.rvi` and `resources.rvr` as graphics inputs. [S14][S14], [S13][S13] | Verify independently; do not generalize to all similarly named files; OPEN-003. |
| Sprites/images | IgorZyktin documents single-frame and multi-frame I2D conversion. [S12][S12] | Palettes, transparency, compression, frame pivots, depth/occlusion and bounds; OPEN-004. |
| Models/animation | Asset Studio advertises I3D character geometry, textures and animation. This is an author capability claim, not a verified layout. [S14][S14] | Coordinate system, attachments, animation events, equipment skins and blend behavior; OPEN-004. |
| World maps | PJ describes placing tiles in X/Y/Z at numbered levels, saving maps and testing them in-game. [S09][S09] | Sector naming, geometry/depth/collision records, object links and writer invariants are undocumented here; OPEN-005. Automap images are not world geometry. |
| Scripts/definitions | A firsthand GOG report describes editable `rules.def` parameters and campaign scripts in the module. Asset Studio advertises DEF and S browsing. [S08][S08], [S14][S14] | Grammar, trigger scheduling, persistent variables, command semantics and object references; OPEN-006. Do not copy scripts into this repo. |
| Saves/characters | Manual distinguishes session and character persistence; Asset Studio mentions CHR files. [S15][S15], [S14][S14] | Complete save family, checksums, inventory/world state, version migration, import/export; OPEN-007. No binary layout verified. |
| Audio | Asset Studio reports WAV effects, MP3 speech and OGG music. [S14][S14] | Confirm containers **and codecs**, sample rates, looping, voice/area associations, archive placement and GOG track mapping; OPEN-008. |
| Video | Asset Studio reports SMK movies. [S14][S14] | Smacker is a candidate, not yet an owner-copy codec finding; verify headers, streams, audio codec and synchronization; OPEN-009. Do not assume Bink, AVI or generic FFmpeg availability. |
| UI/fonts | Asset Studio advertises DAT UI resources and font glyph viewing; RevenantRE explicitly distinguishes image DAT from map data. [S14][S14], [S13][S13] | Resource identity, glyph metrics/encoding, text layout, hit regions, animation and localization; OPEN-010. |

S14's counts and decode percentages are deliberately not acceptance evidence. Its
original-source provenance means its detailed schemas, snippets and algorithms must
not enter implementation notes. S12's archive claim has independent owner-file tests
pending; S08 uses the loose term PAK, so container identity stays open.

## 4. Observable gameplay baseline

The Eidos catalogue describes a role-playing action game led by Locke D'Averam,
with exploration, puzzles, animated 3D characters and multiplayer for up to four.
These are marketing statements, not a complete object or level census. [S02][S02]

Firsthand reviews describe combat combinations, defensive movement, finishers and
training from Jong; magic uses combinations of talismans. RPGFan describes twelve
talismans and skills improving through use, including lock-picking. Equipment can
alter character appearance. These establish feature families; exact moves, recipes,
rates and asset lists require **OPEN-011 / OWN-2**. [Ars gameplay review][S03],
[RPGFan review][S16], [Just Adventure review][S17]

The public GOG page advertises thirty advancement levels; this is not a count of
world maps. [S01][S01] Michael Walsh's walkthrough provides a separate cataloguing
lead for campaign progression, equipment and magic; its tables and narrative are
not copied or treated as owner-edition ground truth. [Walkthrough][S18]

## 5. Original multiplayer: facts and limits

**Capacity and roster:** Eidos advertises up to four players. A firsthand Ars review
lists **Locke, Navarro, Morganna and Bayne**; a GameSpot preview gives the other
three as **Navarro De Vray Al Xace, Morganna Niedra Castillian, and Bayne “Ironhand”
Van Gellan**. Preview spelling and final class/stat details need confirmation from
the GOG selection screen (**OPEN-012**). Four character archetypes do not establish
whether duplicates are allowed. [S02][S02], [Ars multiplayer review][S19],
[GameSpot preview][S20]

**Modes:** Ars reports player combat and cooperative monster fighting but says its
reviewed version does not support the single-player story cooperatively. The 1.22
patch description later advertises cooperative support without enumerating its
campaign coverage. Preserve this version distinction: **full campaign coop, exact
module list, scoring/team variants and GOG behavior remain OPEN-013**. Do not invent
capture-the-flag, a dedicated coop campaign or a fixed deathmatch score limit.
[S19][S19], [patch description][S05]

**Manual checklist (printed pp. 71–82, PDF indices 69–80; translated summary):**
Characters can be created, edited, deleted and password-protected. Selection displays
portrait, name, group, class and level. Creation exposes class cycling, gold,
experience, attributes, skills and equipment. Sessions select modules or saves.
Host controls cover character/equipment editing, corpse looting, monsters, inspection
and player killing. Inspection/killing can be compulsory, forbidden or player-selected.
Resurrection offers group/start locations with configurable experience penalties.
Admission supports passwords, host approval, level limits and stripped equipment with
starting gold. In-game controls include separate session/character saves, editing,
inspection, accept/reject, closing admission, user information, groups with passwords
and colors, group departure and chat. The manual describes deathmatch through the
player-killing option. This list is documented behavior, not confirmation that all
controls function identically in 1.22L. [German retail manual][S15]

Internet/modem/LAN and Mplayer are historical connection paths reported by the
reviews/preview. They are **not** proposed port features. Local seats replace remote
participants; session rules and content remain parity obligations. [S19][S19],
[S20][S20] OWN-3 must walk every lobby and in-session page, including fields absent
from the web excerpts, and determine pause, death, persistence and progression behavior.

## 6. Original editor and modding situation

A firsthand GameSpot review says the game includes a map editor. PJ's tutorial
documents F12 entry, tile selection and cloning, grid control, one-step undo,
deletion, XYZ positioning, map save, a player placement/play-test workflow, colored
lights, ambient light and object locking. It also distinguishes some demo limits.
This is evidence of an embedded editing workflow, not proof of a standalone SDK
distribution or the first patch that exposed it. [Review][S21], [PJ tutorial][S09]

A 2015 GOG user reports enabling the editor through the launcher's Advanced Options.
Their impression that campaign editing might be restricted is explicitly uncertain.
The owner's build must resolve launch paths, available tools, read/write behavior,
demo/retail distinctions and script editing integration (**OPEN-014 / OWN-4**).
[Firsthand GOG report][S08]

A March 2026 community request identifies historical Cinematix downloads titled
**Revenant File Format**, **Scripting Reference**, an **I3D exporter plugin**, and
a **Reset Vertices plugin**. A follow-up claims recovery of the documentation but
not the exporter. The cited Wayback download page could not be fetched in this
survey. These are attributed recovery leads, **not verified specifications or
licensed tools**; no binaries or recovered documents were imported. [Recovery
discussion][S22], [unavailable archived download index][S23]

Community asset viewers and converters are established above. A complete independent
community map editor with demonstrated retail-compatible writing was **not verified**.
No public source consulted establishes a complete sector writer, collision writer or
trigger serialization contract. OWN-4 must produce read/edit/save/reopen observations,
with differences reduced to prose facts. The first-class editor cannot be scoped down
to an automap viewer.

## 7. Source and licence register

All links accessed or queried 2026-11-17. “Not established” means no licence grant
was verified; it does not mean public domain. Source facts are paraphrased in our own
words. No article, manual, game script, tool code, data table, image or binary is
reproduced. The project's CC BY 4.0 licence applies to our documentation, not to the
linked works or game content. Primary author reports are preferred for technical
leads; code-derived internals remain excluded even when a page is publicly readable.

| ID | Source | Rights/licence and evidence role |
|---|---|---|
| S01 | [GOG catalogue][S01] | Commercial catalogue/game notice; Square Enix Limited attribution; no content reuse grant. |
| S02 | [Eidos catalogue scan][S02] | Publisher-authored historical brochure; proprietary, archive mirror. |
| S03 | [Ars gameplay review][S03] | Carl Salminen's firsthand review; copyrighted editorial. |
| S04 | [GOGDB][S04] | Independent metadata index; licence not established; not owner manifest. |
| S05 | [1.22 patch mirror][S05] | Attributed developer patch description, community mirror; proprietary patch. |
| S06 | [Patches Scrolls index][S06] | Mirror inventory, not a guarantee of patch provenance. |
| S07 | [WineHooks author changelog][S07] | Primary project description; code licence not audited. |
| S08 | [GOG modding report][S08] | Firsthand user observations; no reuse licence established. |
| S09 | [PJ editor tutorial mirror][S09] | Primary tutorial attributed to PJ; licence not established. |
| S10 | [Revisited GOG announcement][S10] | Primary author announcement; original source deliberately not linked. |
| S11 | [Revisited community introduction][S11] | User/author posts; authorship claims attributed, no licence inferred. |
| S12 | [IgorZyktin documentation][S12] | Primary tool documentation; licence not established, no code reuse. |
| S13 | [RevenantRE description][S13] | Primary attempt description; source-derived, excluded from implementation. |
| S14 | [Asset Studio description][S14] | Primary capability claims; source-derived, attribution error, unverified licence. |
| S15 | [German manual mirror][S15] | Original manual, proprietary; translated factual summary only. |
| S16 | [RPGFan review][S16] | Brian Cavner's firsthand review; copyrighted editorial. |
| S17 | [Just Adventure review][S17] | Adam Rodman's firsthand review; copyrighted editorial. |
| S18 | [Michael Walsh walkthrough][S18] | Author's firsthand guide; copyrighted, no tables copied. |
| S19 | [Ars multiplayer review][S19] | Firsthand review of its contemporary version, not 1.22L evidence. |
| S20 | [GameSpot preview][S20] | Firsthand preview; final-edition differences possible. |
| S21 | [GameSpot review][S21] | Firsthand editor/multiplayer observation; copyrighted editorial. |
| S22 | [Tool recovery discussion][S22] | Community recollection/recovery claim; no licence established. |
| S23 | [Historical Cinematix index][S23] | Fetch unavailable; provenance lead only. |
| S24 | [Khadas specifications][S24] | Manufacturer reference for target hardware; no software-driver inference. |
| S25 | [SDL renderer documentation][S25] / [SDL licence][S26] | Official API documentation; SDL2 library uses zlib licence. |

[S01]: https://www.gog.com/en/game/revenant
[S02]: https://www.mocagh.org/miscgame/eidos-catalog2.pdf
[S03]: https://archive.arstechnica.com/reviews/1q00/revenant/revenant-1.html
[S04]: https://www.gogdb.org/product/1207665803
[S05]: https://www.moddb.com/downloads/revenant-v122-patch
[S06]: https://www.patches-scrolls.com/search.php?game=Revenant
[S07]: https://daniel-lobo.github.io/
[S08]: https://www.gog.com/forum/revenant/is_this_game_at_least_somewhat_moddable
[S09]: https://www.moddb.com/games/revenant/tutorials/using-the-editor
[S10]: https://www.gog.com/forum/revenant/revenantrevisited_getting_the_game_to_run_again_from_source_on_modern_hardware/post2
[S11]: https://www.reddit.com/r/revenantrevisited/comments/1sr0g2g/welcome_to_rrevenantrevisited_introduce_yourself/
[S12]: https://github.com/IgorZyktin/Revenant#readme
[S13]: https://github.com/depy/RevenantRE#readme
[S14]: https://github.com/chrisdev1187/Revenant-Asset-Studio#readme
[S15]: https://www.mogelpower.de/manuals/Revenant_Handbuch.pdf
[S16]: https://www.rpgfan.com/review/revenant/
[S17]: https://www.justadventure.com/1999/10/25/review-revenant/
[S18]: https://www.neoseeker.com/revenant/faqs/37958-walkthrough.html
[S19]: https://archive.arstechnica.com/reviews/1q00/revenant/revenant-2.html
[S20]: https://www.gamespot.com/articles/revenant-preview/1100-2563210/
[S21]: https://www.gamespot.com/reviews/revenant-review/1900-2532793/
[S22]: https://www.reddit.com/r/OldPCGames/comments/1s35fel/looking_for_lost_revenant_1999_modding_tools_from/
[S23]: https://web.archive.org/web/20001002224013/http://www.cinematix.com/download.htm
[S24]: https://dl.khadas.com/products/vim1s/specs/vim-series-comparisons.pdf
[S25]: https://wiki.libsdl.org/SDL2/SDL_CreateRenderer
[S26]: https://www.libsdl.org/license.php
