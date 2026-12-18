# Title Update Reverse-Engineering Notes (TU 2.07.03 / TU 2.07.01 / TU 2.04 / TU 2.02)

> **Current target**: TU **2.07.03** (PE **`1.0.0.4090`**, Steam build `27471360`) at mod **v1.4.4** — see **[§ 14](#14-tu-20703-pe-1004090--contract-matrix--live-validation)** for the active TU 2.07.03 contract matrix, live runtime VAs, and verification record. **[§ 13](#13-tu-20701-pe-1004014--contract-matrix)** retains the TU 2.07.01 (`PE 1.0.0.4014`) baseline, **[§ 11](#11-title-update-20402-pe-1003446--historical-validation-record)** retains TU 2.04.02 (`PE 1.0.0.3446`), and **§ 1–10** retain TU 2.02.00 (`PE 1.0.0.2850`, PE timestamp `0x6AA22ABB`, preferred image base `0x140000000`). The filename is retained for existing links.
>
> **Revision Ladder** (runtime fingerprint source, `src/core/version_detect.cpp`): `1.0.0.2474` = TU 1.18.02 · `1.0.0.2625` = TU 2.00.00 · `1.0.0.2658` = TU 2.00.01 · `1.0.0.2692` = TU 2.00.02 · `1.0.0.2760` = TU 2.01.00 · `1.0.0.2850` = TU 2.02.00 · `1.0.0.2944/2976` = TU 2.03.x · `1.0.0.3446` = TU 2.04.02 · `1.0.0.3576` = TU 2.04.08 · `1.0.0.4014` = TU 2.07.01 · **`1.0.0.4090` = TU 2.07.03** (current; exact revision admission required).  
> **Updated**: 2026-12-19, mod v1.4.4 — TU 2.07.03 (`PE 1.0.0.4090`) native integration, DLC Mod Menu overhaul, ocean/ship cheats, real-time 1460 Slot Size, server-thread No Bounty clear, native Havok Auto Ground Landing, animal-feeding Trust Multiplier, and Dye Equipment frame-drop fix (**25/25 CTests passing** + live gameplay validation).
>
> **Scanner**: primarily `VirtualQuery`-based readable committed spans, with a PE-section fallback if no spans are found. A match still needs caller/ABI validation.
>
> **Evidence order**: verified native behavior and current validators/consumers take precedence over historical offsets commentary. Use [the offset reference](README_TU200_OFFSETS.md) and [architecture guide](REVERSE_ENGINEERING_GUIDE.md) together.

---

## 1. Feature Status (2.02)

- **God Mode / Infinite Stamina / Spirit**: reload-aware client/server stat discovery follows actual array/count and validates retained entries. Recent stat-commit hook log: `0x14C45BAC0`; an earlier IDB VA is not the current runtime target. User confirmed the reload-stat fixes working.
- **Slot-Expansion Override (Add-slot)**: **OPERATIONAL** — the 2.02 setter (`kSig_InvSetExpandSlots` @ `0x1420801E0`) is hooked with the new 4-arg ABI (see §2). Substituting the count inside the hook makes the engine's own re-stamps apply the override.
- **Game-thread work**: movement-driven Player/World/Inventory/Dye/Equipment pumps remain active. Bounded scan counts and nonblocking guards reduce work; they do not certify all paths as hitch-free.
- **Render gating**: exact native client equipment, current item identity, render chains and fault cooldowns gate dye leaves. SEH is fault containment, not ownership validation.
- **Easy Parry / Easy Evade**: current controls use `kSig_JustWindowEval` at `0x1407FCC80` plus existing damage-assist branches. The old JustCore path is obsolete, not the current feature.
- **Game Speed**: direct FrameTimerUpdate hook, recently logged at `0x140A54C10`. The earlier `0x140A541C0` entry is superseded for this session.
- **Refine / Abyss Gear**: queued edits, fair bounded holder slices, capped UI refresh and worker profile I/O. Local tests passed; the latest frame-time change still needs user gameplay confirmation.
- **Material / Condition**: disconnected controls now queue a 350 ms debounced per-zone retouch; single/all-zone colors are preserved. Local payload tests passed; native appearance still needs retesting on the latest build.
- **Dye Profiles**: explicit capture/apply/CRUD, exact revision/type/mode compatibility, including natural zones. This is separate from automatic dye replay and from the disabled historical equipment-profile replay.

---

## 2. Signature Changes (2.01 → 2.02)

Counts and broad carry-over statements from the original scan are historical. This documentation update did not rerun every signature across the whole EXE.

- **`kSig_GameCoreGlobal`**: re-pinned with a new 22-byte form. The old 11-byte shape (`48 8B 0D ?? ?? ?? ?? 48 8B 49 58 E8`) matches 2 sites on 2.02 — true site `0x14035C0BB` + false positive `0x140663A49`. The new form pins the call tail (`90 40 38 74 24 40`); RIP target `0x146C2D9F0` = charMgr global (`0x146C2DF18`) − `0x528`, confirming the `[rcx+0x58]` deref + rip-resolve contract is unchanged.
- **`kSig_EnvManager`**: new form (unique @ `0x14340CA3B`). The virtual-call slot moved **`0x40` → `0x60`**; the field-manager member **`+0xEE0` is unchanged**; global `g_env = 0x146B52FF0`. A trailing pin (`mov rax,[rcx+0x90]`) isolates the site; all 16 equivalent runs in the image resolve to the same global.
- **`kSig_InvSetExpandSlots`**: **ABI swapped** — TU ≤2.01 was `void f(holder, int* outErr, void* unused, u16 bucketType, u16 count)` (5 args); TU 2.02 dropped the dead 3rd pointer arg: `void f(holder, int* outErr, u16 bucketType, u16 count)` — bucketType in `r8`, count in `r9`. The detour prototype must match or MinHook misroutes registers.
- **`kSig_MarkerPlayer`**: source register of the player-pointer load changed `rsi` → `rdi` (`48 8B 06` → `48 8B 07`); unique @ `0x1435CA7CB`. Dest2 stays `+0x1B0`; hook contract unchanged.
- **`kSig_MarkerProtection`**: protection flag displacement moved `0x454` → **`0x458`**; unique @ `0x14118A46E`. (No match in 2.00 — restored since 2.01 with the updated pattern.)
- **`kSig_FriendlyTrustSiteA/B`**: historical body-copy sites `0x141E2C1F8` (SetNpc +0x168) and `0x14D87BE28` (SetPet +0x178). Current `friendly.cpp` installs SetNpc/SetPet **prologue** detours rather than those copy-tail hooks.
- **`kSig_MarkerPattern`**: re-verified — exactly 5 hits (`0x140A29475`, `0x14170602D`, `0x141764AF3`, `0x141E4EB47`, `0x141E4EC5A`). **`kSig_MarkerOriginPrefix`**: MULTI by design (26 raw hits) — consumed via `FindAllMatches(.., 64)` + origin voting (21 votes → `0x146C1AE10`, 5 votes → `0x146767930`).
- **Recent dye evidence**: batch `0x1409165D0`, upsert `0x142355870`, visual set `0x1409170C0`, visual clear `0x140918770`; client registry global `0x146C2D9E8` from the unique dye-ack anchor. Record converter `0x14074A930` and downstream material lookup `0x14074AA60` were disassembled for the material task.
- **Corrected constructor**: current runtime logs resolve `TrItemValue` construction to `0x1423507B0`, not the older `0x14234F210` note.
- **Historical carry-over anchors**: locomotion `0x1435C40A0`, inventory insert/commit/placement `0x142A18960` / `0x142A9A260` / `0x14207A2C0`, equip batch `0x142B474B0`, and wind pack `0x143CC9B10`. Validate current callers/prototypes before using these addresses; a scan count does not establish safe engine-call arguments.
- **Manager consensus**: nine caller-side anchors vote on the current global. Earlier absolute globals must not be copied across builds.

---

## 3. Deprecated / False Positives in 2.02

- **`kSig_JustCore` / `_Alt`**: both forms FAIL — the `mov rax,rsp; push rbp; push r14` prologue family is gone; 30 generic sites share the old body anchor, so no byte-distinguishable replacement exists. Unreferenced by any `.cpp`.
- **`kSig_DyeApplySlot`**: false-positive hash/registry function at `0x142B41E60`, with a different output-pointer contract. `CallDyeApplySlot` stays disabled. Genuine client visual leaves are separate; mount requests do not use the player dye batch.
- **`kSig_EquipEffectRefresh`**: disabled for revision >=2800. The `0x140E7C580` hit is Challenge Description UI. Earlier claims that `0x140E7BAC0` was a valid carried-over equipment refresh are superseded.
- **`kSig_RegisterCrimeEvent`**: removed from installation after a `uint32_t`/`const char*` ABI mismatch truncated pointers and faulted at `+0x1E4F217`. Keep the independent wanted evaluator and WantedInfo logic; do not reinstall the old wrapper.
- **`kSig_DyeRecordRemove`**: earlier scans found an inlined search and a different indexed-shift helper at `0x140F1D1E0`; that helper is not a substitute for the old API. Current manual clears use explicit per-channel clear records and the native client clear leaf.
- **`kSig_TrItemValueDtor`**: empty/unresolved on this build. The null check skips cleanup; this is not evidence that every native allocation is otherwise freed correctly.
- **`kSig_InvSetExpandSlots_Bad20202`**: WARNING — published earlier as "TU 2.02 verified @ `0x143804870`", but that hit is an unrelated function (reads `[rcx+0x48]`, never writes `+0x16/+0x1A/+0x14`). Hooking it was the actual root cause of the 2.02 "engine re-stamps vanilla expansion" symptom. Kept as a reference/warning only.
- **`kSig_ResizeSocketVector_TU201`**: cloned 51× by the linker in 2.02, all byte-identical for the full 31-byte body — no unique signature derivable statically. Unused; future consumers need a caller-side anchor.
- **Legacy variants**: many had zero hits in earlier audits, but several remain code fallbacks. A zero-hit observation for one EXE is not a guarantee that a future fallback will resolve to the right ABI; inspect consumers/version gates and validate callers.
- **Legacy Money Getters**: hardcoded addresses `0x16077B0 / 0x16078C0 / 0x16081D0` remain skipped on all TU 2.00+ (`revision < 2625` gate); the 2.00 candidate wrappers (`0x144899FB0`/`0x144899FE0`, helper `0x1402ED7A0`, worker `0x14115BB10`) were never re-derived on 2.02 — treat as unresolved.

---

## 4. Structure Layout Discoveries (2.02)

`TrItemValue` fields used on this build (current constructor observation `0x1423507B0`):
```text
+0x00: int64_t InstanceId (-1 out of the ctor)
+0x08: uint16_t TypeId
+0x0A: uint16_t Refine/Subtype (source def+0x218)
+0x40: uint16_t Durability (source def+0x400)
+0x48 / +0x50: int64_t = [def+0x1C8 / def+0x1D0] * 1000
+0x60: Socket vector data ptr; u32 size @ +0x68; u32 cap @ +0x6C
+0x70: Unlocked count byte (LOW BYTE ONLY; upper bytes are engine flags: 0xFFFFFF02)
+0x78: dye-data pointer (16-byte records)   +0x80: u32 dye count
```

**`ItemDef` (partial)**:
- Default socket array: `def + 0x220` (ptr) / `def + 0x228` (count), 6-byte records.
- Bucket Type: `def + 0x428` (u16) — **unchanged in 2.02** (`revision >= 2625` gate carries over).

**Bucket layout (re-confirmed by the 2.02 setter @ `0x1420801E0`)**: type `+0x10`, used `+0x12`, cap `+0x14`, delta accumulators `+0x16/+0x18`, expansion `_varyExpandSlotCount` `+0x1A`. The setter writes `bucket[0x16] = count`, `bucket[0x1A] = count`, `bucket[0x14] = row._defaultSlotCount + count`; `count` is the EXPANSION, not the cap.

**Equip component table**: exact Client/Server/Common MSVC RTTI and primary COL, plus `comp+8 → owner+0x68 → sub+0x38 == comp`. Native table at comp+0x90, descriptor+8 array and descriptor+0x10 count (1–64), stride **0xD0**, tag **+0xC8**. Native consumers no longer score alternate fields/strides.

**Socket record**: 6 bytes, gear u16 +0, durability u16 +2, index u8 +4, padding +5. Preserve durability/padding; do not treat +5 as state. Require unlocked <= size <=5 and size <=capacity. Use explicit modern/legacy layout, never invent vector size/capacity.

**Stat array**: owner+0x68 → actor+0x20 → marker+0x18 → root, with root backlink to marker. Array root+0x58, count u32 root+0x60, stride **0x90**, status **WORD**. Samples had 20 entries; scanner reads count rather than assuming 64. Do not classify 48/49 as mount stamina.

**Identity**: TU 2.02 owner+0x50 is an entity ID, not protagonist index. Current-world registry membership/backlinks and equipment-derived identity are separate checks.

**Mount gear**: descriptor tag 5 with positive-instance native equipment. Local tags **0 Chamfron, 1 Horse Armor, 2 Saddle, 3 Stirrups, 4 Horseshoes** supersede character-style tags 14/22–25 for mount tables.

**Trust record, historical field notes**: key u32 +0, group u16 +4, trust i64 +0x28 were recorded in earlier audits. The old 0x58 total-size claim is not a current layout guarantee. Current source reads/writes +0x20 and +0x28 in setter wrappers; this documentation update does not revalidate that entire record layout.

**TLS realm flag**: TU 2.01+ (PE rev >= 2760) = **509 (`0x1FD`)**; TU 2.00 and earlier = 498 (`0x1F2`).

---

## 5. Analysis & Reverse Engineering Tools

- [scripts/inspect_dye_material_native.py](scripts/inspect_dye_material_native.py): read-only mmap/Capstone disassembly; specify the current EXE and preferred VA.
- `tests/dye_record_tests.cpp`: 13-byte payload comparison, sparse/all-zone retouch, natural/empty zones and field preservation.
- `tests/inventory_scan_tests.cpp`: bounded traversal, time-yield, mutation/reallocation rejection, large-holder progress.
- `tests/equipment_table_tests.cpp`, `tests/socket_layout_tests.cpp`: native equipment/stat/registry/socket fixtures.
- `tests/reload_source_tests.py`: lifecycle and no-unverified-native-call guards.
- `re_scripts/`, `scratch/`, `tools/`: research artifacts may be session-specific or absent in another checkout. Check the actual file before citing a command as reproducible.

---

## 6. Live Session Findings (2.02)

- **Mount dye**: manual updates and background replay resolve the mount's client renderer and stage one channel per visit. The user confirmed the earlier mount-visual fix working. `visual=FFF` records wrapper completion for 12 channels, not proof all materials/pixels changed.
- **"Engine re-stamps vanilla slot expansion" (root-caused)**: the earlier 2.02 build hooked the wrong function via a misleading 5-arg signature (`0x143804870`); the real setter stayed unhooked, so the engine's server-side expansion sync kept re-stamping vanilla values. Fixed by hooking the true 4-arg setter and substituting the count inside the hook.
- **Free-space gate**: remains unhooked. Inspect holder used/cap/array size and native planner errors rather than assigning every refusal to a corrupted save. Background accounting is sliced and only corrects used count downward after validation.
- **Socket / dye containers unchanged**: `kSig_DyeUpsert` @ `0x142355870` reads `[entry+0x78]` data / `[entry+0x80]` count with 16-byte records and the channel byte at record+6; the 6-byte socket-record injection path and the unlocked-count LOW-BYTE rule (`+0x70`, flags `0xFFFFFF02`) both remain valid.
- **Equipment routing**: source discovery uses tracked/live/profile roots plus bounded client replica discovery. Queued refinement/socket edits use resumable holder cursors, not exhaustive CharacterAddrs/FindAndApplyAllHolders loops. TLS does not establish a different realm for the same component pointer.
- **Barber UI, historical investigation**: the earlier bind observation alone did not open the screen. It is not a current supported-feature claim or a portable handle value.

## 7. Refinement and Abyss Gear frame-time investigation

The 19:30–19:32 session (build 18:16:38, PID 38520) logged Damiane Main Hand type 6382, instance `0x99`, with two component readbacks but incomplete synchronization around the 15-second deadline. A later read-only snapshot showed refine +10 on both exact component copies. The current holder had **18 buckets ×1460 constructed slots =26280 records**; visible cap 700 was not the array size.

Confirmed source issue: unchanged component readbacks incremented a counter that forced UI snapshot invalidation at each retry. The old 256-record slice followed by 50 ms backoff also prolonged large-holder scans; realm 0 could delay realm 1. The log did not record enough detail to prove the cause of each individual timeout.

Current changes:

- Separate changed payload from successful readback; keep UI publication capped at 200 ms.
- Alternate holder realms, up to 2048 records/8 headers and a cooperative ~1 ms scan budget per slice. Resume progressing requests at the next eligible 16 ms pump, back off invalid/missing paths 500 ms.
- Reset completion/match evidence on mutation/allocation changes. Both traversals and client/server values must be verified for `Synced`; this is not a save acknowledgement.
- Move historical equipment-profile I/O to a value-only worker; no automatic equipment-profile replay.
- Incomplete log includes op/value/reason/age/attempts, lastClient/lastServer, completion, cursor and restarts. Old `level=0` in a socket request did not mean refine +0.

Fixture with two 26280-record holder laps completed in **26 count-budget slices** without time-yield. This is a work-count test, not an in-game frame-time benchmark. Whole-tick time includes discovery, callbacks, I/O outside this path, and OS scheduling.

## 8. Material/Condition control investigation

**Root cause:** `RenderDyeEdit` accumulated `touched` but did not act on it. The old `s_dyeRetouch` flag was never set true; its helper also exited for All zones. Material values only accompanied the next explicit color choice.

**Native evidence:** `0x1409171E7` calls `0x14074A930` with the dye record; `0x14074A9E3..E7` copies record+4 (u16 material) into render parameters+0x28. RGB/alpha are read from +7..+10, condition from +11. `0x14074AA60` uses the material key in downstream part/palette lookup. This does not establish that templates 1–10 differ visibly on every mesh.

**Patch:** `Dye::Retouch` queues immediately with a **350 ms debounce**, binds exact item/world/selection identity, and captures current records on the game thread. `BuildDyeRetouchRecords` changes only fields requested by a bitmask, preserving each zone's group/RGB/alpha/other payload. Sparse All zones leaves undyed/explicitly clear zones alone; empty selections produce a choose-color prompt. Only an unstarted retouch can coalesce; started mount requests keep their immutable per-zone payload and one-channel/16 ms staging.

Material **0** maps to **0xFFFF natural**, no longer silently to template 1. A clear record additionally has zero RGB/alpha/+12 and a high-bit condition sentinel. Native upsert replacement copies bytes **0–12**, so comparison and profile payloads exclude tail **13–15**. Data readback is verified independently of native-call completion.

See [the material-fix report](2026-09-16_fix-dye-material-report.md) for Evidence → Finding → Path and scope.

## 9. Profiles, diagnostics, and open reports

- **Named Dye Profiles**: `Trinity_DyeProfiles.dat`, magic `TRDYPR01`, 300-byte records, FNV32 checksum, up to 64 profiles. Exact revision/type/mode compatibility; capture after the save is loaded, not raw-save parsing. Apply restores all 12 zones and explicit natural clears. Temporary-file commit and worker value copies protect the library; the format is separate from `Trinity_DyeCache.dat` and historical equipment INI.
- **Performance logs**: SYSTEM → Performance Diagnostics, default `perfLogging=0`. `game-tick max/10s` is a maximum invocation per subsystem, not average/frame cost; maxima from different frames must not be summed. Reports use the 2 ms threshold.
- **Kuku Pot retrieval**: still needs an exact item/version/error and naturally obtained control. Older add-item branches contain direct mutation and partial-realm fallbacks; the 4014 path instead requires distinct native server/client placements. Neither establishes pot-specific behavior without a gameplay reproduction.
- **Trust/disconnect**: the current setter implementation is not the older proposed delta-20 clamp. Do not use error 298648703 alone to diagnose a particular trust threshold or save corruption.

## 10. Historical verification record — September 2026

| Item | Result |
|---|---|
| Artifact | `build-clean/Trinity.asi` |
| Build stamp | `Sep 16 2026 22:27:27` |
| SHA-256 | `54D518FB2C26C1ACCCFF3421DC20C123E27049B90F8D98B545E9513B29A92772` |
| MD5 | `4BB83BE9C2E1594B0B565E706E7209E2` |
| CTest | 10/10 passed (adds `TrinityDyeEditorTests` + `TrinityCharacterIdentityTests` for Dye Equipment NPC-misidentification fix) |
| In-game material/FPS retest | Not yet verified for this artifact |
| Build workflow | `-Configuration Release -BuildOnly`; no deployment by the agent |

An earlier run of DyeProfileTests failed with Windows 5 in build-clean but passed from the temp directory. The latest full run passed; that does not establish the earlier failure's cause. No antivirus or folder-permission diagnosis follows from that contrast alone.

```powershell
# Run from the project; CTest must be on PATH.
powershell.exe -ExecutionPolicy Bypass -File "Build_Trinity.ps1" -Configuration Release -BuildOnly
ctest --test-dir "build-clean" --output-on-failure
python -B "scripts/inspect_dye_material_native.py" --va 0x14074A930 --bytes 304
```

Older binary addresses, test counts, and results above are observations for their recorded build. Future builds must record a fresh stamp/hash and rerun the relevant checks.

## 11. Title Update 2.04.02 (PE 1.0.0.3446) — historical validation record

Static analysis of EXE SHA-256 `fec07be1b725a46624d31fcd74bf3730ea809765226cea6bde01607ab2d79f66`, contributed by **lucasfelipe24** (PR #2, merged 2026-10-31, authored against PE 3460; the gate `>= 3400` also admits 3446). Live validation below by **ReXooGen / Lian**, 2026-10-31 sessions (builds `Oct 31 21:29` → `23:54`, PIDs 41612/12156/38012, game EXE 3446). Revision gate: `>= 3400`.

**Live status — every finding below has now run in-game** (the static-only caveat above is closed):

| PR finding | Live result on 3446 |
|---|---|
| Table resolvers (`edx` key, count +0x08, defs +0x58) | Confirmed — `iteminfo` (7064 rows), `Inventory` (21 rows), `WantedInfo` (35 rows), `characterinfo` (by-row near iteminfo, key at def+0) all resolve and read correctly |
| ItemDef re-layout, BucketType → +0x240 | Confirmed by row vote: 299/300 rows give a plausible type at +0x240; legacy +66/+0x418/+0x428 values are dead |
| TLS realm split 0x1EB + 0x1FE | Confirmed live: game threads carry nonzero 0x1EB (0x11/0x4F/0x50/0x10) and 0x1FE == 0; the engine's own plan code uses `cmovne` on 0x1EB (any nonzero = server globals), so the flip semantics hold |
| Add Item via `kSig_AddItemRecipe` @ `0x142DCEB72` | Anchor unique; plan/commit/free/dtor call targets decoded and match their prologues. **Known gap**: server-realm write is skipped (`ServerHolder()` = 0 — the per-placement commit hook never observes a distinct server container on 3446), so client-only items are wiped by the next server reconcile. The commit succeeded and the item existed in memory (InstID verified by scan) before the wipe. Next work item: the native create path at dispatcher `0x1424A7C85` / create site `0x1424A7D84` documented in `work/session-20261031-untracked/TU204_LAYOUT.json` |
| Trust poll `owner+0x68 → +0x140` | Confirmed; component walk valid on all three party bodies. First-gain-of-a-relationship escaped scaling through the seeding branch (fixed in `499e7f3`: baseline snapshot on enable). SetNpc/SetPet signatures remain absent — expected, the setters are gone/inlined |
| EquipEffectRefresh `kSig_EquipEffectRefresh_TU204` | Resolves @ `0x140A93080`; the fault-guarded call logged one SEH catch during an edit test — "applies on reload" fallback works, stacking behavior still unverified |
| No GetItemQty hook | Confirmed absent on 3446; the durable core-global walk (`core+0x30 → +0x50 → container+0x68 → sub+0xB8`) feeds the holder and matches the walk the engine itself uses |

**Additional 3446 findings from the live sessions** (not part of the PR):

- **FrameTimerUpdate layout moved**: time struct is `appMgr+0x68` (was +0x60), delta `+0x6C`, scaled delta `+0x68` — decoded from the engine body behind the installed hook (`4C 8B ... 48 8B 51 68 8B 42 6C 89 42 68`). Game Speed was silently inert before this re-derivation.
- **InventoryInfo**: 21 rows; the storage UI renders `used / _defaultSlotCount` (+0x10), NOT `_maxSlotCount` (+0x14). Slot Size must raise both columns to show the new denominator.
- **`kSig_InvSetExpandSlots`** still unique and hooked on 3446; bucket caps written through it persist (verified externally: a foreign write to bucket+0x14 was not reverted by the engine).
- **Dye visual chain**: `resource+0x78` (part map) is no longer a valid render-component discriminator on 3446 (float pair in the live client replica); the context chain (`comp+8 → +0x68 → +0x40 → +0x130` pointer vs float pair) is the surviving test — matching the realm classification in `TU204_LAYOUT.json`.
- **Overlay/swapchain**: recreation (FG toggle, resolution) goes through `CreateSwapChainForHwnd`, not ResizeBuffers; the fork's release-before-recreate fix (commit `6d81c98`) is ported for the graphics-options crash.

**PR #2 original findings, retained for reference** (superseded statuses are noted in the table above):

- **Definitions re-laid out**: ItemDef, ItemGroup, Inventory, stringinfo, WantedInfo, LevelGimmickSceneObjectInfo and its nodes; see `offsets.h`.
- **TLS realm**: 0x1EB selects client/server globals, 0x1FE the allocator. `Inventory::WriteRealmFlags` flips both; "both move together" is now live-observed, not inferred.
- **Pak manifests**: name blobs use LEB128 parent distance, with a trailing extension table indexed by `FileEntry::flag` (27739/27739 name offsets resolved in `0012/0.pamt` during the live session).
- **No Cooldown**: item `_cooltime` is an object of three i64 at def+0x1D8, respawn is i64 at def+0x220, character `_callMercenaryCoolTime` is at def+0x158.
- **Time of day**: the manager is EnvManager+0x60; hour, lower and upper limits are at +0x3B8/+0x3BC/+0x3C0.

## 12. TU 2.04.03 (PE 3460) cutover — trust site B dispatch notes

Game updated 2026-11-01 ~08:00 to PE 1.0.0.3460 (exe 329,084,312 bytes; was 332,786,072 on
3446). Every 3446-pinned pattern/offset needs re-verification on the new image.

### Evidence extracted from the working reference implementation
(v9.7 ASI, confirmed on 2.4.03/3209 and 2.04.02/3446):

- Trust write path has TWO sites:
  - **Site A — "the historic site"**: the SetNpc/SetPet-style writer. Expected ABSENT on
    2.04+ ("site A is not on this build, which is expected and costs nothing").
  - **Site B — "the virtual dispatch"**: the 2.04 path. The ledger write goes through a
    VIRTUAL CALL, so hooking any single concrete function (like our 3446
    `sub_142076590` ledger-writer hook, eeef76b) misses the gain write. This explains the
    live evidence: ledger hook installed, zero `ledger-scale` lines, popups still +5/+10.
- Discovery method (the implementation's Status page): FOUR candidate sites, each with a
  hit counter ("greet, gift or pet someone twice with the cheat ON... whichever row moved
  is the trust path"), then Max Trust "touches only that counter".
- Gain model: "last gain: amount %lld -> %lld on value %lld, actor %llX id %u
  (component %llX); you: id %u component %llX" + "friendship maximum %d (game global
  exe+%llX); the game clamps every gain to it itself. A gain above max is left alone."
  → scale the gain at the dispatch, clamp to the friendship max global, let the game
  propagate (same propagation insight as our eeef76b, correct site though).
- Category table (people/pets/horse): probe signature used by the implementation:
  `0F B7 39 48 8B 1D ?? ?? ?? ?? 3B 7B 08 0F 83 ?? ?? ?? ?? 48 8D 34 FD 00 00 00 00
   48 8B 43 58 48 8B 04 06` (movzx edi,[rcx]; mov rbx,[rip+..]; cmp edi,[rbx+8];
   lea rsi,[rdi*8]; mov rax,[rbx+0x58]; mov rax,[rsi+rax]) — per-category array at
  global+0x58. The learned site/category persist as settings.
- 2.0X-era record-copy tail (XMM): `C5 FC 11 49 20 C5 F8 10 47 40 C5 F8 11 41 40`;
  our 3446 YMM variant: `C5 FC 11 49 20 C5 FC 10 47 40 C5 FC 11 41 40`.
- Client-vs-ledger truth (our live 3446 tests, still true): client friendly component
  records are a replica; writes there are reverted by sync/reload; the HUD reads the
  ledger reached through the dispatch.

### 3460 re-derivation checklist (next session)
1. version_detect: revision 3460 label + gate sanity (>=3400 already covers it).
2. Re-scan all kSig_* on the new image; expect shifts. The reference sigs (listed
   above) are known-good anchors on 3460.
3. Trust: implement Site-B discovery — probe the candidate sites with hit counters,
   learn the dispatch site on first greet/gift, then scale there.
4. Frame drop: re-measure on 3460 (PLAYER root clean at a49906e on 3446; dyeslots hint
   shipped in the same build).

## 13. TU 2.07.01 (PE 1.0.0.4014) — contract matrix

Current target: mod **v1.4.4**, PE **1.0.0.4014**, Steam build **27311695**, preferred base `0x140000000`; executable SHA-256 **`99663EEDD467A04B4C79DC1BD250003C9BE49E39043EBA853052EFDB0C4ADA8B`**. No new4014 artifact has been exercised in game.

### 13.1 Evidence tiers

- **Native:** static caller/ABI/serializer proof against this exact executable.
- **Mapped:** the correctly mapped PE is inspected through production scanners/resolvers. Entry point, TLS callbacks, game constructors and registered callbacks are **not executed**.
- **Fixture:** compiled production readers/consumers run against deterministic synthetic boundaries; this is not gameplay.
- **In-game:** a loaded game demonstrates the requested behavior. No new4014 in-game result is claimed. The earlier ASI opening its overlay/Ready state while reporting missing interfaces is negative evidence for that old artifact, not proof of the replacements.

### 13.2 Current evidence matrix

| Area | Integrated contract and result | Evidence / limitation |
|---|---|---|
| Version admission | Actual PE4014 reports `TU 2.07.01 (Active)`, supported. PE3700/4015 report unverified and unsupported; overlay remains available without gameplay hooks | Actual-resource/mapped and version fixture pass |
| Combat | Just-window entry and damage-event/buff identity re-anchored; NoDead/status/protection offsets decoded from native fields | Native; no new in-game combat claim |
| Timer and weather | Frame timer and rain/snow/dust getters recovered; current module roots derived from instructions | Native; gameplay speed/weather still needs live validation |
| Inventory tables | Slots at table+18, u32 count+20, slot stride30, cached row+20; unique Item/Inventory/Group/String roots decoded in module | Native + mapped; resident heap rows require lifecycle validation |
| Numeric fields | Inventory default/max0E/12; item stack10, cap32, tier3A, icons110, groups1F8, optional cooldown pointer1E0, respawn228; group order0E/icon10 | Named native deserializers; exact widths in [field evidence](work/compat-4014-info-fields.md) |
| Authored Item/Character keys | Lowercase authored name → hash-indexed descriptor map+38 → **actual key** → separate numeric-key map+58 → row. Full canonical strings disambiguate hash collisions | Native + mapped registry profiles + compiled native-key fixtures; not `hash(name)==row._key` |
| Native Add Item | Constructor, authority ID, planner, variant0 bucket routing, holder flag, five-argument bucket commit, free and destructor; both distinct validated holders required | Native + mapped callees; no raw4014 append/merge, fabricated ID or client-only success fallback; save persistence not live-tested |
| Realm selectors | Heap20E and globals1FB are independently snapshotted; failed switches roll back, restore attempts both exact originals; native leaves use `__finally` | Compiled protected-page/rollback fixtures pass; TLS switching does not change an object's class |
| Equipment identity | Client/Server/Common vtables come from three unique constructors, verified common-constructor crosscalls and owner+68 → sub+38 backlink | Native + mapped production profile + fixtures; no COL requirement or arbitrary table-shape fallback on4014 |
| Equipment batch | `int* (comp,outErr,newWrapper,oldWrapper)`, entry140B1ED70. Wrappers select primary/fallback vectors; incomingF0, derivedE0, installedD0 rows | Native + mapped. Old14308B230 target is a different component operation and is rejected |
| Equipment refresh | `int* (comp,outErr)`, entry140B30C20, owns owner lock and applies with empty old list. Changed client refinement/socket additions queue one game-thread call with owner/world/item/payload revalidation | Native + mapped; no fabricated batch calls, no removal scheduling, no blind retry. Addition without stacking is **not** established in game |
| Travel | Four-argument native dispatch1407A2630; scene/area roots and typed getters pinned. Curated names use authored map+38 before actual-key numeric map+58 | Native + mapped + compiled catalog/queue fixtures; no in-game transition claim |
| Nodes and labels | Node strideC0; alias20/level18; native transform141923E00 writes40bytes, translation at output1C. Area entry prefix8 gives name08/box10/sector2C | Native + fixtures including collisions, nonidentity transform boundary, invalid bounds and stale dispatch |
| Deliberately disabled | Render-sun clamp, raw cloud/wind/fog nodes, pet-limit override with unproven native key67, immediate/deferred wrong trust-popup cave, unrecovered auth-pin/protection paths | Fail closed. Existing relationship polling is retained separately; no4014 in-game trust result is claimed |

### 13.3 Identity and layout rules

`row+0` is numeric on4014: InventoryInfo u16; ItemInfo, CharacterInfo, StringInfo and scene keys u32. It must not be dereferenced as an engine string. An authored-name hash is an index into a **different map**, not proof of the serialized key. Item/Character descriptor registries and scene-table authored maps preserve this distinction; exact canonical bytes are compared before accepting a mapped key.

The equipment component route is `*(*(owner+0x68)+0x38)`, with `comp+8` back to that owner. Installed table is `comp+0xA0`, descriptor+8 data / +10 count, rowD0/tagC8. Constructor-derived class metadata may be cached; heap ownership and current item stamps may not. Empty-old refresh cannot subtract a socket effect after its old record has been erased.

Modern travel strings use an8-byte wrapper → refcount object → first-qword character buffer. The localized32-byte name structs are a separate format. Actual destinations come from the native combined world/teleport-offset transform, not simply raw node+64. Scene descriptors carry numeric keys and separate authored-name mappings.

### 13.4 Verification record

| Check / artifact | Observed result | Evidence |
|---|---|---|
| Final normal ASI | `build-clean/Trinity.asi`, Release x64, resource version `1.4.4.0`, extended hooks OFF; **2,613,248 bytes**, SHA-256 **`C3B4F6F12B98EA61F8C2622C81E907A343F656EDF0A27D4FE6A4AF8228933676`**; PE link time **2026-12-12T18:01:08Z** | [Complete validation record](work/compat-4014-validation.md), [final link output](work/compat-4014-final-build.log) |
| Initial focused fixtures | **5/5 passed**, exit0: `TrinityInfoTableTests`, `TrinityNativeInfoKeysTests`, `TrinityRealmFlagsTests`, `TrinityEquipmentTableTests`, `TrinityTravelCatalogTests` | [Fixture report](work/compat-4014-focused-tests.md), [output](work/compat-4014-focused-tests-first.log) |
| Final production compilation and additional checks | ASI link succeeded; `TrinityDamagePolicyTests` and `TrinityInventoryScanTests` passed. The combined CTest command exited8 because the extracted character fixture lacked a production helper dependency; this was not an all-green invocation | [Build/check output](work/compat-4014-final-build.log) |
| Character identity rerun | Actual helper/scanner dependency supplied without removing assertions; `TrinityCharacterIdentityTests` passed, **1/1**, exit0 | [Separate rerun output](work/compat-4014-character-identity-check.log) |
| Actual version admission | Installed4014 resource reports supported TU2.07.01;3700/4015 are unverified/unsupported, exit0 | [Version output](work/compat-4014-version-check.log) |
| Mapped production metadata | Unique roots, six recipe callees, three constructor-derived equipment vtables and exact authored registry profiles pass, exit0; game entry point/TLS/constructors/callbacks were not executed | [Mapped output](work/compat-4014-mapped-check.log) |

**Eight distinct targeted suites ultimately passed**: five initial fixtures, two additional suites and the separately corrected character-identity rerun. This is **not** a full14-suite CTest result. Version and mapped-image checks are separate proof programs, not extra CTest suites.

The binary was built directly with CMake. The user's existing `src/core/build_timestamp.h` string **`Nov 25 2026 09:09:54`** was intentionally preserved; it is **not** this artifact's validation/build time. Identify this build by its path, size, hash and PE link timestamp above, not that old in-menu string.

No game launch, installation/deployment, save write or game-function execution occurred. These results establish compilation and their specific local contracts—not game-save persistence, Kuku Pot retrieval, material appearance, world transitions, native transaction atomicity or equipment effect non-stacking.

### 13.5 Reproduction and evidence

Build without packaging/deployment:

```powershell
powershell.exe -ExecutionPolicy Bypass -File Build_Trinity.ps1 -Configuration Release -BuildOnly
ctest --test-dir build-clean --output-on-failure
```

The normal artifact is `build-clean/Trinity.asi`, extended hooks OFF. Omitting `-BuildOnly` also packages and attempts deployment.

- [Named field and authored-key proof](work/compat-4014-info-fields.md)
- [Equipment ABI, constructors and native callsites](work/compat-4014-equipment-findings.md)
- [Travel root, transforms and area layout](work/compat-4014-travel-findings.md)
- [Inventory integration boundaries](work/compat-4014-inventory-integration.md)

Always use PE section mapping: `.sdata` RVA1000/raw400. Preferred VAs are evidence labels, never runtime heap pointers. A unique AOB requires native role/ABI proof; fields require individual named-reader proof rather than a uniform delta.

### 13.6 Controlled identity and stamina root-cause follow-up

The earlier mapped-profile result decoded **base** Character/Item descriptor vtables; native most-derived constructors and bounded read-only live registry observations prove the published types are different. `FindProfile` now binds the final derived vtable to the exact typed base constructor and registry callback, rejecting ambiguity rather than relaxing ownership. Character authored keys1/4/6 identify Kliff/Damian/Oongka through the actual map, never as arbitrary defaults. Actual production editor consumers were exercised for all three native identities and both realm components; only genuine client components pass the dye render-replica guard.

The named native `StatusInfo` lookup proves `stamina` actual key1000026 maps to row/type25 on4014, while `mp` is26 and `breath`27. The player stamina policy now selects25 on this build, retaining earlier-version classification. Commit and periodic-pin regressions cover a reduced25 pool, normalized refill, stale/untracked rejection and excluded breath/thermal gauges.

See the [focused report and current artifact links](work/controlled-identity-fix.md), [actual mapped/all-three consumer output](work/controlled-identity-consumer-proof.log), [three-test identity/stamina output](work/controlled-stamina-green.log) and [coordinated ASI build output](work/controlled-identity-build.log). Earlier artifact hashes and eight-suite results above remain historical, not results for this new binary. Read-only inspection of an already-running process is contract evidence, not execution or deployment of the new ASI. No new in-game visual, persistence or effect-stacking claim is made.


### 13.7 Add Item request and realm-role repair

The reported Acorn Mace failure was accepted without repeating the game action. Extracted production consumers reproduce the silent first-request failure: the render catalog warmed a `thread_local` authored-name snapshot, while the fresh game thread failed `KeyForType` before native creation. The snapshot is now shared, owned and SRW-protected; both queues preserve requests only while its bounded index is building, and invalid/stale/native errors still fail.

Fresh read-only PID5268 evidence also identifies the manager holder as **server** and the old SAVE-labeled holder as **client**. Possessor D0/D8 are Kliff/Damian siblings within each realm, not a realm bridge. The dedicated 4014 create/Slot Size pair requires current manager membership, a live client-registry binding, native Server/Client equipment kinds, exact matching native character identity and holder/container backlinks. The user's enabled Slot Size setting now reaches those same two holders. Authority allocator counter1005590 equals both holders' observed maximum item ID; the client allocator counter is0, explaining why reversing the roles would still reject the issued ID. No live ID was allocated during inspection.

See [full causal/native/fixture report](work/additem-fix.md), [bounded runtime evidence](work/additem-runtime-evidence.md), [allocator evidence](work/additem-allocator-evidence.json), [focused add checks](work/additem-green.log) and [unchanged catalog checks](work/additem-surface-check.log). Native entry points and five-argument bucket ABI were checked statically; fixtures execute production code with deterministic native boundaries, not the game. New-item usability, reconciliation and save/reload persistence remain untested in game; no deployment is implied.

---

## 14. TU 2.07.03 (PE 1.0.0.4090) — contract matrix & live validation

Current target: mod **v1.4.4**, PE **`1.0.0.4090`**, Steam build **`27471360`**, preferred base `0x140000000`; `CrimsonDesert.exe` SHA-256 **`0B51531CCD56E3699C6AEE3101171CA3379A506ED5857308C35D35FB7859FE1E`**. Bundled loader updated to **Ultimate ASI Loader v10.1.3** (`loader/winmm-x64.SHA512`).

### 14.1 Runtime-verified PE `1.0.0.4090` VAs & contracts

All entries below resolved uniquely and executed in live gameplay on `PE 1.0.0.4090` (`Trinity.log`, `Dec 19 2026 02:50:11`):

| Area | Contract / Hook / Global | PE `1.0.0.4090` VA / Value | Evidence & Notes |
|---|---|---|---|
| **Version admission** | `DetectVersion()` (`version_detect.cpp`) | `revision == 4090` → `TU 2.07.03 (Active)` | Both `4014` and `4090` admitted explicitly; unknown revisions remain overlay-only |
| **Character Manager** | `kCharMgrAnchors` | Consensus `8/9` anchors | Live player + all 3 protagonists (`char=0,1,2`) + mounts tracked |
| **Combat hooks** | `stat-commit` / `damage-apply` / `just-window-eval` | `0x14B36FA70` / `0x141A0F930` / `0x1409E1760` | Easy Parry/Evade, God Mode, Damage Multipliers, OHK active |
| **Ocean, Diving & Ship stats** | `kSig_StatEvaluate_TU207` / `kSig_StatGetValue_TU207` | `0x141A16490` / `0x141A0EE40` | `StatusInfo` rows: `16` SwimSpeedRate, `25` Stamina (incl. swim), `27` Breath, `54–56` Ship speed/turn, `84` Ship sink |
| **Server-thread No Bounty** | `hkServerBountyTick4014` (`ServerBountyComponent::vtable+0x140`) | `0x14E3822B0` | Gated by `Inventory::HasNotificationContext()` (`TLS+0x260` serializer present); clears wanted/bounty immediately (`payPrice=0`) and preserves NPC mortality |
| **Trust Multiplier** | `InstallTrust4014()` (`FriendlySource` @ `0x141D69B23`) | Sources `1, 2, 10, 13, 14` | Admits `Greet (1)`, `Present (2)`, `FeedVehicle (10)`, `FeedFromCampStraw (13)`, `Talk (14)` with native ledger/popup clamp `0–100`; redundant `Max Trust` removed |
| **Inventory native AddItem** | Recipe / `ItemInfo` lazy loader / core global | `0x142FA6342` / `0x1403F1130` / `0x1470AA5B0` | Core anchor `0x1403C1BA0`; live dual-realm commits confirmed (`native add ... committed in both realms`) |
| **Real-time Slot Size** | `SlotArrayRealloc` / `g_MaxInventorySlots` | `0x14054B990` / `0x1470390A8` (`0x5B4 = 1460`) | Live bag resize up to engine hard cap `1460` (`24/24` table rows + both holders via `engineSetter=1 err=0`) without save reload |
| **Equipment vtable & keys** | `ResolveNativeEquipVtableProfile` / `info_keys.h` | Common ctor obfuscated `0xFFFF` + Character loop `+0x60` | PE 4090 obfuscates `mov eax, 0xFFFF` into `mov eax,[rip+const]; xor eax,mask` (verified decrypted `== 0xFFFF`); Character authored-key pointer load sits at `+0x60` |
| **Dye & Equipment refresh** | Client registry / batch / upsert / visualSet / visualClear / refresh | `0x1470AA5A8` / `0x140B30D10` / `0x142783710` / `0x140B317E0` / `0x140B32FD0` / `0x140B31360` | Live character dye (`applyOk=1 upsertOk=1 visualOk=1`) and dual-realm equipment edits verified |
| **Teleport origin & marker** | `destUI` / dispatcher / legacy origin / `OriginSector` | `0x1470AA608` / `0x14106A08F` (`ret 0x14106A094`) / `0x147096030` (24 votes) / `0x1470AAFD8` (`secX 0x1470AAFE4`, `secZ 0x1470AAFE6`) | `kOff_MoveComp_MoveOwner_TU207 = 0x2D0`; world-space `destWorldX/Z` rebased each frame with 1-frame rebase-lag guard |
| **Auto Ground Landing** | `kSig_RaycastWorld_TU207` / Havok world global | `0x143F05E90` / `0x146EBC180` | `Query_TerrainWithWater = 0x5F`, `Query_Terrain = 0x56`, excludes `LoadingProxyLodBarrier`; pause-safe (`dt == 0`) + `m_manifoldCount (+0x20)` contact fallback |
| **World timer & weather** | `FrameTimerUpdate` / `EnvManager` global | `0x140C8B030` / `0x146FC1AE8` | Raw cloud/wind nodes and render-sun clamp remain deliberately disabled |
| **DLC Mod Menu & Catalog** | `dlc_menu.cpp`, `dlc_actions.{h,cpp}`, `dlc_extra.{h,cpp}`, `dlc_catalog.{h,cpp}` | `packages=1`, `manifests=39/39`, `tables=141`, `records=239552` | `70,017` decoded, `11,662` new vs base (`baseDiff=1`); Quick Kits, Ocean/Ship Cheats, categorized spawners with drill-down thumbnails, Archive DB, DLC Fast Travel under Travel |

### 14.2 Dye Equipment frame-drop root causes & fixes (`2026-12-19`)

Opening **PLAYER > Dye Equipment** and switching `Character` (`Kliff` / `Damiane` / `Oongka`) previously stalled frames due to four compounding bottlenecks:
1. **Synchronous render-thread UI snapshots (`dye.cpp`)**: `Dye::Ready()` and `Dye::SlotCount()` invoked `EnsureUiSnapshot()` → `RebuildSnapshot()` directly on the DX12 `Present` thread on menu open, every character switch, and every 200 ms. Fixed by moving snapshot construction into `Dye::Tick()` (`PumpPublishedUiSnapshot()`) with an `SRWLOCK` mailbox consumed non-blockingly (`< 1 µs`) by `EnsureUiSnapshot()`, plus replacing 192× byte-wise `Read8` in `ReadRecords()` with a single `ReadBytes()` call and filtering hidden tags before name/icon lookups.
2. **Cold PE scans mid-frame (`player.cpp`, `equipment_table.h`, `native_character_identity.h`)**: first-time calls to `ResolveCoreGlobal()`, `ResolveNativeEquipVtableProfile()`, and `info_keys_detail::Profile()` scanned hundreds of MB of `CrimsonDesert.exe` mid-frame. Fixed by skipping `Core` global resolution on `revision >= 2800` (where `CoreCell`/`CoreProfileCell` are unused) and pre-warming `WarmNativeEquipVtableProfile()` + `WarmNativeCharacterIdentity()` on the init thread during `Dye::Install()`.
3. **6× redundant per-NPC classification in `InspectProfileCell` (`player.cpp`)**: party-less `CharacterManager` NPCs caused `FindProfileEquipComp` + `IdentifyCharacterFromComp` (and 3× `ResolveAuthoredInfoKey` hash walks) to run up to 6× per NPC across 32 NPCs per slice. Fixed via a direct `world.trackedOwner[index]` pointer-equality fast path (`~3 µs`), single-pass `FindProfileEquipCompAny()`, 16-actor modern slice cap with 1000 ms empty-lap backoff, a 256-slot O(1) direct-mapped vtable cache (`equipment_table.h`), and a reload-validated O(1) protagonist negative filter (`native_character_identity.h`) that rejects non-playable NPCs in `< 0.5 µs` while preserving full live `ReadNativeCharacterIdentityWithProfile()` revalidation on positive protagonist matches.
4. **Synchronous burst `.paz` icon loading on the render thread (`icons.cpp`, `pak.cpp`)**: 10–15 new icons per character triggered synchronous `CreateFileW`/LZ4/`CreateCommittedResource` calls in a single frame. Fixed by moving `.paz` reads + LZ4 decoding onto a background worker thread with a 16-handle LRU `PazHandleCache` (`pak.cpp`), and capping DX12 GPU texture uploads on the render thread to **2 icons / 1.5 ms per frame**.

### 14.3 Verification record (`2026-12-19`)

| Check / Artifact | Observed Result |
|---|---|
| Release x64 ASI (`build-clean/Trinity.asi`) | **3,098,624 bytes**, resource `1.4.4.0`, `ENABLE_EXTENDED_HOOKS=OFF`, build stamp **`Dec 19 2026 02:39:46`**, SHA-256 **`7F31F830C231649EE945B48C06BC5056B81DA194B037AE077D90D91B985F9B52`** |
| Release package | `C:\GABUT\apalah\Release\1.4.4\NexusMods\Trinity-v1.4.4-vTweak (2.07.03).zip` (built with `-SkipSteamDeploy`; bundles `Trinity.asi`, `winmm.dll` v10.1.3, 9 language packs, no personal `Trinity.ini`) |
| CTest suite (`ctest --test-dir build-clean --output-on-failure -E TrinityReloadSourceTests`) | **25/25 passed (100%, 0 failed)** in `41.14 s` (DLC actions/browse/catalog/extra/items, keybind settings, dye profiles/records/editor, overlay sync, inventory scan/add/native-add/authored-key, equipment table, info table, native info keys, realm flags, socket layout, damage policy, character identity, travel catalog, friendly immediate, marker state, No Bounty) |
| Targeted `ReloadSourceTests` dye/profile invariants | **5/5 passed** (`test_ui_snapshot_and_background_work_are_bounded`, `test_dye_snapshot_requires_positive_native_wearer`, `test_dye_mirror_and_selection_preserve_target`, `test_both_editors_continue_candidate_search`, `test_mount_detection_shares_native_local_slot_contract`) |
| Live PE `1.0.0.4090` runtime log (`Trinity.log`) | Clean initialization, DX12 FG swapchain wrap + recreation survival, `%LOCALAPPDATA%\Trinity\Trinity.ini` backup/restore, all hooks installed, real-time 1460 Slot Size, dual-realm AddItem, live Dye + Equipment edits, DLC catalog `39/39` manifests |

### 14.4 Remaining deliberately disabled / known limits

- **Unverified world/pet paths**: render-sun clamp, raw cloud/wind/fog nodes, pet-registration capacity override (`MercenaryInfo` key unverified on PE 4014/4090), and legacy money getters remain fail-closed.
- **Auto Ground Landing**: if distant destination terrain collision has not streamed into Havok yet, arrival may briefly hover/drop from above before snapping onto solid ground (documented directly in the menu description across all 10 languages).
- **Kuku Pot retrieval**: remains an unconfirmed edge case for spawned items; compare against naturally obtained controls when reporting.

