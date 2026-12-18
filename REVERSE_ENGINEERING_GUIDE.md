# Trinity architecture and reverse-engineering guide
> **Target Game**: Crimson Desert (BlackSpace Engine)  
> **Current mod**: v1.4.4 (vTweak by Lian), updated 2026-12-19 for TU **2.07.03** (PE **1.0.0.4090**, Steam build 27471360).
>
> **Evidence boundary:** TU 2.07.03 (`PE 1.0.0.4090`) contracts are integrated, verified in live gameplay, and covered by **25/25 passing CTest suites** plus targeted source-invariant checks. The [TU 2.07.03 contract matrix](TU200_RE_NOTES.md#14-tu-20703-pe-1004090--contract-matrix--live-validation) records live-verified VAs, hooks, and remaining disabled paths; [§ 13](TU200_RE_NOTES.md#13-tu-20701-pe-1004014--contract-matrix) retains the TU 2.07.01 (`PE 1.0.0.4014`) baseline.
> **Historical chapters:** older examples below retain their named target. Modern row keys, equipment constructor identities, and native ABIs must use the TU 2.07 (`4014` / `4090`) contracts, not an older struct offset or signature fallback.
>
> Earlier targets remain documented below as version-specific history: TU 2.07.01 / PE 1.0.0.4014, TU 2.04.02 / PE 1.0.0.3446 ([TU200_RE_NOTES.md § 11](TU200_RE_NOTES.md)), and TU 2.02.00 / PE 1.0.0.2850 (timestamp `0x6AA22ABB`). Legacy branches are implementation history, not universal compatibility certification.
>
> **2.04 attribution (historical)**: signature re-derivations for 3446 were contributed by **lucasfelipe24** (PR #2, authored against PE 3460; the `>= 3400` gate admits 3446), then live-validated and repaired by **ReXooGen / Lian** in game on 3446. Fork research by **patoangolano** (TU 2.03.02) supplied the swapchain-recreation crash fix.
>
> **Author / Reference**: Lian

---

## Table of Contents
1. [Engine Architecture & Execution Environment](#1-engine-architecture--execution-environment)
2. [Dual-Realm State Management (Client vs Server Authority)](#2-dual-realm-state-management-client-vs-server-authority)
3. [Memory Safety & Structured Exception Handling (SEH)](#3-memory-safety--structured-exception-handling-seh)
4. [AOB Pattern Scanning & Multi-Anchor Consensus](#4-aob-pattern-scanning--multi-anchor-consensus)
5. [Actor Graph & Local Player Resolution](#5-actor-graph--local-player-resolution)
6. [Combat Subsystem & Assembly Interception (God Mode, Parry, Stats)](#6-combat-subsystem--assembly-interception-god-mode-parry-stats)
7. [Physics, Locomotion & Free Flight Mechanics](#7-physics-locomotion--free-flight-mechanics)
8. [Inventory Architecture, Hex Layout Drift & Safe Spawning](#8-inventory-architecture-hex-layout-drift--safe-spawning)
9. [Equipment Modification, Abyss Sockets & Dye Pipeline](#9-equipment-modification-abyss-sockets--dye-pipeline)
10. [World Simulation, Atmosphere & Time Control](#10-world-simulation-atmosphere--time-control)
11. [Runtime Binary Fingerprinting & Game Version Auto-Detection](#11-runtime-binary-fingerprinting--game-version-auto-detection)
12. [Diagnostics, verification, and unresolved paths](#12-diagnostics-verification-and-unresolved-paths)

Use [the offset reference](README_TU200_OFFSETS.md) for field widths and [the investigation notes](TU200_RE_NOTES.md) for evidence boundaries. Current validators and verified native callers take precedence over older comments in `offsets.h`.

---

## 1. Engine Architecture & Execution Environment

Crimson Desert is built upon Pearl Abyss's proprietary next-generation **BlackSpace Engine**. Unlike standard Unreal or Unity titles:
* **Object model**: custom owners, descriptors, and component graphs. Older equipment classes expose MSVC x64 RTTI; TU 2.07 (`4014`/`4090`) Client/Server/Common classes are COL-free and are identified through exact constructor-written vtables, shared native members, and owner backlinks (including PE 4090's obfuscated `mov eax,[rip+const]; xor eax,mask` decoding to `0xFFFF`). Pointer-array shape is not class identity.
* **DirectX 12 Hooking & Compositing**: Trinity hooks swapchain creation (`CreateSwapChainForHwnd`) and `Present` in `dxgi.dll`, allowing ImGui overlays to composite cleanly before Frame Generation / DLSS 3 frame interpolation with 4 independently fenced submission/upload slots.
* **Work scheduling & frame-time isolation**:
  - **Game-thread UI publishing (Dye)**: `Dye::Tick()` builds `DyeSnapshot` off the DX12 render thread via `PumpPublishedUiSnapshot()` and publishes it through a microsecond `SRWLOCK` mailbox; `Dye::Ready()` / `Dye::SlotCount()` only perform non-blocking copies (`< 1 µs`) on the render thread.
  - **Async `.paz` icon streaming**: `icons.cpp` offloads all chunk-12 and DLC `.paz` reads + LZ4 decoding onto a background worker thread backed by a thread-safe 16-handle LRU cache (`PazHandleCache` in `pak.cpp`). The DX12 render thread drains decoded icons within a strict **2-icon / 1.5 ms per-frame GPU upload budget**.
  - **Init-thread profile warming**: `WarmNativeEquipVtableProfile()`, `WarmNativeCharacterIdentity()`, and legacy `ResolveCoreGlobal()` execute during `Install()` so opening menus never triggers mid-frame multi-100 MB PE pattern scans.
  - Refinement/socket/dye writes run through the game-thread pump; scans are bounded and profile disk saves run on value-only workers.

---

## 2. Dual-Realm State Management (Client vs Server Authority)

The engine executes two parallel internal worlds inside a single `CrimsonDesert.exe` process:
1. **Client Realm**: Responsible for visual rendering, animations, particle effects, HUD, and audio.
2. **Server Authority Realm**: Responsible for authoritative inventory storage, save-game persistence, quest milestones, and attribute states.

```text
       [ Single Game Process: CrimsonDesert.exe ]
                     |
       +-------------+-------------+
       |                           |
[ Client Realm ]           [ Server Realm ]
  - Renders Graphics         - Authoritative Data
  - Local Mirror Memory      - Save-File Disk IO
  - UI & Animation State     - Transaction Validation
       |                           |
       +==== Per-Frame Sync =======+ (Server reconciles & overwrites Client)
```

### The Per-Thread TLS Realm Flag
The engine determines which realm a thread is operating on via a flag in Thread Local Storage (TLS). **The flag slot moved in TU 2.01 (PE rev >= 2760 / 1.0.0.2760+)**, and **split into two bytes in TU 2.04 (PE rev >= 3400)**:
```cpp
inline constexpr uintptr_t kOff_Teb_TlsPointer = 0x58;  // TEB.ThreadLocalStoragePointer
inline constexpr uintptr_t kTls_RealmFlag_TU201 = 509;  // u8: 0 = Client, 1 = Server (TU 2.01+ / PE rev >= 2760, 0x1FD)
inline constexpr uintptr_t kTls_RealmFlag       = 498;  // u8: 0 = Client, 1 = Server (TU 2.00 and earlier, 0x1F2)
// TU 2.04: separate globals/allocator selectors. TU 2.07.01 moves both.
inline constexpr uintptr_t kTls_RealmGlobals_TU204 = 0x1EB;
inline constexpr uintptr_t kTls_RealmHeap_TU204    = 0x1FE;
inline constexpr uintptr_t kTls_RealmGlobals_TU207 = 0x1FB;
inline constexpr uintptr_t kTls_RealmHeap_TU207    = 0x20E;
```

> [!IMPORTANT]
> **The Dual-Realm Write Rule**:
> Resolve and validate **distinct objects for each realm**. Toggling TLS does not turn a server component into a client renderer. Writes are sequential, can partially succeed, and are not an atomic save transaction. Native allocation and rendering require the correct realm and current object identity.
>
> `Inventory::SwitchRealm(value, previous)` snapshots the globals and heap selector bytes **independently** before switching. A partial switch rolls back; `RestoreRealm(previous)` attempts both exact originals even if one restore fails. Do not restore both from one saved heap byte or reintroduce `WriteRealmFlags`.

The calling thread's TEB is obtained through `NtQueryInformationThread`, followed by its TLS pointer chain. The realm helper uses guarded low-address access rather than the game-heap pointer floor. Native SEH leaves restore state in `__finally`; the existing dye guard wraps leaves that contain their own native faults. Legacy nonboolean TLS observations do not authorize guessing a new layout.

---

## 3. Memory Safety & Structured Exception Handling (SEH)

Dereferencing invalid pointers can trigger access violations (`0xC0000005`); readable stale allocations can also return plausible but wrong data. Trinity combines address/range checks, guarded accesses, and native identity/lifetime validation:

### A. Virtual Address Floor Validation
Pointers below `0x10000000` (`kMinPointer`) are discarded immediately to eliminate small integers, error codes, and unmapped low-memory:
```cpp
inline constexpr uintptr_t kMinPointer = 0x10000000;
```

### B. Hardware-Guarded SEH Wrappers
The shared guarded accessors catch access violations. Some native/legacy paths also use raw access; review each caller rather than assuming all accesses are covered. Conceptually:
```cpp
bool ReadPtr(uintptr_t addr, uintptr_t* out)
{
    if (addr < kMinPointer) return false;
    __try {
        *out = *reinterpret_cast<const uintptr_t*>(addr);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
```

### C. Native lifetime and identity checks

- Equipment heap pointers use the stricter `IsEquipmentPointer` floor (`0x100000000`). Neither pointer floor nor `VirtualQuery` proves ownership.
- Equipment requires exact per-build class metadata, owner backlink and native table descriptor: older primary-COL RTTI or the complete4014 constructor profile. Cache module classification, never permission to reuse heap objects.
- Snapshot rows contain copied display values. An edit must rediscover and compare world, selection, type, instance, component, owner, and table/entry identity before writing.
- Inventory traversal checks holder/bucket/slot allocation and mutation epoch. Completed scan evidence is invalidated by churn.
- Expected SEH failures can still be expensive; avoid turning failed discovery into repeated per-frame exceptions.

---

## 4. AOB Pattern Scanning & Multi-Anchor Consensus

Because game updates shift static Relative Virtual Addresses (RVAs), Trinity locates functions and data tables dynamically using **Array of Bytes (AOB)** pattern matching with single-byte wildcards (`??`).

### Multi-Anchor Voting Consensus
Single signatures can occasionally match sibling globals (e.g., matching the server Character Manager instead of the client Character Manager). Trinity uses an array of independent call-site anchors:
```cpp
struct CharMgrAnchor {
    const char* sig;
    uintptr_t   movOff;
};

inline constexpr CharMgrAnchor kCharMgrAnchors[] = {
    // Nine caller-side anchors. Resolve the global for the inspected build;
    // a global address from an earlier IDB is not portable.
    // Each anchor keys only on ABI-fixed bytes between the load and the call
    // (`mov rcx,[rax]` = manager is arg1) plus literal struct offsets.
    // movOff = offset of the 7-byte `mov rax,cs:<global>` within the match.
    {"4D 8B 00 49 C1 E8 20 48 8D 54 24 ?? 48 8B 0D ?? ?? ?? ?? 48 8B 09 E8", 12},
    {"44 8B 82 90 00 00 00 48 8D 54 24 ?? 48 8B 0D ?? ?? ?? ?? 48 8B 09 E8", 12},
    {"44 8B 81 80 01 00 00 48 8D 55 ?? 48 8B 0D ?? ?? ?? ?? 48 8B 09 E8", 11},
    {"45 8B 07 48 8D 55 ?? 48 8B 0D ?? ?? ?? ?? 48 8B 09 E8", 7},
    {"44 8B 45 C0 48 8D 55 C8 48 8B 0D ?? ?? ?? ?? 48 8B 09 E8", 8},
    {"44 8B C3 48 8D 54 24 58 48 8B 0D ?? ?? ?? ?? 48 8B 09 E8", 8},
    {"45 8B 06 48 8D 54 24 30 48 8B 0D ?? ?? ?? ?? 48 8B 09 E8", 8},
    {"44 8B 03 48 8D 54 24 30 48 8B 0D ?? ?? ?? ?? 48 8B 09 E8", 8},
    {"C1 E8 20 48 8D 54 24 78 48 8B 0D ?? ?? ?? ?? 48 8B 09 E8", 8},
};
```
During initialization, matching anchors vote on the global. Multiple anchors reduce ambiguity; they do not replace validating the resolved graph. On the inspected TU 2.02 image, a longer `kSig_GameCoreGlobal` pattern resolves the core at `0x146C2D9F0`. Old relative-address relationships are corroboration, not discovery rules.

`ReadableSpans` uses VirtualQuery within SizeOfImage, with a section-header fallback when no spans are found. A unique match must still be checked against disassembly and callers. In particular, the old equipment-refresh and DyeApplySlot signatures matched unrelated functions despite plausible prologues.

---

## 5. Actor Graph & Local Player Resolution

The player entity is not a static object. When transforming, mounting, or transitioning cutscenes, the engine dynamically respawns actor objects.

```text
[ Character Manager Global ]
            |
            v
[ Character Vector: character*[] ] (Array of ~400 live entities)
            |
            v
[ Owner Object (SelfPlayer) ]  <----+ (Round-Trip Verified)
  + 0x88 -> Type Descriptor (Tag=1) |
  + 0xA0 -> Possessor / Controller  |
              |                     |
              v                     |
       [ Possessor Object ]         |
         + 0xD0 -> Pawn Reference --+
```

### The Possessor Round-Trip Identity Proof
During combat, multiple transient clone bodies may carry `ObjectType == 1`. To identify the **single true controlled body**, the engine verifies a bidirectional pointer round-trip:
$$\mathbf{*(*(owner + 0xA0) + 0xD0) == owner}$$
Use the round-trip to establish a particular owner/possessor relationship, then combine it with current-world membership and type checks. Client and server realms can have distinct live bodies; companion bodies can share a possessor. A single round-trip does not assign a protagonist index to every related object.

### Protagonists, mounts, and client replicas

- **TU 2.02+ `owner+0x50` is an entity ID**, not Kliff/Damiane/Oongka numbering. Primary identity paths gate the older party-index interpretation to `revision < 2800`.
- On TU 2.07 (`4014`/`4090`), `Inventory::IdentifyCharacterFromComp` follows `owner+0x68 → sub+0x20 → status+0x30` into `CharacterInfo` and resolves exact authored protagonist names (`Kliff`, `Damian`, `Oongka`) through the published `CharacterInfo` map (on PE 4090, the Character registry loop loads the pointer global at implementation `+0x60`). `ReadNativeCharacterIdentity()` applies a reload-validated O(1) negative filter against the live registry/map metadata to reject non-playable NPCs in `< 0.5 µs`, while always running full live `ReadNativeCharacterIdentityWithProfile()` revalidation on positive protagonist matches.
- **Fast profile discovery (`player.cpp`)**: `DiscoverProfileSlice()` checks a direct pointer-equality fast path against `world.trackedOwner[index]` / `trackedActor[index]` in `CharacterManager` first (`~3 µs`), skips unused `Core` cells on `revision >= 2800`, uses single-pass `FindProfileEquipCompAny()` (1 `IdentifyCharacterFromComp` per NPC instead of 6), caps modern slices at 16 actors, and backs off to `1000 ms` after a full empty lap. `GetNativeEquipKind()` uses a 256-slot direct-mapped `thread_local` vtable cache.
- `Player::GetControlledOwner` is separate from indexed party owners/actors. Shared-possessor humanoid bodies may still need stat upkeep without a successful equipment-derived character index.
- Mount discovery requires native descriptor tag 5, a validated equipment table, and positive-instance gear. Local mount tags 0–4 map to Chamfron, Horse Armor, Saddle, Stirrups, Horseshoes.
- Client stat and dye discovery use the native registry: `root+0x38 → registry+8 → map`, `0x100`-byte buckets with at most 31 key/index pairs. A positive cache retains the actual pair/node/owner binding and rechecks it. The registry is not a guessed mapping from party index to entity key.

---

## 6. Combat Subsystem & Assembly Interception (God Mode, Parry, Stats)

All damage calculations, hit reactions, and vital modifications pass through a central dispatch choke point: `pa_StatApplyDelta` (`kSig_DamageApply`).

```cpp
int64_t __fastcall hkDamageApply(void* targetOwner, uint16_t statusId,
                                 int64_t time, int64_t delta, uintptr_t sourceCtx,
                                 char a6, char a7, char a8, char a9, char a10, void* out)
```

### A. Register Calling Conventions & Semantics
* `targetOwner` (`RCX`): The victim's vital-owner component (`marker + 0x18`).
* `statusId` (`DX`): Native dispatcher status ID. Outgoing health classification resolves the HP ID from the appropriate native realm tables; it is not a universal hardcoded zero.
* `delta` (`R9`): Signed integer representing stat change (negative = incoming damage, positive = healing).
* `a6..a10`: Positional native flags. Older gameplay-assist branches manipulate some of them, but a numeric tuple alone does not establish lethal/nonlethal semantics. In particular, both lethal and NoDead skills can use cause/type `(8,10)`.

### B. Perfect Parry (Just Guard) Implementation
Current `hkJustWindowEval` calls the original evaluator first, then can promote a failed timing result when Easy Parry/Evade is enabled and the matching guard/evade input was observed within **700 ms**. The verified evaluator is `0x1407FCC80`. Damage-dispatch assist branches also remain in `ApplyClassifiedDamage`; the old snippet that changed only reaction bytes is not the complete implementation. Obsolete `kSig_JustCore` patterns are not used.

### C. God Mode, No Fall Damage & Infinite Stamina
* **God Mode / stamina / spirit**: ownership-aware hooks and upkeep validate current stat entries rather than retaining a stale root after reload. See `TrackedStatEntry`, `ClientStatEntry`, and `PinValidatedEntry`.
* **No Fall Damage**: the branch also requires the player target, no enemy attacker, null source context, and landing/cause checks. A null source alone does not classify every damage event as a fall.
* **Stat view**: owner+0x68 → actor+0x20 → marker+0x18 → root; require `*root == marker`. Array at root+0x58, u32 count at root+0x60, entry stride 0x90, **u16 entry IDs**. Native observations had 20 entries; `ReadStatView` accepts counts 1–256 and never scans a fixed 64 records.
* **Gauge IDs**: the implementation retains version-specific stamina/spirit alias predicates. **48/49 are heat/frost accumulation**, not mount stamina. Do not copy older fixed-ID tables into new hooks.

### D. One-hit kill and nonlethal damage

The native damage-event wrapper (`0x141FE7470` on the inspected build) supplies a scoped source/victim/time context. `DamageBuffData+0x118` is the NoDead byte, checked with its native class identity. Only the verified HP dispatcher return (`0x141FE7FDE`) can consume that context. `damage_policy::ApplyOutgoing` requires a verified lethal controlled-player HP hit, valid health/floor state, and matching event identity. NoDead, unknown, scripted, and non-HP cases keep native behavior; no forced floor reset is used.

### E. Ocean, Diving & Ship Stats (TU 2.07 / PE 4090)

Swimming and ship mechanics evaluate dynamic pools and rate stats outside `hkStatCommit`:
* **`kSig_StatEvaluate_TU207`** (`0x141A16490` on PE 4090): continuous pool evaluator hooked by `hkStatEvaluate` (`player.cpp`). Refills **Stamina** (`StatusInfo` row `25`, including swimming drain), **Breath / Diving** (row `27`), and blocks **Ship Sink** accumulation (row `84`) for tracked player/vehicle owners.
* **`kSig_StatGetValue_TU207`** (`0x141A0EE40` on PE 4090): unified rate-stat getter hooked by `hkStatGetValue`. Multiplies **SwimSpeedRate** (row `16`) for Super Swim Speed and **Ship speed/turn rate rows** (`54`, `55`, `56`) for Ship Speed & Turn Boost, restoring cleanly when toggled off.

### F. Server-Thread No Bounty Clear (TU 2.07 / PE 4090)

Enabling **No Bounty** on PE 4014/4090 previously faulted when invoked without the native serializer's `TLS+0x260` notification context. Current `world.cpp` hooks `ServerBountyComponent::vtable+0x140` (`hkServerBountyTick4014` @ `0x14E3822B0` on PE 4090) and verifies `Inventory::HasNotificationContext()` before issuing native current-faction forgiveness (`payPrice = 0`), clearing active wanted/bounty/pursuit state immediately while preserving normal NPC combat and mortality.

---

## 7. Physics, Locomotion & Free Flight Mechanics

### Why Integrator Velocity Scaling Fails
The Havok character proxy does not accept naive velocity multiplication. The locomotion engine runs a closed-loop feedback servo:
1. Calculates drive velocity.
2. Passes drive velocity into sub-step driver `sub_2F49550`.
3. Measures actual displacement: $\Delta P = (P_{\text{after}} - P_{\text{before}}) / dt$.
4. Clamps any overshoot back to expected limits.

Directly modifying position in the Havok integrator causes the servo to detect an illegal displacement, causing severe rubberbanding and stuttering.

### The Sub-Step Arg3 Velocity Injection
Trinity hooks the locomotion sub-step driver (`kSig_LocoStepper`):
```cpp
void hkLocoStep(void* comp, float dt, float* vel, char a4, char a5, char a6, char a7)
```
* **Super Run / Super Swim Fallback**: Directly scales horizontal drive velocity components (`vel[0]`, `vel[2]`) in `arg3` before the servo processes it (with `kOff_MoveComp_MoveOwner_TU207 = 0x2D0` identifying the moving owner on PE 4090).
* **Free Flight**: When airborne, holding ascend (Caps Lock / RB) or descend (Ctrl / RT) directly overrides vertical velocity `vel[1] = flightSpeed`. When buttons are released, normal Havok gravity and physics instantly resume without hover clamps.

### Destination Marker Teleport & Native Havok Ground Raycast (TU 2.07 / PE 4090)
* **World-origin resolution (`teleport.cpp`)**: prioritizes live `OriginSector` (`0x1470AAFE4`/`0x1470AAFE6`, offset `0x1470AAFD8`) and `g_legacyMarkerOriginGlobal` (`0x147096030`) over stale client-pawn transforms. World-space destination coordinates (`destWorldX/Z`) are retained and rebased every frame against floating-origin shifts (with a 1-frame rebase-lag guard) so long-distance teleports never overshoot.
* **Auto Ground Landing (`kSig_RaycastWorld_TU207` @ `0x143F05E90`, world `0x146EBC180`)**: casts a native world-space Havok terrain probe (`Query_TerrainWithWater = 0x5F` / `Query_Terrain = 0x56`, excluding `LoadingProxyLodBarrier`) to snap directly onto solid ground, with pause-safe handling (`dt == 0` while World Map is open) and `m_manifoldCount (+0x20)` contact fallback. If distant terrain collision is not streamed yet, the arrival holds safely above until collision streams in.

---

## 8. Inventory Architecture, Hex Layout Drift & Safe Spawning

### Cross-Version Binary Layout Comparison Table

| Parameter / Offset | TU 1.10 – 1.15 | TU 1.16 | TU 1.17 – 1.18+ | TU 2.00 | TU 2.01 – 2.02 | Description |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **Slot Stride** | `0xC0` (192 bytes) | `0xC8` (200 bytes) | `0xC8` (200 bytes) | `0xC8` (200 bytes) | `0xC8` (200 bytes) | Memory distance between items in bag array |
| **`TrItemValue` Buffer** | `0xC0` (192 bytes) | `0x108` (264 bytes)| `0x108` (264 bytes)| `0x108` (264 bytes)| `0x108` (264 bytes)| Working allocation size for item values |
| **Item Definition Array**| `table + 0x50` | `table + 0x50` | `table + 0x58` | `table + 0x58` | `table + 0x58` | Pointer array holding item definition rows |
| **Abyss Sockets Pointer**| `+0x58` | `+0x58` | `+0x60` | `+0x60` | `+0x60` | Offset to 5-slot socket vector in item value |
| **Bucket Type Offset** | `+0x42` | `+0x42` | `+0x418` | **`+0x428`** | **`+0x428`** | Item definition's default storage selector; source version branches |
| **Equip Entry Stride** | — | — | Historical layouts need per-build validation | Historical layouts need per-build validation | **TU 2.02: `0xD0`, tag `+0xC8`, no scored fallback** | Distinct from the bag slot stride |
| **TLS Realm Flag** | `498` | `498` | `498` | `498` | **`509` (`0x1FD`)** | Client/server selector byte in TLS |

### Dynamic Slot Stride Dispatcher
```cpp
uintptr_t GetSlotStride()
{
    const GameVersionInfo& info = GetGameVersion();
    if (info.tu <= GameTU::TU_1_15)
        return 0xC0; // 192 bytes on TU <= 1.15
    return 0xC8;     // 200 bytes on TU >= 1.16
}
```

### Bucket Type, Real-Time Slot Size (1460) & Slot-Expansion Setter
Bucket layout and item-definition routing must be selected by the admitted revision. Exact TU 2.07 (`4014`/`4090`) `ItemInfo` default storage is a pair of **u16** values at `+0x248/+0x24A` (with lazy row loading via `0x1403F1130` on PE 4090); native Add Item uses the recovered variant0 bucket-routing helper rather than falling back to the first bag. Older `+0x428` observations apply only to their target. The native expansion setter dropped its dead pointer argument in TU 2.02: `f(holder, int* outErr, u16 bucketType, u16 expansion)`. On PE 4090, engine global `g_MaxInventorySlots` (`0x1470390A8`) fixes the hard bag ceiling at **`1460` (`0x5B4`)**; Trinity resolves `SlotArrayRealloc` (`0x14054B990`) and applies live reallocation + native setter updates on the game thread so Slot Size changes take effect immediately in inventory without reloading a save.

### The Free-Space Gate (Never Hooked)
The "inventory full" pre-check before the insert planner (free = `(i16)cap(+0x14) - (i16)used(+0x12)` for non-stackables, a stack-max formula for stackables) has **no unique byte shape** in the 2.02 image (static hunts on the ~375 MB EXE found none — the refusal error is runtime-resolved). The mod keeps the gate inputs healthy instead: `RepairUsedSlots` recounts `used` downward to physical occupancy, and the anti-shrink guards in `ApplySlotCapToHolder` / `StampExpandOverride` keep expansion overrides in place.

### Item creation and current limitations

The4014 path requires distinct validated authority/client holders, native bucket preflight, an authority-issued shared instance ID, native `TrItemValue` construction, planning and the recovered **five-argument bucket commit**. Cleanup runs in the same realm, with exact selector restoration. It never enters older raw merge/append, synthetic-ID or client-only success fallbacks. The planner trampoline is published before hook enablement.

Those older fallbacks remain historical branches and must not be used to characterize4014 behavior. A server-first native operation can still partially succeed if subsequent client placement fails; it reports failure rather than inventing a rollback or a raw replacement. **Two native successes are not a save acknowledgement or proof of Kuku Pot retrieval.**

### Numeric rows and authored names

Modern ItemInfo and CharacterInfo rows hold numeric keys at+0. `info_keys.h` follows the proven published descriptor registry, lowercases the authored name, hashes it, compares full canonical strings in descriptor map+0x38, and returns the separately stored **actual key**. Numeric table map+0x58 then returns the row index; callers verify the resident row key. Scene catalogs use the same two-step distinction, not direct hash-to-row equivalence. Inventory owns a binding-validated name snapshot to avoid a reverse scan of thousands of nodes per catalog item; it invalidates on registry/map/table/world changes.

### Real-Time Differential Inventory Change Tracker & Buyback System
To prevent displaying unobtained master database items as "missing", Trinity employs a real-time auto-diff snapshot engine:
1. **Baseline**: build an aggregate type/quantity snapshot across resumable inventory slices; publish only after a complete traversal with current mutation checks.
2. **Comparison**: at most 32 type comparisons and one history update per visit. A completed lap schedules the next after 3000 ms; this is not a full scan every 1500 ms.
3. **Loss classification**: quantity reductions can be labeled Sold / Discarded after equipped-item checks. This is an inferred quantity change, not a captured proof of the exact native sale event.
4. **Ledger**: persist history in `Trinity_LostItems.txt`. Restoration uses the add-item path and inherits its limitations.

---

## 9. Equipment Modification, Abyss Sockets & Dye Pipeline

### A. Equipment Component Access
Worn equipment sits inside the character's actor component:
$$\text{Actor} \longrightarrow \text{*(*(actor + 0x68) + 0x38)} = \text{Equip Component}$$

That route is only a candidate. The validator requires exact class metadata and `comp+8 → owner+0x68 → sub+0x38 == comp`. On4014 it resolves three unique constructor anchors, validates their common-constructor calls and shared virtual members, and classifies only their exact distinct module vtables. The installed table is comp+0xA0 → descriptor, data+8/count+0x10, row0xD0/tag0xC8. Older RTTI validation remains separate. A table-shaped allocation alone is insufficient.

### B. Dye Rendering Pipeline
* **Palette Encoding**: 10 distinct color families with a 10x10 shade matrix + neutral gradient tones.
* **Custom RGB Mixer**: Directly injects 24-bit RGB values (`R, G, B: 0..255`) into the material channel descriptor.
* **Material/condition**: UI material 0 maps to `0xFFFF` natural; 1–10 are template IDs, not a promise of a particular metallic/glossy appearance on every part. UI condition 100 = pristine, 0 = worn, encoded as `(100 - percent) * 127 / 100`.
* **Cross-Version Fallback**:
  * Modern TU 1.17+: Stack frame size `0x50` (`kSig_DyeApplyBatch`).
  * Legacy TU 1.10–1.16: Stack frame size `0x120` (`kSig_DyeApplyBatch_Legacy`).
* **TU 2.07.03 (`PE 1.0.0.4090`) Status**:
  * `kSig_DyeApplyBatch` (`0x140B30D10`), `kSig_DyeUpsert` (`0x142783710`), `kSig_DyeVisualSet` (`0x140B317E0`), `kSig_DyeVisualClear` (`0x140B32FD0`), and `g_clientRegistryGlobal` (`0x1470AA5A8`) all resolve uniquely and are live-verified.
  * `ReadRecords()` reads the full dye vector (`count * 16` bytes) in one `ReadBytes()` call, and UI snapshots are built on the game thread (`PumpPublishedUiSnapshot`) and consumed non-blockingly on the render thread (`EnsureUiSnapshot`).
* **TU 2.02 Status (historical)**:
  * `kSig_DyeApplyBatch` (VA `0x1409165D0`), `kSig_DyeUpsert` (`0x142355870`), `kSig_DyeVisualSet` (`0x1409170C0`) and `kSig_DyeVisualClear` (`0x140918770`) all carry over.
   * `kSig_DyeApplySlot` resolves to an unrelated hash/registry utility at `0x142B41E60` and remains disabled. This does not disable the genuine per-channel visual leaves. Mount requests use the mount's own client target, one channel per visit at least 16 ms apart, without player dye-ack batches or automatic re-equipping.
   * Old standalone DyeRecordRemove signatures are unresolved; the native indexed shift helper has a different contract. Current explicit clears store per-channel clear records and invoke the validated client clear leaf, preserving the rest of the item payload.

### C. Abyss Sockets Architecture
Constructed socket count varies by item and must be read from its vector:
* **Record Stride**: 6 bytes per socket (`kSocketRec_Stride = 6`).
* **Record Field**: Offset `+0x00` stores the `uint16_t` Abyss Rune Type ID (`0xFFFF` = empty socket).
* **Other fields**: durability u16 +2, index u8 +4, padding +5. Preserve durability/padding rather than inventing a marker/state value.
* **Explicit layout selection**: modern vector at +0x60, size +0x68, capacity +0x6C, unlocked **u8** +0x70; legacy +0x58 only via its version branch. An empty modern vector is not a reason to probe another layout.
* **Bounds**: unlocked <= size <= 5 and size <= capacity, with fresh header/range validation. Never resize metadata to fabricate five sockets.

### D. Refinement/socket queue and frame-time work

`RefineRequest` stores world/selection/type/instance/source/table identity and per-field serials. The queue has a 64-request bound and a 15-second lifetime. New values supersede older values for the same field; superseded completions must not overwrite the new result.

One request is pumped at least 16 ms apart. Both component realms are freshly verified, and holder cursors alternate: at most 2048 records/8 headers with a cooperative ~1 ms slice budget, versus the old 256-record/50 ms retry. Invalid/unavailable paths back off 500 ms. The budget applies to the scan portion, not every operation in the tick. Completion/matches reset on mutation or allocation changes. UI publication stays capped at 200 ms even while retries run; an unchanged value is not a reason to rebuild all display metadata.

`Synced` confirms verified component data, not a game-save write; the executor can accept distinct client/server component readbacks when holder traversal evidence keeps invalidating. Historical equipment-profile I/O uses value copies and automatic replay remains disabled. On4014, changed client refinement/socket additions queue a deduplicated game-thread two-argument native effect refresh, with owner/world/all-item/refinement/socket payload revalidation. A newer pending state replaces its stamp. Removals, durability-only updates and unchanged retries do not schedule empty-old refreshes; effect non-stacking still needs live validation.

### E. Material retouch and payload preservation

The former Material/Condition `touched` flag was unused, and `PumpDyeRetouch` never became active; it also skipped All zones. The replacement is `Dye::Retouch` → `EnqueueDye` → `ProcessRequest`:

1. Queue identity is established immediately, with a 350 ms debounce. Only an unstarted retouch can be coalesced; latest value wins separately for material and condition.
2. On the game thread, revalidate the source and read current zone records. `BuildDyeRetouchRecords` changes only material +4/+5 and/or condition +11, keeping each zone's RGB/group/alpha/other payload.
3. Missing or explicitly cleared zones are skipped. All zones uses the existing dyed-zone mask, not a copy of zone 1's color. Empty selection produces `NoDyedZones` and a UI prompt to choose a color.
4. `RequestedDyeMask` controls batch, upsert, visual leaves and targeted readback. Mounts retain staged sparse-channel processing. Recheck identity throughout native operations.

Native `0x14074A930` copies material from record+4 into the render parameter block at +0x28; `0x14074AA60` performs the downstream material/part lookup. `BuildSetRecord` now preserves natural `0xFFFF` instead of substituting template 1. Clear detection additionally requires zero RGB/alpha/+12 and a high-bit condition sentinel: natural material by itself is not a request to clear color.

The native upsert's replacement branch copies bytes 0–12. `SameDyePayload` compares those 13 bytes, ignoring storage tail 13–15. Readback confirms data agreement, not the visual effect of every template on every mesh.

### F. Named Dye Profiles

`SaveProfile` captures all current channels from the loaded equipment on the game thread, then saves a value-only copy asynchronously. It does not parse raw game save files. Apply restores all 12 zones, with explicit clear records for zones absent from the saved mask. Player/mount mode, revision and typeId must match; instance IDs may differ between uses, but each queued application is still tied to a current exact item.

`Trinity_DyeProfiles.dat` beside the ASI uses magic `TRDYPR01`, fixed 300-byte records, FNV32 integrity checksum, and a 64-profile limit. Names occupy 64 bytes including terminator. Writes use unique temporary files, FlushFileBuffers and MoveFileExW; memory publication follows successful replacement. Corrupt/unsupported files are not overwritten as empty libraries. This library is distinct from `Trinity_DyeCache.dat` and the historical equipment INI.

---

## 10. World Simulation, Atmosphere & Time Control

### A. Time of day
The numeric field-clock path is distinct from the render sun. Historical render-manager lower/upper clamps are **disabled on4014** because their field contract is unverified. A recovered field-time hook is not proof that the visible sun freezes.

### B. Environment and weather
The4014 path uses re-anchored native rain/snow/dust getters and the proven environment-manager route. Raw cloud/wind/fog node writers are disabled rather than applying older float offsets to the new keyed-property table. See the current evidence matrix for the exact supported contract boundary.

---

## 11. Runtime Binary Fingerprinting & Game Version Auto-Detection

### The Static PE Header Trap
Some older releases shared the PE resource version `1.0.0.2474`, making that value insufficient to distinguish their layouts. Do not generalize that limitation to every title update: the inspected TU 2.02 PE reports `1.0.0.2850`.

### The PE Revision Ladder (TU 2.00+)
For the recorded TU 2.00+ releases the revision moves per update. Current `DetectVersion` reads PE metadata and evaluates dye signature fingerprints, then gives revision thresholds precedence in its decision ladder:

| PE Revision | Title Update |
| :--- | :--- |
| `1.0.0.2474` | TU 1.18.02 (static header value) |
| `1.0.0.2625` | TU 2.00.00 |
| `1.0.0.2658` | TU 2.00.01 |
| `1.0.0.2692` | TU 2.00.02 |
| `1.0.0.2760` | TU 2.01.00 |
| `1.0.0.2850` | TU 2.02.00 (detected at `revision >= 2800`) |
| `1.0.0.2944` / `1.0.0.2976` | TU 2.03.x |
| `1.0.0.3446` | TU 2.04.02 (gate `>= 3400`) |
| `1.0.0.3576` | TU 2.04.08 |
| `1.0.0.4014` | TU 2.07.01 (supported) |
| `1.0.0.4090` | **TU 2.07.03** (current, Steam build `27471360`) |

Only exact admitted TU 2.07 revisions (`4014` for TU 2.07.01, `4090` for TU 2.07.03) earn `(Active)` support. Unverified revisions (e.g. `3700`, `4015`, `4091`) report unverified/unsupported: gameplay hooks and mutation paths are disabled while the overlay remains available. Never infer support solely from an open menu, a Ready flag, or an open-ended `>=` revision threshold.

### The Live Machine Code Fingerprint Solution (legacy fallback, TU <= 1.18)
Trinity uses the following decision structure (excerpt; omitted cases are documented in
`src/core/version_detect.cpp`). The excerpt below is historical; the current ladder handles exact4014 and unsupported revisions before older branches.
```cpp
const bool hasModernDyeBatch = (mem::FindPattern(game::kSig_DyeApplyBatch) != 0);
const bool hasLegacyDyeBatch = (mem::FindPattern(game::kSig_DyeApplyBatch_Legacy) != 0);

if (g_versionInfo.revision >= 2800) {
    g_versionInfo.tu = GameTU::TU_1_18_01_Plus;
    snprintf(g_versionInfo.displayStr, sizeof(g_versionInfo.displayStr),
             "Crimson Desert TU 2.02.00 (Active)");
} else if (g_versionInfo.revision >= 2750) {
    /* ... TU 2.01.00 ... */
} else if (g_versionInfo.revision >= 2690) {
    /* ... TU 2.00.02 ... */
} else if (g_versionInfo.revision >= 2650) {
    /* ... TU 2.00.01 ... */
} else if (g_versionInfo.revision >= 2625) {
    /* ... TU 2.00.00 ... */
} else if (hasModernDyeBatch) {
    g_versionInfo.tu = GameTU::TU_1_18_01_Plus;
    snprintf(g_versionInfo.displayStr, sizeof(g_versionInfo.displayStr),
             "Crimson Desert TU 1.18.02 (Active)");
} else if (hasLegacyDyeBatch) {
    g_versionInfo.tu = GameTU::TU_1_14;
    snprintf(g_versionInfo.displayStr, sizeof(g_versionInfo.displayStr),
             "Crimson Desert TU 1.14 - 1.15 (Legacy Compatible)");
}
```

## 12. Diagnostics, verification, and unresolved paths

### A. Disabled contracts must stay disabled

- **Wrong equipment targets:** TU2.02's generic refresh is Challenge Description UI; on4014 `0x141191780` is likewise not refresh and `0x14308B230` is not equipment batch. The proven4014 entries are `0x140B30C20` refresh and `0x140B1ED70` batch. Do not synthesize old batch wrappers to force a rebuild.
- **DyeApplySlot**: the `0x142B41E60` hash/registry function is not a dye API. Native visual set/clear leaves are separate functions and remain available through validated client targets.
- **RegisterCrimeEvent**: the removed hook used a `uint32_t` where the callee consumed a `const char*`, truncating pointers and faulting at `+0x1E4F217`. The current No Bounty feature uses the wanted-state evaluator and WantedInfo prices.

### B. Interpret status and logs narrowly

| Signal | What it establishes | What it does not establish |
|---|---|---|
| Equipment `Synced` | Distinct client/server component data verified; holder evidence is reported separately | Game save committed to disk or effects rebuilt without stacking |
| Old `components=2 holders=0` | Two component readbacks succeeded on that visit; no handled holder item match counted | That no values changed, or that there are no inventory holders |
| New incomplete `reason/cursor/restarts` | Where the request stopped and recorded scan progress | A single universal cause for every incomplete edit |
| Dye `visual=FFF` | Wrappers completed for the 12 requested channels | Every part/pixel has a visibly different material |
|4014 Add Item success | Both validated holders completed the native placement path | Save/reload, retrieval or every later native item operation succeeds |

`Trinity.log` records the build stamp. Match reports to that stamp and artifact hash, not only the mod's numeric version. A stale pointer in a log is not a live inspection target after a process restart or reload.

### C. Frame-time budgets and overlay ownership

Enable **SYSTEM → Performance Diagnostics** when investigating hitches. `perfLogging=0` is the default; disabled metric calls skip the QPC sampling path. Every ten seconds, reports show the maximum measured invocation per subsystem and overlay fence wait when a maximum reaches 2 ms. Values are not averages, and column maxima may be from different frames.

The DX12 overlay keeps **four submission slots**, also matching ImGui's frames-in-flight allocation. Fence completion is required before allocator/upload reuse, independently of back-buffer index. Wait timeout, stale event, API failure, and device removal do not authorize unsafe reuse. WARP fixture success demonstrates synchronization behavior, not compatibility with every Frame Generation/HDR configuration.

### D. Inventory and trust caveats

`RepairInventorySlice` resumes occupancy counting and applies downward used-slot corrections only after validation. It does not reset item attributes or prove a save was repaired. UI refresh does not run the exhaustive `RepairUsedSlots` path. Some explicit legacy operations still invoke that helper.

On TU 2.07 (`4014` / `4090`), `friendly.cpp` installs immediate native relationship-gain hooks (`InstallTrust4014`) gated by native `FriendlySource` (verified on PE 4090 @ `0x141D69B23`): **`Greet (1)`**, **`Present (2)`**, **`FeedVehicle (10)`**, **`FeedFromCampStraw (13)`**, and **`Talk (14)`**, clamping the scaled trust total to `0–100` in both the native ledger and popup. The redundant `Max Trust (All Relationships)` toggle and sweep have been removed. Older `SetNpc`/`SetPet` prologue hooks remain version-gated for earlier builds; the wrong popup tail cave and unproven pet-limit override (`key 67`) remain disabled on TU 2.07. Error `298648703` alone proves neither a trust threshold nor save corruption.

Kuku Pot retrieval remains an unconfirmed scenario. Compare exact item/type, quantity, build stamp/hash and a naturally obtained control. The TU 2.07 spawner uses both native placements; only older branches retain direct-placement/partial-realm fallbacks. Visibility alone does not establish a retrieval contract.

### E. Reproduce local checks

From the project directory, with CTest on PATH:

```powershell
powershell.exe -ExecutionPolicy Bypass -File "Build_Trinity.ps1" -Configuration Release -BuildOnly
# Or package Release ZIP without deploying to Steam folders:
powershell.exe -ExecutionPolicy Bypass -File "Build_Trinity.ps1" -Configuration Release -SkipSteamDeploy
ctest --test-dir "build-clean" --output-on-failure -E "TrinityReloadSourceTests"
python -B "scripts/inspect_dye_material_native.py" --va 0x14074A930 --bytes 304
```

The normal artifact is `build-clean/Trinity.asi`; extended hooks default OFF, and `Build_Trinity.ps1` refreshes `src/core/build_timestamp.h` on each build. Record resolved dependency commits: ImGui uses `v1.91.5-docking`, while MinHook tracks `master`.

Current TU 2.07.03 (`PE 1.0.0.4090`) verification is recorded in [TU200_RE_NOTES.md § 14](TU200_RE_NOTES.md#14-tu-20703-pe-1004090--contract-matrix--live-validation) (`25/25` CTests passing plus live runtime log on `PE 1.0.0.4090`); the earlier TU 2.07.01 baseline remains archived in [§ 13.4](TU200_RE_NOTES.md#134-verification-record).
