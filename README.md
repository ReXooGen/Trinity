# Trinity — Crimson Desert (vTweak by Lian)

Trinity is an in-game DirectX 12 mod menu for **Crimson Desert**, originally created by **XeTrinityz**, with vTweak maintenance by **Lian**. The current **v1.4.4** work targets **TU 2.07.01 (PE 1.0.0.4014, Steam build 27311695)**. Older layout/signature branches remain in the source; they are not a guarantee that every feature works on every earlier title update.

> **Compatibility status for 2.07.01.** Native contracts are recovered and integrated, the normal x64 ASI is built, focused regression fixtures pass, and the production metadata resolvers pass against the correctly mapped installed PE without executing game logic. **The new 4014 build has not been run in game**: save persistence, visuals, transitions and effect stacking are not gameplay-validated. See the single [compatibility evidence matrix](TU200_RE_NOTES.md#13-tu-20701-pe-1004014--contract-matrix) and [final validation record](work/compat-4014-validation.md). The v1.4.3 entries below are historical TU 2.04.02 results.

> **Single-player use only.** Do not use this project in online or anti-cheat-protected modes. This community project is not affiliated with or endorsed by Pearl Abyss.

> **Local build safety — do not enable No Bounty.** The [reported crash](work/wanted30-session.md) remains unresolved. If the setting was saved, close the game and set `noBounty=0` in `Trinity.ini` before starting it again. The DLC work makes no changes to No Bounty code.

---

## Screenshots & In-Game Previews

| Player Menu | Travel & Destination Teleport |
| :---: | :---: |
| ![Player Menu](images/image.png) | ![Travel Menu](images/image2.png) |

| Inventory & Max Stack Size | World & Game Speed Control |
| :---: | :---: |
| ![Inventory Menu](images/image3.png) | ![World Menu](images/image4.png) |

| System Settings & Themes | Equipment Enhancer & Sockets |
| :---: | :---: |
| ![System Menu](images/image5.png) | ![Edit Equipment](images/image6.png) |

| Unlimited Custom Bookmarks | Storage Filters & Item Editor |
| :---: | :---: |
| ![Saved Locations](images/image7.png) | ![Storage Editor](images/image8.png) |

---

## What's new in v1.4.4 — TU 2.07.01 compatibility

Targets **PE 1.0.0.4014, Steam build 27311695**. These are native-contract and implementation changes, not an in-game validation claim:

- **Exact version admission:** the actual 4014 resource version reports `TU 2.07.01 (Active)`. Unknown revisions, including 3700 and 4015, remain unsupported; the overlay can open, but gameplay hooks and mutation paths are disabled.
- **Combat and world anchors:** just-window timing, damage-event identity/fields, frame timer and getter-based weather intensity use recovered 4014 contracts. Unproven render-sun clamps and raw cloud/wind/fog node writes are disabled on this target.
- **Native inventory creation:** uses the native constructor, authority-issued instance ID, planner, bucket routing, holder flag and five-argument bucket commit for distinct validated server/client holders. Legacy raw append/merge and client-only fallbacks are excluded from the 4014 path. Both TLS selectors are independently saved and exactly restored, including rollback after a partial switch.
- **Authored item and character names resolved:** canonical lowercase names are hashed into a published authored-name map, which supplies the **actual numeric key**; a separate numeric-key map supplies the resident row. Hashes are not treated as row keys. Owned, binding-validated name snapshots avoid a reverse map scan for every catalog row.
- **Equipment identity and refresh:** COL-free Client/Server/Common classes are recognized through exact constructor-derived vtables plus owner backlinks. The capture hook forwards the proven four-argument native batch unchanged. Changed client refinement/socket additions queue one two-argument refresh on the game thread; removals and unchanged retries do not trigger empty-old reapplication.
- **Fast-travel catalog:** resolves curated names through the authored-name map and then the numeric scene-key map, reads `0xC0` nodes, uses the native transform result, and applies verified area-name/AABB layouts. Queued travel revalidates the current scene and node before dispatch.

**Deliberately unavailable on 4014:** unverified render-sun clamps, raw atmosphere nodes, the unproven pet-limit key override, the misidentified trust-popup cave, and unrecovered auth-pin/protection paths. Existing relationship polling remains separate from the disabled popup hook; no4014 in-game trust result is claimed.

Local evidence and limitations are recorded once in [TU200_RE_NOTES.md §13](TU200_RE_NOTES.md#13-tu-20701-pe-1004014--contract-matrix). The normal x64 ASI now compiles, **eight distinct targeted suites ultimately pass**, and actual-version/mapped-metadata checks pass. This is not a full-suite or gameplay result; the [final validation record](work/compat-4014-validation.md) identifies the binary and records the corrected character-fixture rerun. No game launch or installation/deployment was performed.

**New startup follow-up build:** [startup warning follow-up](work/compat-4014-startup-followup.md) records the 4014 legacy transaction-hook skip, actual native capture-status guards, seven passing installer scenarios and one local-only ASI build (SHA-256 `23C675DE7F3A08A6A30BF050B250847F7389568E8F2CC2F87E4166827A2673E4`). The validation record and its `C3B4…3676` hash above describe the **earlier artifact**; its eight-suite results were not rerun for this follow-up. The user's log observed Ready/Overlay ready on that earlier build, not successful gameplay edits or save persistence; the new artifact has not been deployed or run in game.

**Controlled identity and stamina follow-up:** the published CharacterInfo/ItemInfo descriptor has a final derived vtable, not its temporary base type. The corrected constructor-bound profile restores exact native identities without weakening owner/row guards. PE4014 stamina uses the proven native `StatusInfo` row25; older row policy is retained for earlier versions. Actual mapped-PE/editor-consumer fixtures cover all three protagonists and client-only render replicas; narrow stamina commit/pin tests pass. See [root causes, read-only live evidence, local ASI and limits](work/controlled-identity-fix.md) and the [inventory/UI diagnosis](work/inventory-surface-diagnosis.md). That follow-up was a local build, not a deployment or gameplay validation.

**Earlier Add Item repair (superseded runtime conclusion):** the shared cache, native realm pair, authority allocator and bounded single/bulk queue changes are recorded in [the earlier repair](work/additem-fix.md). Its stubbed name-reader fixtures did not prove that the current native authored map could publish; the user's subsequent failures on the matching installed build remained real.

**Trust accepted by owner on prior deployed8A:** diagnostic capture proved the NPC dialogue `+5` was native **Talk14**, rejected by the earlier Greet1/Present2-only gate. The corrected policy admits **1/2/14 only**, preserving caller/owner/native-clamp guards and exclusions. After corrected8A installation and verified startup, the user explicitly confirmed **“oke sudah bisa”**. This is accepted owner-reported Trust success on that prior artifact, not gameplay verification of the newly installed BCD build, a new agent-driven retest, separate Gift-result claim or save/reload verification. See [observed cause, RED/GREEN and owner confirmation](work/trust-observed-source-fix.md).

**Current Add Item authored-key follow-up:** fresh read-only PID13048 evidence identifies a legitimate UTF-8 authored key (`goblin_merchant_fabric_armor_Ⅲ`, node4207) rejected by the ASCII-only published-name reader, aborting the whole snapshot before Acorn Mace row6551 (`cecilia_kokes_onehandmace`, key1001146). The minimal reader correction preserves native bytes and all structural/string/binding guards. A real-reader queued-consumer regression fails before and passes after the correction; narrow shared native-key tests also pass. See [exact native bytes, hashes, module identity, tests and limits](work/runtime-key-followup.md). These local tests do not claim game-native creation or save/reload persistence.

**Prior owner-tested Trust artifact — historical:** x64 **8A17C7EB00E557B4EC73495A3F308951CF338B5D47BACF3902F3B5FF1C89CA69**, **2,623,488 bytes**, linked2026-12-12 23:03:40 UTC, was safely installed with the game closed under approval: [build](work/runtime-corrected-build.log), [metadata](work/runtime-corrected-artifact.json), [deployment/backup](work/trust-corrected-deployment.md), [loaded-module/startup proof](work/trust-corrected-startup-watch.json). The user subsequently confirmed Trust works. This is not the current installed artifact: the active `bin64/Trinity.asi` was already absent before the combined installation below, so no previous ASI backup could be created for that installation. Disk state had changed since the historical8A deployment; its cause was not established. Save/reload effects remain unverified.

**Earlier local marker-state + World-icon build — superseded, not installed:** the user's no-marker spam exposed movement/route captures resurrecting a cleared waypoint. PE4014 now treats the native UI waypoint as decisive, rejects cleared/unreadable state without fallback, revalidates queued map-pin requests before position writes, and leaves generic position updates unclassified as pins. Actual consumer RED/GREEN passes; the World tab uses a verified native compass atlas rectangle ([isolated DrawIcon image proof](work/world-icon-render-proof.png), [proof log](work/world-icon-proof.log)), not new gameplay pixels. See [marker native proof/regression](work/marker-state-fix.md), [earlier build](work/marker-world-build.log) and [artifact identity](work/marker-world-artifact.json): x64 **2,622,976 bytes**, SHA256 **67B27A6844EABB879B5A9417AED0BD1691F2BFF197D555FD3FF605185C246032**, linked2026-12-12 23:51:24 UTC. These changes are included in the combined No Bounty build below. That marker build predates the DLC tab.

**Current installed No Bounty + marker-state + World-icon build — file-level verified, runtime failure observed and unresolved:** enabling No Bounty requests the game's actual **current-faction forgiveness** on the next valid game tick, including native pursuit/witness cleanup and client notification, with `payPrice=0` (no money deduction). A local-player-only native registration gate rejects new crime production before records, score and add notifications are created; OFF and other actors retain native behavior. It no longer relies on a read-only wanted aggregate or static WantedInfo prices on PE4014. **The approved BCD runtime evidence does not establish that immediate clear works:** with No Bounty enabled, `Trinity_Crash.txt` records PID22692/TID1740 at 11:33:47 (the log handler is 11:33:48.200) faulting at `142EC907A` with a write to `NULL+0x2B8`; the native serializer's TLS+0x260 context was absent and the client notification did not complete after base selected-faction ledger/transient cleanup. Both realms were empty only in a later 12:04:53 snapshot, so fault-time HUD/state and durable outcome remain unproven. **No safe scheduler or functional correction has been proven; do not re-toggle or reproduce on BCD.** See [observed runtime evidence](work/wanted30-session.md), [static context trace](work/wanted30-context.md), [implementation and limits](work/no-bounty-fix.md), [static native evidence](work/no-bounty-native-evidence.md), [build log](work/no-bounty-build.log) and [artifact identity](work/no-bounty-artifact.json). The unchanged x64 artifact from `build-clean/Trinity.asi`, **2,630,144 bytes**, SHA256 **BCD81EA13253534B57886F29A48EC09A3CDF3E995576E60852DA8F4A65993594**, linked **2026-12-13 00:11:06 UTC**, was installed under approval to `bin64/Trinity.asi` at **2026-12-13 00:45:59.498737 UTC** with the game closed and final identity verified: [deployment report](work/combined-build-deployment.md), [machine-readable evidence](work/combined-build-deployment.json). The destination was absent before installation; the unique backup folder is empty, no old8A backup was fabricated, and historical `Trinity.asi.old` was untouched. Closed-game rollback returns to that absent-file state by removing this installed ASI, not restoring a nonexistent backup. No game launch, input or native call was performed; the owner should not restart this artifact to reproduce the failure. Startup/hook readiness alone would not prove gameplay success; BCD Trust behavior and save/reload persistence also remain unverified.

**Read-only DLC browser — local Release:** the [x64 build](work/dlc-build.log) succeeded with extended hooks **OFF**, and two targeted DLC CTests passed. The [local ASI](build-clean/Trinity.asi) is separate from the BCD deployment above. DLC evidence is offline only; no installation or in-game validation is claimed. See [browser usage](#dlc-content-browser) and [coverage and limits](HANDOFF_CHARTING_THE_UNKNOWN.md).


## What's new in v1.4.3 — November 1, 2026 (historical — last live-validated target)

TU 2.04.02 (PE 1.0.0.3446) compatibility, built on **lucasfelipe24**'s PR #2 re-derivations and validated live in game (sessions of Oct 31, game EXE 3446):

- **Fixed: equipment dye not rendering** — the render-component validator required a part map at `resource+0x78`, which the update turned into a float pair in the very client replica the editor resolves. The context chain is now the discriminator; dye applies instantly on equipment and mounts again.
- **Fixed: equipment edits reporting "incomplete"** despite visibly applying — the sync now accepts the edit once both realm components verify (the holder-scan requirement could never complete on 3446 because transaction epochs churn constantly).
- **Fixed: Slot Size showing the old denominator** — the storage UI renders `used / _defaultSlotCount`; the default column is now raised together with the max column and the bucket caps (all 18 buckets verified at 700 in memory).
- **Fixed: Game Speed silently inert** — the engine moved its frame-time struct (`appMgr+0x68`, delta `+0x6C`, scaled `+0x68`); offsets re-derived from the engine's own body behind the installed hook.
- **Fixed: crash when changing graphics options** (frame generation toggle, resolution) — the overlay now releases its swapchain references before the game recreates the chain (ported from patoangolano's fork; commit `6d81c98`).
- **Fixed: Trust Multiplier** — the first trust gain of every relationship passed unscaled through the seeding branch, and the menu wrongly claimed the feature was unavailable on 2.04 (the SetNpc/SetPet hooks are gone, but the component poll works). Baselines now snapshot on enable and the poll runs at 120 ms.
- **Fixed: a silent tick kill** — all inventory upkeep shared one SEH frame, so a recurring fault in the tracker/repair stages stopped Stack Size and Slot Size application entirely. Each feature now runs in its own frame.
- **Known limitation**: Add Item creates the item client-side, but the server-realm write is still skipped on 3446, so the item is wiped by the next server reconcile (character switch, save/load). The native create path is identified and queued as the next work item.

*Charting the Unknown* correction: the earlier analogy to player and mount stats did not establish DLC ship HP or diving oxygen. Neither has a verified live mapping or a control in the DLC browser.

Historical live-validation build: **`Oct 31 2026 23:54:41`** on TU 2.04.02. This is not the current 4014 artifact or its build stamp.

## What's new in v1.4.1 — September 16, 2026

- **Material and condition controls now apply**: changing either control queues a dye retouch after a **350 ms debounce**. Single-zone and **All zones** edits preserve each dyed zone's own color; changing material leaves its condition intact, and vice versa. Material **0** uses the natural-material sentinel (`0xFFFF`) instead of template 1.
- **Named Dye Profiles**: save, preview, apply, rename, overwrite, and delete appearances, including all 12 zones, material, condition, and natural zones. Profiles are compatible with the same equipment type, game revision, and player/mount mode.
- **Equipment edit scheduling**: refinement and Abyss Gear edits use identity-stamped requests. Holder scans resume in bounded slices, unchanged readbacks no longer force repeated UI rebuilds, and equipment-profile disk writes run on a value-only worker.
- **Reload-aware stats**: player/mount stat discovery follows the current native array and count, including distinct client copies, rather than assuming a fixed 64-entry array.
- **Mount dye visuals**: resolve the mount's own client equipment and apply one channel per visit. Status distinguishes a requested visual refresh from a data-only result.
- **Optional performance diagnostics**: **SYSTEM → Performance Diagnostics**, default **OFF** (`perfLogging=0`).
- **Overlay synchronization**: four submission slots fence allocator/upload reuse independently of the swapchain's back-buffer index.

Historical TU 2.04.02 gameplay build: **`Sep 16 2026 22:27:27`**, SHA-256 `54D518FB2C26C1ACCCFF3421DC20C123E27049B90F8D98B545E9513B29A92772`, MD5 `4BB83BE9C2E1594B0B565E706E7209E2`. All **10 CTest suites** passed for that build — adds `TrinityDyeEditorTests` and `TrinityCharacterIdentityTests` for the Dye Equipment NPC-misidentification fix (native character identity via `owner+68 → sub+20 → status+30 → characterinfo` exact-key lookup, snapshot-item locking, `SlotInfo::SameTarget`). These are local checks; in-game retest for the new artifact is still pending. See the [material fix report](2026-09-16_fix-dye-material-report.md).

## Earlier release notes

The following entries describe earlier releases. Current behavior and limitations are documented above and in the usage sections below.

### v1.3.2

- **New Combat Feature: Easy Parry (Just Guard)**:
   - Added guard-timing assistance; the current build uses the native just-window evaluator and damage-assist branches.
- **New Combat Feature: Easy Evade (Just Evade)**:
   - Added evade-timing assistance while the matching input is active/recent.
- **New Feature: No Bounty (Crime & Bounty Neutralizer)**:
   - Historical wanted-state and static-price overrides; PE4014's intended native current-faction forgiveness and scoped crime-production rejection remain documented above, but the approved BCD runtime evidence records an unresolved native serializer-context fault, so no gameplay correction or immediate-clear success is proven. The misidentified register-crime-event hook remains disabled.
  - Preserves full vanilla combat behavior and mortality so NPCs and enemies can still be fought and defeated normally.

- **Universal Table Resolver for TU 2.00.01 (PE rev >= 2625)**:
  - Modernized scanner to detect `sub rsp, 50h` table prologue structures and opcode-relative table globals (`WantedInfo`, `tribeinfo`, `iteminfo`, etc.).
  - Added continuous per-frame upkeep so mod overrides seamlessly persist across fast travel and zone transitions.

---

### v1.3.1

- **Critical CTD Fixes & Engine Hardening**:
  - **Fixed NPC Greeting / Interaction Crash (`Trinity.asi+0x19160`)**: Completely replaced inline code patches with SEH-guarded MinHook trampolines and robust pointer validation for quest and transient NPC records.
  - **Weapon Swapping Race Investigation (`CrimsonDesert.exe+0x121F192`)**: Separated gameplay mutation from rendering work. Current refinement/socket writes are queued, while UI reads use owned snapshots and fresh target validation at enqueue/apply.
  - **Character Switching Stability**: Improved character routing and guarded access; current reload handling additionally verifies native ownership and current-world membership.
- **Smart Equipped Gear Protection**:
  - Equipping weapons, armor, or accessories no longer falsely registers them as "Sold / Discarded" in the *Restore Lost & Sold Items* menu.
  - Automatically filters actively equipped gear on Kliff, Damiane, and Oongka from the buyback list.
- **Live Self-Healing Item Icons & Side-Panel Tooltips**:
  - Automatically queries the engine's live item definition tables (`IconForTypeId`) to heal corrupted or truncated icon strings from disk history, restoring full high-resolution artwork for all equipment and quest items.
  - Side-panel tooltip preview cards now render reliably for every selected item.
- **Proportional Trust Multiplier Scaling**:
  - Added gain scaling for gifting/feeding. The current UI offers 1.0x–25.0x and the setter implementation clamps the resulting trust value to 0–100.
- **Native Engine Game Speed Scaling (`hkFrameTimerUpdate`)**:
  - Replaced legacy fixed-timestep overrides with native engine frame timer scaling.

---

### v1.3.0

- **Crimson Desert TU 2.00.00 – 2.00.01 Full Support**:
  - Updated memory offsets, structures, and function signatures matching the major Title Update 2.00 overhaul.
  - Re-anchored item reflection tables (`iteminfo`, `ItemGroupInfo`, `stringinfo`, `Inventory`, and `TrItemValue` constructor) for seamless Add Item spawning.
- **Expanded Multi-Language Support**:
  - Added full native translations for: **English**, **German (Deutsch)**, **Spanish (Español)**, **French (Français)**, **Indonesian (Bahasa Indonesia)**, **Japanese (日本語)**, **Korean (한국어)**, **Portuguese - Brazil (Português - Brasil)**, **Russian (Русский)**, and **Simplified Chinese (简体中文)**.
- **Enhanced Character Resolution**:
  - Introduced multi-anchor character-manager verification; the current source uses nine anchors plus runtime ownership checks.

---

### v1.2.4

- **Smart Lost & Sold Items Tracker (Buyback & Recycle Bin)**:
   - Added differential quantity tracking with equipped-item checks; detected losses are labeled Sold / Discarded, without capturing the exact native transaction cause.
  - One-click restoration per item or bulk `>> Restore All Lost & Sold Items <<`.
  - Persistent disk storage (`Trinity_LostItems.txt`) so your buyback history persists across game sessions.
- **Quest & Special Item Catalog Archive**:
  - Dedicated searchable archive for 50+ Bounty Notices, Lore Documents, Recipes, Quest Keys, Relics, and Unique Gear.
- **Legacy Layout Support**: Added version-dependent inventory slot strides. Current TU 2.02 equipment tables use a separate, validated `0xD0` layout.
- **Runtime Binary Fingerprinting**: Live in-memory machine code scanner to accurately identify and display active Title Updates (e.g. `TU 1.18.02 (Active)`).
- **Cross-Slot Controller Free Flight**: Polling across controller slots 0 through 3 for robust multi-controller and PS5 pad support.
- **Dedicated Submenus**: Integrated **Money & Currency**, **Abyss Items & Artifacts**, and **Restore Items** submenus.
- **Memory Access Hardening**: Added guarded reads/writes. Current validation also checks native class identity, owner backlinks, allocation layout, and transaction state; SEH alone cannot establish that a pointer is the right target.

---

### v1.2.3

- **Infinite Mount Stamina TU 1.18+ Fix**: Restored full infinite stamina support for horses, mounts, and dragons while galloping and sprinting.
- **Continuous Stamina & Spirit Auto-Refresh**: Refined stat commit interception so any consumed player or mount stamina and spirit instantly refreshes back to 100% full capacity in real-time.
- **Elemental Gauge Handling**: Separated heat/frost accumulation from vitals. Current code treats **48/49 as heat/frost**, not stamina; older ID lists must not be used as universal stat mappings.
- **Native Weather & Environment Controls**: Added time of day and weather modifiers under the **WORLD** tab.
- **Protagonist Scanning Stability**: Hardened `TickResolveSelf` vital chain validation to eliminate access violation crashes in crowded NPC areas.

---

## Features

- **Player & Combat**: God Mode, Infinite Stamina, Infinite Spirit, Easy Parry (Just Guard), Easy Evade (Just Evade), Super Jump, Super Run, Free Flight, One-Hit Kill, No Fall Damage, Damage Multipliers, and Trust Multipliers.
- **[DLC content browser](#dlc-content-browser)**: browse all indexed records, follow supported links and inspect tables and archive paths without changing game state.
- **Travel**: 
  - One-Click **Teleport to Map Marker**.
  - Fast Travel database grouped by region and POI type (fast-travel nodes, chests, ores, shops, dungeons).
- **Inventory & Bounty**:
   - **No Bounty (PE4014)**: requests current-faction forgiveness and rejects new local crime registration while enabled; the approved BCD runtime has an unresolved native serializer-context fault, so no immediate clear is claimed. Cleared state may persist in saves; OFF does not restore old bounty.
  - Live Inventory Editor with storage & category filters, full-text search, and Set All quantities.
   - Searchable Add Item catalog for equipment, consumables, and special items. Catalog visibility does not establish that every spawned item supports every native game operation.
  - Smart Lost & Sold Items Tracker (Recycle Bin / Buyback) with one-click restore.
  - Max Bag Space & Max Stack Size overrides.
- **Equipment & Customization**:
   - RGB dye, material/condition retouch, player/mount targets, and named Dye Profiles.
   - Queued Abyss Gear socket edits and refinement changes, with client/server synchronization results.
- **World & System**:
  - Time of day, weather, and game speed scaling.
   - Keyboard and controller navigation, including XInput and native supported PlayStation controllers, with custom keybinds. Mouse-look remains available to the game.
  - Clean DirectX 12 Dear ImGui overlay with decoded `.paz` item icons.
   - DX12 swapchain wrapping intended to composite before Frame Generation, with fenced submission/upload reuse. Compatibility depends on the rendering setup.

---

## Installation

1. Install a compatible **ASI Loader** for Crimson Desert (e.g. `dinput8.dll` or `winmm.dll`).
2. Copy `Trinity.asi` into the game root directory (where `CrimsonDesert.exe` is located) or into your loader's `plugins/` folder.
3. Launch the game and load your save.
4. Press **Insert** (Keyboard) or **LB + D-pad Down** (Controller) to open the Trinity menu.

Close the game before replacing an ASI. Keep one active copy in the loader's search paths. Runtime settings are written to `Trinity.ini`; the example file is [config/Trinity.ini.example](config/Trinity.ini.example).

**Language:** English is built in. For other languages, place loose `Trinity_*.ini` files beside `Trinity.asi` or in its `Languages/` subfolder, then select **SYSTEM > Language**. A file beside the ASI takes precedence over the same filename in `Languages/`. Menu translations do not turn authored names or numeric text IDs into localized game text.

## DLC content browser

Tab order: **Player | DLC | Inventory | Travel | World | System**.

1. **All records** lists every indexed header record, including unnamed rows, duplicate keys and records with no decoded fields. **Items & Equipment**, **Ships, Vehicles & Crew**, **Regions** and **Quests, Groups & Gauges** start with all records in their respective tables. Focused filters are optional. Item groups and categories come from the full item list. To include unclassified items, choose **All records**, **All groups** and **All categories**.
2. Follow **References** or **Linked from** to explore decoded links. Unresolved keys and base-game labels do not establish a unique DLC target. **Record Details** shows available fields, source files, header ordinal, byte ranges and readability.
3. **Catalog & Sources** includes every indexed table and archive entry, even when the contents are unreadable. An unknown row count does not mean an empty table. Check coverage and issues there.
4. Search accepts up to 47 UTF-8 bytes. Type `#123` to find every record or reference with numeric key `123` in the current selection. Keys are table-specific, so check the table and header ordinal to tell matches apart. Plain `123` also matches text. To find an archive path, enter part of it in **Search all** or **All archive entries**. **Mechanics** matches record names, not verified stats or gameplay parameters.

The DLC tab cannot grant items, spawn vehicles, teleport, change quests or alter licensing. A catalog entry does not prove entitlement, ownership, activation, override precedence or DLC exclusivity.


**Offline coverage:** On the [audited installation](work/dlc-source-audit-final.log), the [Indonesian browser](work/dlc-menu-installed-id-final.log) lists 239,010 records across 39 manifests, 313,496 archive entries and 141 tables. You can find the 8,831 additional records in `characterappearanceindexinfo` and `npcfriendlyinfo` under **All records**, even when they have no name. Search with `#` followed by the full decimal key, up to `#18446744073709551615`.

Of these records, 60,618 show some decoded fields and 178,392 show header information only. **Decoded** can mean a subset. `gamestartinfo` has no paired body and remains listed without records. Opaque, unsupported and encrypted entries are not fully decoded. In an [earlier measurement](work/dlc-catalog-check.log), indexing peaked at 6.70 ms per step, above the 2 ms target. The [warm UI fixture](work/dlc-shell-check.log) peaked at 0.014 ms CPU time on the root page, not a full-data or in-game frame time.

## Dye equipment, material, and profiles

1. Open **Dye Equipment** for a character, or the mount dye menu, and select a piece.
2. Choose a **Dye Zone** or **All zones**, then select a color swatch. Custom RGB is available under **Custom Color**.
3. Change **Material** (0 = natural, 1–10 = template IDs) or **Condition %** (100 = pristine, 0 = worn). After about 350 ms without another adjustment, the selected **already-dyed** zones are retouched while retaining their individual colors.
4. For an undyed/cleared zone, choose a color first. The selected material/condition accompanies that next color. A busy queue or changed equipment produces a retry message rather than silently applying to another piece.

Appearance varies by mesh and available native material definitions; a completed native call does not prove every material looks different on every piece.

**Dye Profiles** is inside the selected piece's dye menu. Enter a name and choose **Save Current Dye**. Select a saved profile to preview zones, apply, rename, overwrite, or delete it. Up to **64 profiles** are stored in `Trinity_DyeProfiles.dat` beside the ASI; names are 1–63 bytes. Applying restores all 12 zones, including clearing zones saved as natural. Compatibility requires the same game revision, equipment type, and player/mount mode; the profile can be used on another instance of that type. Actions still validate the currently selected native item before writing.

`Trinity_DyeCache.dat` is the separate dye-replay cache. Historical `Trinity_EquipmentProfile.ini` stores equipment edit snapshots; automatic equipment-profile replay is disabled. These files are distinct from the game's own save acknowledgement.

## Equipment edits and diagnostics

Refinement and Abyss Gear controls enqueue work. Wait for the result:

- **Client/server copies updated**: distinct native component realms were verified; the current executor can accept component-verified synchronization without waiting for continuously invalidated holder scans. This is **not a game-save acknowledgement**.
- **Sync incomplete / data-only**: some data may already have changed; a source, replica, holder, or transaction prevented full verification.
- `edit incomplete` now includes `op`, `value`, `reason`, `ageMs`, `attempts`, `lastClient`, `lastServer`, `scans`, `cursor`, and `restarts`. In older socket logs, `level=0` did not mean refinement was reset to +0; `holders=0` meant no handled item matches, not zero inventories.

For frame drops, enable **SYSTEM → Performance Diagnostics** temporarily. `perfLogging=0` is the default. A `game-tick max/10s` column is the longest measured invocation of that subsystem during the interval, not an average or the cost of every frame. Column maxima may come from different frames and must not be added together. Reports are emitted when a measured maximum reaches 2 ms.

For spawned items that cannot be retrieved from the Kuku Pot, include the trainer/game version, item name or ID, quantity, exact failure, and a naturally obtained control. The 4014 path requires both native realm placements; older branches retain different fallbacks. Neither an **Added** message nor two successful native commits proves a subsequent save/reload or retrieval operation. The pot-specific failure remains unconfirmed.

---

## Controls

| Action | Keyboard | Controller |
| :--- | :--- | :--- |
| **Open / Close Menu** | `Insert` | `LB` + `D-pad Down` |
| **Navigate** | `Arrow Keys` | `D-pad` |
| **Select / Toggle** | `Enter` | `A` |
| **Back / Parent Menu** | `Backspace` | `B` |
| **Adjust Value / Amount** | `Left` / `Right` (hold to accelerate) | `D-pad Left` / `Right` |
| **Reset Value / Clear Field** | `Delete` | `X` |
| **Tab Switching** | `Q` / `E` or `Tab` | `LB` / `RB` |

Keybindings can be customized under **SYSTEM > Keybinds**.

`Esc` leaves text capture first, then backs out; at a tab root, Back closes the menu. Text fields are edited after activating their row.

---

## Building from Source

### Requirements:
- Windows 10 / 11 (64-bit)
- Visual Studio with **Desktop development with C++** (the build script locates installed x64 tools through `vswhere`)
- Windows 10/11 SDK
- CMake 3.20 or newer

### Build Command:
```powershell
# Run from the repository directory. Build without packaging or deployment.
powershell.exe -ExecutionPolicy Bypass -File "Build_Trinity.ps1" -Configuration Release -BuildOnly
```
The compiled normal variant is `build-clean/Trinity.asi`; its build stamp is regenerated in `src/core/build_timestamp.h`. The read-only DLC browser is included with `ENABLE_EXTENDED_HOOKS=OFF`. The separate `-WithDLC -BuildOnly` variant uses `build-dlc/` and is **not required** for browsing.

Omitting `-BuildOnly` also packages releases and attempts deployment to configured Steam/mod folders. It copies a release ASI to `build/Release/Trinity.asi`; that is not the build-only output path.

With CTest on PATH:

```powershell
ctest --test-dir "build-clean" --output-on-failure
```

The suites cover native-layout fixtures, bounded inventory traversal, dye payloads/profiles, damage policy, overlay fences, and source-level lifecycle guards. They do not run a full gameplay scenario. ImGui is pinned to `v1.91.5-docking`; MinHook currently tracks `master`, so record its resolved commit when comparing builds.

## Technical documentation

- [Investigation notes, TU 2.07.01 compatibility matrix and evidence boundaries](TU200_RE_NOTES.md)
  — § 13 is the single source for the current 4014 pass
- [Offset and data reference](README_TU200_OFFSETS.md) — 2.02 body retained as version-specific history
- [Architecture and reverse-engineering guide](REVERSE_ENGINEERING_GUIDE.md)
- [Material-control fix and test report](2026-09-16_fix-dye-material-report.md) — historical, TU 2.04 era

---

## Credits & Acknowledgments

Trinity is fully open-source under the MIT license. We gratefully acknowledge all contributors whose research and code made this project possible:

- **XeTrinityz** — Original Trinity creator and maintainer ([https://github.com/XeTrinityz/Trinity](https://github.com/XeTrinityz/Trinity))
- **Orcax1399** — Research insights credited by the original project
- **Gugi96** — Working ASI / reference research that helped guide compatibility repairs
- **slingblade2047** — Crimson Desert 1.17/1.18 compatibility work ([https://github.com/slingblade2047/Trinity](https://github.com/slingblade2047/Trinity))
- **lucasfelipe24** — TU 2.04.02 compatibility (PR #2): re-derived signatures, ItemDef/table re-layouts, the native add-item recipe, the trust component poll, pak manifest parsing, and the 2.04 revision gate ([PR #2](https://github.com/ReXooGen/Trinity/pull/2))
- **patoangolano** — TU 2.03.02 fork research ([trinity-crimson-desert-mounts](https://github.com/patoangolano/trinity-crimson-desert-mounts)); the swapchain-recreation crash fix in `6d81c98` is ported from their overlay work
- **ReXooGen / Lian** — Additional vTweak features, localization, maintenance, and the 3446 live-validation + repair pass on top of PR #2 ([https://github.com/ReXooGen/Trinity](https://github.com/ReXooGen/Trinity))

---
*Crimson Desert is a trademark of Pearl Abyss. This project is open-source under the MIT license and intended solely for single-player modding and educational purposes.*
