#pragma once
#include <cstddef>
#include <cstdint>

// ---------------------------------------------------------------------------
// Trinity - Crimson Desert game interface registry.
//
// This is the ONLY place the mod encodes knowledge about the game binary.
// Everything here is a *byte signature* or a *struct offset* rather than an
// absolute address, so a game patch that shifts code around does not silently
// break us: at load time we re-scan for the signatures below and log if any
// fail to resolve. IDB addresses in comments are RVAs from the analysis dump
// (imagebase 0x0) and are documentation only - never used at runtime.
//
// Engine: Pearl Abyss custom engine ("pa::" namespace). RTTI is intact, so
// class/reflection names are durable anchors across updates.
//
// The stat model below was originally derived against the pre-1.17 game build and
// re-validated where noted against Crimson Desert 1.17.00 (EXE SHA-256
// A1DFC0329E177240A978EE4CC3D331E5DDD1903D1055787816199C559E16857C) in
// IDA (every signature here is a confirmed unique match).
// ---------------------------------------------------------------------------

namespace trinity::game
{
    // Any pointer below this is treated as bogus (unmapped / small-int garbage).
    inline constexpr uintptr_t kMinPointer = 0x10000000;

    // --- Actor / character layout ------------------------------------------
    // A gameplay character ("owner" object, vtable 0x50B9A10) classifies itself
    // and reaches its stat/vital chain through these offsets:
    //   owner  [0x48]  -> object-type enum (int; see ObjectType)
    //   owner  [0x68]  -> actor
    //   actor  [0x20]  -> status marker
    //   marker [0x18]  -> root / vital owner (see kOff_Marker_TargetOwner)
    // The object-type enum is the engine's own classification (registered in
    // IDB sub_15F530). NOTE: the +0x48 word is NOT how the local player is
    // found - on the live player it flickers (0/3/8) and several characters
    // read 1 at once during combat. The controlled body is resolved by the
    // engine's own predicate instead: player-class type-descriptor tag +
    // possessor round-trip (see kOff_Owner_Possessor / kOff_Owner_TypeDesc).
    // The enum below is kept only as documentation of the classification.
    inline constexpr uintptr_t kOff_Owner_Actor       = 0x68;
    inline constexpr uintptr_t kOff_Actor_StatusMarker = 0x20; // actor -> status marker
    inline constexpr uintptr_t kOff_Owner_ObjectType  = 0x48;  // int32 ObjectType (documentation only)

    enum ObjectType : int32_t
    {
        Obj_SelfUser            = 0,
        Obj_SelfPlayer          = 1,  // the locally-controlled character
        Obj_GamePlayData        = 2,
        Obj_NonPlayerCharacter  = 3,
        Obj_Mercenary           = 4,
        Obj_Vehicle             = 5,
        Obj_Pet                 = 6,
        Obj_OtherPlayer         = 9,
    };

    // --- Stat / attribute entries ------------------------------------------
    // The engine resolves an attribute to a 0x90-byte "stat entry":
    //   sub_145A5D0(component, attrId) -> entry = [component+0x58] + 0x90*index
    // Layout, reverse-engineered from the commit function sub_C19E1A0 which
    // recomputes and writes these fields:
    //   +0x00 : int32  type id  (see StatType below)
    //   +0x08 : int64  current value  (absolute)   == norm(+0x20) + base(+0x18)
    //   +0x18 : int64  base value
    //   +0x20 : int64  normalized current (current - base)
    //   +0x28 : int64  floor / lower clamp
    //   +0x30 : int64  cap (max) - the value the "is full" flag compares against
    // The commit clamps current DOWNWARD only (a target above current is
    // ignored), so raising a stat requires writing the fields directly.
    inline constexpr uintptr_t kOff_StatEntry_Type       = 0x00; // u16 statusRow (PE4014+) / int32 type
    inline constexpr uintptr_t kOff_StatEntry_Current    = 0x08; // int64 absolute current at LastTime
    inline constexpr uintptr_t kOff_StatEntry_Rate       = 0x10; // int64 signed continuous rate (<0 drain, >0 regen)
    inline constexpr uintptr_t kOff_StatEntry_Base       = 0x18; // int64 base / normal max
    inline constexpr uintptr_t kOff_StatEntry_Norm       = 0x20; // int64 overflow above base (max = Base + Norm on PE4014+)
    inline constexpr uintptr_t kOff_StatEntry_Floor      = 0x28; // int64 lower clamp
    inline constexpr uintptr_t kOff_StatEntry_Cap        = 0x30; // int64 max / cap (exhaust recovery threshold on PE4014+)
    inline constexpr uintptr_t kOff_StatEntry_LastTime   = 0x38; // uint64 last commit/eval timestamp (PE4014+)
    inline constexpr uintptr_t kOff_StatEntry_RecovDelay = 0x40; // uint64 exhaustion regen delay timestamp (PE4014+)
    inline constexpr uintptr_t kOff_StatEntry_Remainder  = 0x50; // int16 sub-tick fractional remainder (PE4014+)
    inline constexpr uintptr_t kOff_StatEntry_Exhausted  = 0x52; // uint8 exhausted state flag (PE4014+)
    inline constexpr uintptr_t kSizeof_StatEntry         = 0x90; // stride between entries


    // A character's stat entries form ONE contiguous 0x90-stride array with
    // health first (the pointer at root+0x58, i.e. [component+0x58]; entry i =
    // base + 0x90*i). The fresh player resolve reaches this health entry from
    // the SelfPlayer character (kOff_Root_StatArray), then derives the stamina
    // and spirit entries by scanning the array and type-checking each slot.
    // NOTE: a body carries more than one stamina-typed entry - the sprint gauge
    // (type 20) sits several slots past the type-17 meter - so we track ALL
    // stamina-typed slots, not one offset.
    inline constexpr int kStatArray_ScanEntries = 64; // slots scanned from health (covers all extended ability and flight gauges)

    // Stat entry type ids (these are the *type* tags stored at entry+0x00, not
    // the attribute enum index). Confirmed against this build.
    enum StatType : int32_t
    {
        StatType_Health      = 0,
        StatType_Stamina     = 17, // a stamina-typed gauge, but NOT the sprint one
        StatType_Spirit      = 18, // internal spirit / mount energy gauge
        StatType_MountSprint = 19, // authoritative mount/horse gallop & sprint gauge
        // The gauge that actually depletes while sprinting. Found empirically:
        // it was the only array slot decreasing during a sprint (base 120000,
        // draining ~7000/s), and unlike the others it carries a real cap.
        // Type 17 pins full without stopping sprint; type 20 is the real gate.
        StatType_SprintSt   = 20,
        // The HUD Spirit bar. Type 18 is a partially-filled internal gauge that
        // never moves on screen; the displayed 0-30 pool (confirmed against the
        // in-game stat screen) is this type instead. Same trap as Stamina above.
        StatType_SpiritPool = 21,
        // Live 1.17 capture (0.13.26): these are the authoritative gameplay
        // pools. Type 22 at slot 12 fell from 320000 while sprinting; type 23
        // at slot 13 fell from 110000 while spending spirit. The older 17/18
        // entries remain full and are internal/secondary gauges on this build.
        StatType_StaminaPool117 = 22,
        StatType_SpiritPool117  = 23,
        StatType_HeatBurn       = 48, // Heat/Fire/Burn accumulation gauge (Base 400000). NEVER pin as stamina or player catches fire!
        StatType_ColdFrost      = 49, // Cold/Frost accumulation gauge (Base 400000).
    };
    // NOTE (movement speed): the player stat array also carries two "rate"
    // entries (type 30 and type 74) that rest at 100000 == 1.0x, but writing
    // them has NO effect on locomotion - on-foot movement speed is driven by
    // the character physics move controller, not the stat array. Left for a
    // future milestone; see the project notes.

    // --- Signatures --------------------------------------------------------

    // --- God Mode: guard the single stat-commit choke point ----------------
    // Every HP change - combat, fall damage, drains, heals - is applied by one
    // of several "apply" functions (IDB sub_1459D30 / sub_145B9E0 / sub_145C0F0
    // / sub_145FE10), and ALL of them funnel their final value through ONE
    // commit, pa_StatCommit (IDB sub_BED7820):
    //     int64 pa_StatCommit(void* entry, int64 time, int64 target, uint16 f)
    // It reconstructs current = base(+0x18) + norm(+0x20), clamps it to `target`
    // / floor, then writes current(+0x08) and norm(+0x20). It is the sole writer
    // of the authoritative current-HP field.
    //
    // God Mode hooks it: after the original runs, if the entry is the player's
    // tracked health entry, we force current back to full. Because that happens
    // synchronously inside the commit call - the instant HP is written, before
    // any death check up the stack reads it - a single huge hit (fall damage,
    // one-shots) can never be observed at a lethal value. This is the old
    // per-frame pin moved to the exact write site, which removes the between-
    // frame race that let fall damage kill.
    //
    // pa_StatCommit lives in the .link section (not .text); the scanner walks
    // the whole committed image, so that is fine. Prologue: mov [rsp+10],rbx;
    // push rbp/rsi/rdi; sub rsp,20; mov rbx,[rcx+18]; movzx ebp,r9w;
    // TU 2.01+ pa_StatCommit (IDB sub_14C4E6A80): unique match.
    inline constexpr const char* kSig_StatCommit =
        "66 44 89 4C 24 20 48 89 54 24 10 53 55 56 57 41 56 48 83 EC 40 4C 8D 71 18 48 89 CF 48 8B 49 20";

    // Legacy (TU 2.00) pa_StatCommit
    // OBSOLETE in TU 2.02.00 (0 hits in final scan; kept for reference).
    inline constexpr const char* kSig_StatCommit_Legacy =
        "48 89 5C 24 10 55 56 57 48 83 EC 20 48 8B 59 18 41 0F B7 E9 48 03 59 20 48 89 D6 48 89 CF 4C 39 C3";

    // TU 2.07+ (PE 4090 verified unique @ 0x141A16490): dynamic pool evaluator.
    //   int64_t* __fastcall StatEvaluate(void* entry, int64_t* outVal, uint64_t nowTime, int16_t* outRem)
    // Continuous drains (swimming Stamina row 25, diving Breath row 27, Ship Sink row 84)
    // evaluate Current + Rate * (nowTime - LastTime) / 100 here without calling StatCommit each frame.
    inline constexpr const char* kSig_StatEvaluate_TU207 =
        "48 89 5C 24 10 48 89 74 24 18 48 89 7C 24 20 41 56 48 83 EC 20 48 8B FA 48 8B D9 0F B7 11 4D 8B";

    // TU 2.07+ (PE 4090 verified unique @ 0x141A0EE40): unified status reader.
    //   int64_t* __fastcall StatGetValue(void* statRoot, int64_t* outVal, uint16_t statusRow, uint64_t nowTime)
    // Reads rate stats (flag +0x16 == 0, e.g. SwimSpeedRate row 16 where 1,000,000,000 == 1.0x)
    // from [statRoot+0x18], and delegates dynamic pools to StatEvaluate.
    inline constexpr const char* kSig_StatGetValue_TU207 =
        "48 89 5C 24 08 48 89 6C 24 10 56 57 41 56 48 83 EC 20 41 0F B7 D8 48 8B FA 48 8B F1 8B D3 48 8B 0D ?? ?? ?? ?? 4D 8B F1 8B EB E8";

    // --- Damage multipliers: hook the damage-apply dispatcher ---------------
    // One level above pa_StatCommit sits a per-status "apply signed delta"
    // dispatcher (IDB sub_145B2A0):
    //   int64 pa_StatApplyDelta(void* targetOwner, uint16 statusId, int64 time,
    //                           int64 delta, void* sourceCtx,
    //                           char a6..a10, void* out)
    // It early-outs on delta == 0, routes the primary vital (HP, statusId 0)
    // into a dedicated HP helper (IDB sub_1459400) and every other status into
    // a generic sibling. All battle damage - incoming AND outgoing - passes
    // through it while BOTH sides are still identifiable:
    //   targetOwner          : the victim's vital-owner object; for a tracked
    //                          character it is marker+0x18 (see below)
    //   sourceCtx +0x68      : the attacker's actor. sourceCtx is the same
    //                          object our player chain calls "owner"
    //                          (marker+0x08), so the existing chain offsets
    //                          identify the attacker.
    // Argument/caller layout cross-checked against an earlier game build
    // (sub_1412D8340 there - byte-identical dispatch shape) and re-validated
    // in our dump: unique match at 0x145B2A0.
    inline constexpr const char* kSig_DamageApply =
        "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 48 83 EC 70 49 8B C1 49 8B E8 0F B7 DA 48 8B F1 4D 85 C9";
    inline constexpr const char* kSig_DamageApply_Alt =
        "48 89 5C 24 ?? 48 89 6C 24 ?? 48 89 74 24 ?? 57 48 83 EC ?? 49 8B C1 49 8B E8 0F B7 DA 48 8B F1 4D 85 C9";

    // --- Combat Timing & Hitbox Evaluator: Perfect Parry & Perfect Dodge (sub_1407219c0) ---
    // Evaluates incoming attack timing windows for Perfect Parry (r9b == 1) and Perfect Dodge (r9b == 0).
    // Returning true and setting *outResult = 1 natively triggers deflect/counter reactions and slow-motion.
    inline constexpr const char* kSig_CombatTimingEval =
        "48 8B C4 41 55 41 56 41 57 48 83 EC 70 C5 78 29 40 A8";

    // --- Just-window evaluator, TU 2.02.00 verified @ 0x1407FCC80 (1 hit) ------
    // This is the SAME function kSig_CombatTimingEval hunted (its 2.01 anchor),
    // extended past the ambiguous 17-byte head with the body that makes it
    // unique: `mov r8d,2; cmp [global],r8d` + the AVX save block. Contract
    // (live-verified from its two call sites @ 0x1409B5CDA / 0x1409B5D50):
    //     uint8_t f(void* mgr, void* buf, float aux /*xmm2*/, uint8_t isGuard /*r9b: 1=guard, 0=evade*/,
    //               bool* outWindows /*stack arg5*/);
    // Returns al = "Just success". Caller (guard site) on al==1 sets the perfect-
    // guard event (enemy stagger + counter window); the evade site reads a
    // window byte from outWindows. Forcing return 1 + *outWindows=true promotes
    // a normal guard/dodge into a native perfect parry/evade with counters.
    // Also unique on TU 2.07.01 @ 0x1409E1070. Stack frame grew by 0x40;
    // retain the xmm9 save to distinguish the unrelated same-prologue function.
    inline constexpr const char* kSig_JustWindowEval =
        "48 8B C4 48 89 58 10 44 88 48 20 48 89 48 08 55 56 57 41 54 41 55 41 56 41 57 "
        "48 8D A8 ?? FD FF FF 48 81 EC ?? ?? 00 00 C5 F8 29 70 B8 "
        "C5 F8 29 78 A8 C5 78 29 40 98 C5 78 29 48 88";

    // --- Just Core: Just Guard (Perfect Parry) & Just Evade (Perfect Dodge) ---
    // Evaluates timing windows for Perfect Parry (a4 != 0) and Perfect Dodge (a4 == 0).
    // Overriding returns true and *a5 = true, triggering native slow-mo and counters.
    // OBSOLETE in TU 2.02.00 (both forms FAIL): the "mov rax,rsp; push rbp;
    // push r14" prologue family is gone from the 2.02 build and no
    // replacement was found that is byte-distinguishable (30 generic
    // "vmovups xmm1,[rcx+0xB8]" sites share the old body anchor). The sig is
    // ALSO unreferenced by any .cpp in this mod - left as documentation.
    inline constexpr const char* kSig_JustCore =
        "48 8B C4 55 41 56 48 81 EC ?? ?? ?? ?? C5 FC 10 89";
    inline constexpr const char* kSig_JustCore_Alt =
        "48 8B C4 55 41 56 48 81 EC ?? ?? ?? ?? 44 0F 29";

    // marker+0x18 -> the character's vital/target owner: the object battle
    // damage is addressed to (the `targetOwner` argument above). Validation:
    // its first qword points back at the marker.
    inline constexpr uintptr_t kOff_Marker_TargetOwner = 0x18;

    // --- Fresh player resolution (character manager) -----------------------
    // The churn-proof alternative to the accessor-discovered stat-entry ring:
    // the gameplay-character manager owns a vector of every live character,
    // and the local player is the single one whose ObjectType is SelfPlayer.
    // Resolving it fresh each tick yields an always-current player with no
    // stale cache - a body transition (mount/transform) reallocates the
    // character, but the next resolve simply returns the new one. See the
    // trinity-engine-architecture notes for the full derivation.
    //
    // The manager is read as `manager = *(*G)` from ~30 sites, each of which
    // then passes it as ARG1 to one of the char-manager API functions.
    //
    // Why the original signature broke, and what replaced it. It keyed on the
    // caller's prologue plus the register the manager was cached into:
    //   mov r14,rdx; mov r12,rcx; mov rax,cs:G; mov r15,[rax]; lea rdi,off_...
    // Every one of those registers is the register allocator's free choice. A
    // game update recompiled that function and duly renamed `mov r15,[rax]` ->
    // `mov rsi,[rax]` and `lea rdi` -> `lea r13`, killing the match while the
    // code's MEANING was untouched.
    //
    // The anchors below instead key only on the bytes between the load and the
    // call - `mov rcx,[rax]` (manager is arg1), the arg2/arg3 setup, and
    // literal struct offsets. Those registers are fixed by the Win64 ABI and
    // the constants are fixed by the struct layout, so none of it is the
    // allocator's to rename. Each anchor is independently unique image-wide and
    // resolves the same global; Install() cross-checks that they agree, so a
    // future update has to break all of them at once to disable the feature,
    // and a single stale survivor cannot quietly win the vote.
    //
    // CAUTION: the same API family is also called with two SIBLING globals
    // (0x61830D0 / 0x61830D8 in the current dump) - the client/server realm
    // split, see the trinity-engine-architecture notes. Do NOT loosen these
    // into "any global passed to the char-manager API": that also matches the
    // wrong realm's manager, which resolves fine and then fails silently. Keep
    // every anchor tied to a specific call site.
    //
    // In the current dump all four resolve to qword_61830F8 (was qword_6181090
    // before the update).
    struct CharMgrAnchor
    {
        const char* sig;
        uintptr_t   movOff; // offset of `mov rax,cs:<global>` (7-byte instr) within the match
    };

    inline constexpr CharMgrAnchor kCharMgrAnchors[] = {
        // TU 2.01.00+ consensus anchors (all 9 uniquely verified against qword_146C29C88):
        // Anchor 0: sub call with ABI setup and shift count
        {"4D 8B 00 49 C1 E8 20 48 8D 54 24 ?? 48 8B 0D ?? ?? ?? ?? 48 8B 09 E8", 12},
        // Anchor 1: struct offset +0x90 setup before manager call
        {"44 8B 82 90 00 00 00 48 8D 54 24 ?? 48 8B 0D ?? ?? ?? ?? 48 8B 09 E8", 12},
        // Anchor 2: struct offset +0x180 setup (RBP frame)
        {"44 8B 81 80 01 00 00 48 8D 55 ?? 48 8B 0D ?? ?? ?? ?? 48 8B 09 E8", 11},
        // Anchor 3: mov r8d,[rdi] setup before manager call
        {"45 8B 07 48 8D 55 ?? 48 8B 0D ?? ?? ?? ?? 48 8B 09 E8", 7},
        // Anchor 4: struct offset +0xC0 setup
        {"44 8B 45 C0 48 8D 55 C8 48 8B 0D ?? ?? ?? ?? 48 8B 09 E8", 8},
        // Anchor 5: struct offset +0x58 setup
        {"44 8B C3 48 8D 54 24 58 48 8B 0D ?? ?? ?? ?? 48 8B 09 E8", 8},
        // Anchor 6: mov r8d,[rsi] with RSP+0x30 frame
        {"45 8B 06 48 8D 54 24 30 48 8B 0D ?? ?? ?? ?? 48 8B 09 E8", 8},
        // Anchor 7: mov r8d,[rbx] with RSP+0x30 frame
        {"44 8B 03 48 8D 54 24 30 48 8B 0D ?? ?? ?? ?? 48 8B 09 E8", 8},
        // Anchor 8: shift count with RSP+0x78 frame
        {"C1 E8 20 48 8D 54 24 78 48 8B 0D ?? ?? ?? ?? 48 8B 09 E8", 8},
    };
    // TU 2.02.00: the old 11-byte form ("48 8B 0D ?? ?? ?? ?? 48 8B 49 58 E8")
    // matches 2 sites (one false positive elsewhere). Pinned to the true site
    // @ 0x14035C0BB by the tail "90 40 38 74 24 40" (nop; cmp byte[rsp+0x40],sil)
    // that follows the call. Rip target = 0x146C2D9F0 == charMgr(0x146C2DF18)
    // - 0x528, exactly the relationship the TU 2.01 IDB recorded, so the
    // [rcx+0x58] deref + rip-resolve contract is unchanged.
    inline constexpr const char* kSig_GameCoreGlobal =
        "48 8B 0D ?? ?? ?? ?? 48 8B 49 58 E8 ?? ?? ?? ?? 90 40 38 74 24 40";
    // TU 2.02.00 status: MULTI(2) on this build (true site 0x14035C0BB + false
    // positive 0x140663A49). Superseded by the pinned 22-byte kSig_GameCoreGlobal
    // above, which is UNIQUE (1 hit). Kept for reference; not referenced by any .cpp.
    inline constexpr const char* kSig_GameCoreGlobal_TU201 = "48 8B 0D ?? ?? ?? ?? 48 8B 49 58 E8";

    // Character manager -> the vector of all gameplay characters. It is the
    // engine's custom pa vector (data ptr, then u32 size, u32 capacity);
    // element i is a character* at data + 8*i. Confirmed against the character
    // factory sub_24AA890 (registers each new character via
    // sub_589D00(mgr+0xB8, &char)) and the append helper sub_589D00.
    // Also confirmed on TU 2.01.00 (build 1.0.0.2760) by Cheat Engine Table v5.0.
    inline constexpr uintptr_t kOff_CharMgr_ListData       = 0xB8; // character*[] data ptr (TU 2.00 / TU 2.01)
    inline constexpr uintptr_t kOff_CharMgr_ListCount      = 0xC0; // u32 count (TU 2.00 / TU 2.01)
    inline constexpr uint32_t  kCharList_MaxCount          = 8192; // sanity bound (live ~388)

    // Selecting the ONE controlled body among SelfPlayer-typed characters.
    // objType==1 is unique only AT REST (live-confirmed: 388 chars, exactly one
    // type-1). During combat / body transitions the engine spawns transient
    // SelfPlayer-typed characters, so several can carry objType==1 at once and
    // "first type-1 in the vector" flickers between the real body and transients
    // (observed live: the resolved player oscillated every frame).
    //
    // The engine's OWN local-player accessor (IDB sub_2393AA0, the only reader
    // that walks this list to return "the player") disambiguates with a
    // POSSESSOR ROUND-TRIP: the controlled character's possessor/controller at
    // owner+0xA0 points BACK at the character via possessor+0xD0. Only the one
    // body its controller actually possesses satisfies
    //   *(*(owner+0xA0)+0xD0) == owner
    // so this is a deterministic single source of truth, not a heuristic - and
    // it is self-validating: only a real pointer round-trip can match, so a
    // wrong offset resolves to nothing rather than to a wrong character.
    // LIVE-CONFIRMED: exactly one character matches the round-trip per tick,
    // stable across combat/transitions, while the +0x48 objType count swings
    // wildly - the round-trip is the true single source of truth.
    inline constexpr uintptr_t kOff_Owner_Possessor  = 0xA0; // -> possessor/controller
    inline constexpr uintptr_t kOff_Possessor_Pawn   = 0xD0; // -> back-ref to owner (client realm pawn)
    // TU 2.04 live-verified (3462): the possessor carries BOTH realm pawns side
    // by side - +0xD0 round-trips the client body, +0xD8 the server body. The
    // server pawn's own holder (via sub+0xB8) is the server-authority inventory
    // the reconcile writes to; missing it is why client-only adds get wiped.
    inline constexpr uintptr_t kOff_Possessor_ServerPawn = 0xD8; // -> server-realm pawn

    // The engine's class gate in that accessor is NOT the +0x48 objType word
    // (which on the LIVE player flickers 0/3/8 and is unusable): it reads the
    // type-descriptor at owner+0x88 and tests its tag byte (*(owner+0x88)+1)
    // with ((tag - 1) & 0xF7) == 0, i.e. tag 1 (SelfPlayer) or 9 (OtherPlayer)
    // = a player-class character (see also sub_30DF50, the same tag switch).
    // This tag reads a stable 1 on the player. It is the ONLY type read used.
    inline constexpr uintptr_t kOff_Owner_TypeDesc   = 0x88; // -> type descriptor (tag byte at +1)
    inline constexpr uintptr_t kOff_Owner_PartyIndex = 0x50; // legacy party index; TU 2.02 ENTITY ID, never character/mount identity

    // A resolved character IS the god-mode "owner" object (vtable 0x50B9A10):
    // its ObjectType is at +0x48 (kOff_Owner_ObjectType) and its vital chain is
    //   owner -> actor(+0x68) -> marker(+0x20) -> root(+0x18) -> statArray(+0x58)
    // root is the same "component" the stat accessor takes as its argument, so
    // the stat-entry array is the pointer at root+0x58 whose first entry
    // (index 0) is the Health entry. Type-checking that entry as Health
    // validates the whole walk before we trust it.
    inline constexpr uintptr_t kOff_Root_StatArray = 0x58; // ptr -> stat entry[0] (Health)

    // --- World: live position (read-only milestone) ------------------------
    // The per-actor "physics move controller" object carries a 16-byte
    // position vector (x,y,z,w floats) at +0x90. A dedicated SIMD movement-
    // integration function (IDB sub_3A3E140) is called once per tick with
    // that controller as its first (rcx) argument and writes the updated
    // position back to [rcx+0x90] before returning; hooking its ENTRY and
    // reading rcx+0x90 *after* calling through gets the just-updated value
    // with a plain function hook (no mid-instruction/codecave hook needed).
    //
    // NOTE (2026-07-09): statically, this function is reached through a
    // polymorphic per-actor movement-tick dispatch (sub_2F4A720, itself only
    // reachable via a vtable slot), not an obviously input-only/player-
    // exclusive path, so it looked like it might fire for NPCs/mounts too.
    // LIVE-VERIFIED CLEAN, though: the user confirmed the tracked coordinates
    // track the local player correctly in-game (no static player-identity
    // chain to this controller was ever found - the movement-tick dispatch
    // apparently only reaches this path for the player in practice).
    //
    // Prologue: mov rax,rsp; mov [rax+20h],r9; mov [rax+10h],rdx; push rbp;
    // push r14. Unique match in this build.
    inline constexpr const char* kSig_MoveUpdate =
        "48 8B C4 4C 89 48 ? 48 89 50 ? 55 41 56";
    inline constexpr uintptr_t kOff_MoveOwner_Position      = 0x90; // x,y,z,w f32
    // The integrator writes the frame's velocity back to +0xD0 (it computes
    // new position = pos + velocity and stores the velocity at [a1+208]).
    // Zeroing this while pinning a teleport keeps the integrator from flinging
    // the proxy on the next tick.
    inline constexpr uintptr_t kOff_MoveOwner_Velocity      = 0xD0; // x,y,z,w f32
    inline constexpr uintptr_t kOff_MoveOwner_PrevVel       = 0xE0; // x,y,z,w f32 (m_previousVelocity)
    inline constexpr uintptr_t kOff_MoveOwner_ManifoldCount = 0x20; // int32 m_manifold.getSize() (verified @ 0x143E82F2F)

    // --- Super Jump: scale the integrator's INPUT velocity -------------------
    // Scales the up component of the desired-velocity vector at +0xC0
    // (world-space: [0]=x, [1]=y up, [2]=z) before sub_3A3E140 (the Havok
    // character-proxy integrator) consumes it. Works because a jump is a
    // ballistic impulse: once airborne there is no ground/locomotion authority
    // fighting the scaled velocity. Rising-only (positive y above the
    // threshold) so falling and stair-stepping are never amplified.
    inline constexpr uintptr_t kOff_MoveOwner_DesiredVel = 0xC0; // x,y,z,w f32 (input velocity)
    inline constexpr int       kIdx_MoveOwner_Up         = 1;    // vertical component (y)
    // Only amplify an upward velocity that is clearly a jump/launch, not the
    // small +y jitter of walking over steps/slopes, so ground movement is left
    // alone. Units are the engine's own velocity scale (position is ~cm).
    inline constexpr float     kSuperJump_RiseThreshold  = 1.0f;

    // --- Super Run: scale the locomotion stepper's drive velocity ------------
    // GROUNDED movement speed CANNOT be won at the integrator - three
    // attempts inside sub_3A3E140, all live-disproven (2026-07-14):
    //   (a) flat-multiply the input velocity (+0xC0): pulses on uneven
    //       ground, dead uphill;
    //   (b) scale the resolved position delta (+0x90 diff across the call):
    //       still stuttery;
    //   (c) (a) plus corrections for the integrator's prev-velocity fast-path
    //       heuristic (+0xE0) and a pre-applied ground-constraint clip (its
    //       arg2 plane): downhill perfect, uphill still EXACTLY 1x, rough
    //       roads stutter.
    // Scaling the "CharacterMoveSpeedInfo" data table also had zero effect:
    // each character's actionchart binary (actionchart/bin__/<name>.paac,
    // loader IDB sub_1B47F60) embeds its OWN copy of the move-speed data
    // (AnimationInfo moveSpeedInfoArray) - the global table is design-source
    // only, never read back at runtime.
    //
    // WHY the integrator can't be beaten (HW-watchpoint trace of +0xC0,
    // 2026-07-14): the character movement component runs a SERVO. Per tick it
    //   1. computes a drive velocity,
    //   2. passes it as ARG3 into a sub-step driver (IDB sub_2F49550) that
    //      writes it to moveOwner+0xC0 and calls the integrator itself, then
    //   3. measures the displacement that actually happened and books it back
    //      (IDB sub_2F4DE00 writes +0xC0 = (pos_after - pos_before) / dt).
    // Any velocity injected inside the integrator makes the body overshoot
    // what the servo expected and step 3 pulls it right back - pulsing on the
    // flat, hard 1x clamp uphill.
    //
    // THE FIX (live-verified via Frida arg3 scaling: "worked very well, very
    // smooth", including uphill, up to 10x): hook the sub-step driver and
    // scale the HORIZONTAL components of arg3 before the servo consumes it.
    // Vertical stays untouched (gravity rides in arg3 y at ~-55 while
    // grounded; scaling it would slam the character into the ground).
    //
    // MS x64: a1=rcx component, dt=xmm1 f32, arg3=r8 -> f32 x,y,z drive
    // velocity, a4=r9b, a5..a7 stack. The component holds the move-owner
    // (integrator arg1 / hknp proxy) at +0x298 - not needed for gating (this
    // dispatch only runs for the local player in practice, same as
    // kSig_MoveUpdate above; Super Jump ships ungated on the same evidence).
    //
    // GOTCHA (cost a live debug round-trip): arg3 points at a scratch buffer
    // at a very LOW address (~0x013FDD70) - far below kMinPointer. The
    // mem::Read32/Write32 helpers reject anything under that floor, so reading
    // the drive vector through them silently returns false and the scale
    // no-ops (symptom: hook installs and fires, but every component reads 0.00
    // and speed never changes). Access this vector raw + SEH-guarded instead;
    // the floor is for validating pointer CHAINS, not arguments the callee is
    // about to dereference anyway.
    //
    // Signature = prologue + home-store/push sequence + the exact frame setup
    // (lea rbp,[rax-798h]; sub rsp,860h). The frame displacements are what
    // make it unique - 6 same-shaped functions match if they are wildcarded.
    // TU 2.01+ LocoStepper: sub-step driver @ 0x1435C1EE0 (unique match)
    inline constexpr const char* kSig_LocoStepper =
        "48 8B C4 48 89 58 10 55 56 57 41 54 41 55 41 56 41 57 48 8D A8 A8 F7 FF FF 48 81 EC 20 09 00 00 C5 F8 29 70 B8";

    // Legacy (TU 2.00) LocoStepper
    // OBSOLETE in TU 2.02.00 (0 hits in final scan; kept for reference).
    inline constexpr const char* kSig_LocoStepper_Legacy =
        "48 8B C4 48 89 58 10 44 88 48 20 55 56 57 41 54 41 55 41 56 41 57 "
        "48 8D A8 68 F8 FF FF 48 81 EC 60 08 00 00 C5 F8 29 70";

    // --- Fast travel / map-gimmick teleport --------------------------------
    // The world map fast-travels through sub_505140(ignored, sceneId, nodeIndex)
    // (IDB 0x505140): a normal, server-blessed travel that streams properly (the
    // only reliable long-range teleport - every memory-write approach desyncs the
    // Havok body; see trinity-open-questions). The first arg is unused (it feeds
    // sub_5019D0, which pulls the travel manager from a global and ignores it),
    // so we pass nullptr. It validates nodeIndex < nodeCount then triggers travel.
    //   char sub_505140(void* /*ignored*/, int sceneId, unsigned nodeIndex)
    // TU 2.03.00 Fast Travel trigger (unique match @ 0x1406550b0):
    inline constexpr const char* kSig_TravelToNode =
        
        "48 89 5C 24 10 48 89 4C 24 08 55 56 41 54 41 56 41 57 48 8D AC 24 70 FE FF FF 48 81 EC 90 02 00 00 41 8B D9 45 8B E0 8B F2 45 85 C9";

    // TU 2.01.00 / TU 2.02.00 Fast Travel trigger (kept for fallback):
    inline constexpr const char* kSig_TravelToNode_TU201 =
        "48 89 5C 24 18 48 89 74 24 20 89 54 24 10 48 89 4C 24 08 55 57 41 56 "
        "48 8D 6C 24 B9 48 81 EC B0 00 00 00 41 8B F0 33 DB 83 FA FF";

    // TU 2.00 Fast Travel trigger
    // OBSOLETE in TU 2.02.00 (0 hits in final scan; kept for reference).
    inline constexpr const char* kSig_TravelToNode_TU200 =
        "48 89 5C 24 18 89 54 24 10 48 89 4C 24 08 55 56 57 48 8D 6C 24 B9 "
        "48 81 EC B0 00 00 00 41 8B F8 33 DB 83 FA FF";

    // Legacy (TU 1.14 - 1.15) Fast Travel trigger
    // OBSOLETE in TU 2.02.00 (0 hits in final scan; kept for reference).
    inline constexpr const char* kSig_TravelToNode_Legacy =
        "48 8B C4 48 89 58 18 89 50 10 48 89 48 08 57 48 81 EC 80 00 00 00";

    // The destinations live in the LevelGimmickSceneObjectInfo registry, a global
    // (IDB qword_6185008), read through its resolver sub_396CC0(u32* sceneId)
    // which returns the scene descriptor (and lazy-loads the data table row on
    // first touch - so it must only be called on the game thread).
    //
    // The resolver body is the shared table-resolver template clone: a byte
    // pattern on it matches ~25 sibling table resolvers (first match in this
    // build is a DIFFERENT table near 0x3318C2 - hooking that produced the
    // v1/v2 garbage menu of four ~25k-node "scenes"). Like the area-name table
    // below, it is found by the string-anchored scan on its unique table-name
    // string instead (see kStr_LevelNameTable for the algorithm).
    //
    // Registry / scene-descriptor / node layout (all live - these tables read
    // zero in the static dump):
    //   registry  +0x08 u32  sceneCount   (resolver keys are 0..count-1)
    //   registry  +0x50 ptr  sceneTable   (desc = *(sceneTable + 8*sceneId),
    //                        null until the resolver lazy-loads the row - use
    //                        the resolver, not the raw slot)
    //   sceneDesc +0x28 u32  nodeCount
    //   sceneDesc +0x20 ptr  nodeArray   (node  = nodeArray + 0xC0*index)
    //   node      +0x10 ptr  gimmick object (a run of std::string members:
    //                        sector keys, an item code, a type template)
    //   node      +0x6c f32  world position x,y,z  (+0x50 is scale, +0x5c a quat)
    // Each "scene" is one gimmick TYPE (scene 0 = bells, 111 = ores, 165 = boards,
    // ...); the node index enumerates every instance of that type on the map.
    inline constexpr const char* kStr_GimmickSceneTable = "LevelGimmickSceneObjectInfo";

    inline constexpr uintptr_t kOff_Registry_SceneCount = 0x08; // u32
    inline constexpr uintptr_t kOff_Registry_SceneTable = 0x58; // ptr[]
    inline constexpr uintptr_t kOff_SceneDesc_NodeCount = 0x60; // u32
    inline constexpr uintptr_t kOff_SceneDesc_NodeArray = 0x58; // ptr
    inline constexpr uintptr_t kNode_Stride             = 0xD0; // TU 2.03+ (0xD8 stride)
    inline constexpr uintptr_t kNode_Stride_Legacy      = 0xC0; // TU 2.01/legacy (0xC0 stride)
    inline constexpr uintptr_t kOff_Node_AliasName      = 0x50; // TU 2.04 engine string (_gimmickAliasName)
    inline constexpr uintptr_t kOff_Node_LevelName      = 0x18; // TU 2.04 engine string (_levelName)
    inline constexpr uintptr_t kOff_Node_Position       = 0x74; // f32 x,y,z in TU 2.03+
    inline constexpr uintptr_t kOff_Node_Position_Legacy= 0x6C; // f32 x,y,z in TU 2.01/legacy

    // The scene descriptor is the reflected class LevelGimmickSceneObjectInfo
    // (112 bytes; field names recovered from its deserializer's error strings,
    // IDB sub_1175F40). The two fields that fixed the fast-travel menu:
    //   _stringKey  : the scene's authored name ("MineIron_01", "TreasureBox",
    //                 "AbyssRuins_Field", ...) - an engine refcounted string:
    //                 desc+0x08 -> string object -> first qword = char* buffer.
    //   _useTeleport: TRUE only for real fast-travel scenes. This is exactly
    //                 the world map's own filter: sub_B58680 marks a map pin
    //                 travelable only when its scene has this flag (7 scenes in
    //                 the live build: the overworld artifact network, Abyss
    //                 Island/Bridge/Core, housing and the two standstone sets).
    //                 Everything else (ores, chests, bells, shops...) is not a
    //                 travel destination, which is why the unfiltered v1 menu
    //                 "barely worked".
    inline constexpr uintptr_t kOff_SceneDesc_StringKey   = 0x00; // engine string
    inline constexpr uintptr_t kOff_SceneDesc_IsBlocked   = 0x0C; // bool
    inline constexpr uintptr_t kOff_SceneDesc_LevelName   = 0x50; // engine string
    inline constexpr uintptr_t kOff_SceneDesc_UseTeleport = 0x10; // bool
    inline constexpr uintptr_t kOff_SceneDesc_IsEmpty     = 0x13; // bool

    // --- Named area boxes (waypoint display names) --------------------------
    // The game has NO per-node names; its map labels AREAS. The data table
    // "FieldLevelNameTableInfo" (registry global IDB qword_619E708, resolver
    // IDB sub_B7B6850) maps a field id (u32) to a hash map of LevelNameInfo
    // entries, each = a named world-space AABB. Point-in-box over these gives
    // the game's own area name for any position - live-verified: the overworld
    // fast-travel artifacts resolve to "AbyssRuins_Her_0021" (Her = Hernand)
    // style names, region-coded (CD/Del/Dem/Her/Kwe).
    //
    // The resolver's code is a template clone shared by ~24 data-table
    // resolvers, so no byte pattern on it is unique. Resolution is a 3-step,
    // string-anchored scan instead (see Teleport::Install):
    //   1. find the ASCII bytes "FieldLevelNameTableInfo" in the module,
    //   2. find the `lea r8, [rip+..]` (4C 8D 05 ..) that references them
    //      (the lazy-load path passes the table name to the open function),
    //   3. scan BACK from that lea for the resolver's prologue below; the
    //      registry global is the RIP-relative `mov rbx` inside it.
    inline constexpr const char* kStr_LevelNameTable = "FieldLevelNameTableInfo";
    // TU 2.02.00 re-verified: both are MULTI by design and are consumed ONLY via
    // FindPatternIf + IsTableRef anchor-hunt (inventory.cpp:2229), never as a
    // unique pattern. Image-wide exact counts: LeaR8Rip = 150637, TableResolver
    // prologue = 24. The FieldLevelNameTableInfo site resolves correctly
    // (prologue at d=0x58, registry global 0x146C4C4B8); do not pin these.
    inline constexpr const char* kSig_LeaR8Rip       = "4C 8D 05 ?? ?? ?? ??";
    inline constexpr const char* kSig_TableResolverPrologue =
        "48 89 5C 24 10 48 89 6C 24 18 56 57 41 56 48 83 EC 50 8B 39 48 8B 1D";
    // Within the prologue: +0x12 is `mov edi,[rcx]`, +0x14 the 7-byte
    // `mov rbx, cs:<registry global>` whose RIP operand we resolve.
    inline constexpr uintptr_t kOff_TableResolver_MovGlobal = 0x14;
    inline constexpr size_t    kLen_MovGlobalInstr          = 7;
    // How far back from the `lea r8` the prologue may sit (it is at +0x5D in
    // this build; give it slack for patch drift).
    inline constexpr size_t    kMax_LeaToPrologue           = 0x180;

    // FieldLevelNameTableInfo row (64 bytes): the LevelNameInfo container is
    // an engine hash map at +0x20..0x3F.
    inline constexpr uintptr_t kOff_LvlRow_BucketCount = 0x18; // u32
    inline constexpr uintptr_t kOff_LvlRow_Size        = 0x1C; // u32 (entry count)
    inline constexpr uintptr_t kOff_LvlRow_Buckets     = 0x28; // ptr (0x100-byte buckets)
    inline constexpr uintptr_t kOff_LvlRow_Entries     = 0x30; // ptr (entry* array)
    // Bucket: [count u32 @0, pad, then (hash u32, entryIdx u32) pairs @ +8].
    inline constexpr uintptr_t kLvlBucket_Stride       = 0x100;
    inline constexpr uintptr_t kOff_LvlBucket_Pairs    = 0x08;
    // LevelNameInfo entry (offsets live-verified via hexdump):
    inline constexpr uintptr_t kOff_LvlEntry_Name      = 0x10; // engine string
    inline constexpr uintptr_t kOff_LvlEntry_IsSector  = 0x18; // bool (_isSectorLevel)
    inline constexpr uintptr_t kOff_LvlEntry_Box       = 0x1C; // f32 min xyz, max xyz

    // --- Map Marker Teleport (clean-room marker capture from crimsondesert-main / mul0095/Trinity) ---
    inline constexpr const char* kSig_DestinationMarker_GlobalRef =
        "48 8B 05 ?? ?? ?? ?? 48 8B 98 A8 00 00 00 C4 C1 78 10 04 24";

    // TU 2.02.00 verified: exactly 5 hits == kExpected_MarkerMatches
    // (0x140A29475, 0x14170602D, 0x141764AF3, 0x141E4EB47, 0x141E4EC5A).
    inline constexpr const char* kSig_MarkerPattern =
        "C5 FB 10 07 C5 FB 11 02 8B 47 08 89 42 08";
    inline constexpr size_t      kExpected_MarkerMatches = 5;

    // Native SetDestinationMarker hook (sub_140D63C90, TU 2.01+ and legacy)
    // Directly intercepts and reads authoritative world map destination pin coordinates:
    // [rcx + 0xE0] = X, [rcx + 0xE4] = Y, [rcx + 0xE8] = Z, [rcx + 0x1EF] = Active flag (1 = active, 0 = cleared)
    inline constexpr const char* kSig_SetDestinationMarker_Fn =
        "48 89 5C 24 10 57 48 83 EC 20 C5 FA 10 81 E0 00 00 00";
    inline constexpr const char* kSig_SetDestinationMarker_Legacy =
        "48 83 79 28 00 C5 FB 10 02 C5 FB 11 81 E0 00 00 00 8B 42 08 89 81 E8 00 00 00";

    // Unique dispatcher where the game routes the user's destination marker (type 0x0C) into SetDestinationMarker
    inline constexpr const char* kSig_SetDestinationMarker_Dispatcher =
        
        "C6 44 24 28 0C FF 90 68 05 00 00 48 85 C0 0F 84 ?? ?? ?? ?? 48 8B D6 48 8B C8 E8";

    // Authoritative destination pin placement in sub_14374FA00 (TU 2.01+ and legacy)
    // Directly captures the player's map click destination pin placement:
    // rbx = authoritative destination marker controller, [rdi + 0x5F0] = clicked world coordinate float[3]
    inline constexpr const char* kSig_Authoritative_SetPin =
        
        "C5 F8 10 87 B0 05 00 00 C5 F8 11 83 F8 01 00 00";

    // Authoritative destination pin clear site in sub_140718BD0 / sub_140718C36
    // Intercepts the engine clearing/cancelling the destination marker pin:
    // rdi = destination marker controller, [rdi + 0x1ED] = 0x300, [rdi + 0x1EF] = 0
    inline constexpr const char* kSig_Authoritative_ClearPin =
        "66 C7 87 ED 01 00 00 00 03 C6 87 EF 01 00 00 00";

    inline constexpr uintptr_t kOff_DestMarker_X       = 0xE0;
    inline constexpr uintptr_t kOff_DestMarker_Y       = 0xE4;
    inline constexpr uintptr_t kOff_DestMarker_Z       = 0xE8;
    inline constexpr uintptr_t kOff_DestMarker_Active  = 0x1EF;
    inline constexpr uintptr_t kOff_DestMarker_Coord3D = 0x1F8;

    // TU 2.02.00 re-verified: MULTI by design (26 raw hits image-wide; scanner
    // reports 21+ only due to its >20 cap). Consumed via FindAllMatches(.., 64)
    // + origin voting in teleport.cpp: 21 votes -> 0x146C1AE10 vs 5 votes ->
    // 0x146767930. Never used as a unique pattern; do not pin.
    inline constexpr const char* kSig_MarkerOriginPrefix =
        "C5 F8 5C 05";

    // TU 2.07+ (PE 4090 verified unique @ 0x143EFF40B): world-origin sector writer.
    // Writes the authoritative 16-byte world origin block:
    //   +0x00/+0x08/+0x10 : vmovss [rip+disp], xmm8 -> originOffsetX/Y/Z (float[3])
    //   +0x18 (7B)        : mov word ptr [rip+disp], si   -> int16 originSectorX
    //   +0x1F (8B)        : mov word ptr [rip+disp], r12w -> int16 originSectorZ
    // Each sector is 1000.0f units wide (verified at 0x143EFF43A & 0x148E7F3E0).
    inline constexpr const char* kSig_OriginSector_TU207 =
        "C5 7A 11 05 ?? ?? ?? ?? C5 7A 11 05 ?? ?? ?? ?? C5 7A 11 05 ?? ?? ?? ?? 66 89 35 ?? ?? ?? ?? 66 44 89 25";

    // TU 2.07+ (PE 4090 verified unique 1/1 @ 0x143F05E90): native world-space physics raycast.
    // Automatically converts world-space origin/end into Havok local space using [0x147096030].
    //   bool __fastcall RaycastWorld(void* unusedThis, uint32_t layer, uint8_t flag,
    //                                const float* originWorld, const float* dir, float maxDist,
    //                                float* outHitDist, float* outNormal, uint8_t* outIsTerrain)
    // Callers verified @ 0x14141324C & 0x140C844FA; collision layer enum verified @ 0x142A52800.
    inline constexpr const char* kSig_RaycastWorld_TU207 =
        "48 8B C4 48 89 58 08 48 89 70 10 48 89 78 18 4C 89 60 20 55 41 56 41 57 "
        "48 81 EC 00 02 00 00 C5 F8 29 70 D8";
    inline constexpr uintptr_t kOff_RaycastWorld_PhysicsObjRip = 0x17E; // mov rax, [rip+disp32] -> &g_physicsWorld
    inline constexpr uint32_t  kQueryLayer_Terrain             = 0x56u; // Query_Terrain
    inline constexpr uint32_t  kQueryLayer_TerrainWithWater    = 0x5Fu; // Query_TerrainWithWater

    // TU 2.02.00 verified (unique @ 0x1435CA7CB, inside the TU 2.02 locomotion
    // helper, same function family as kSig_LocoStepper @ 0x1435C40A0):
    //     mov rax, [rdi]                     (48 8B 07 - was 48 8B 06 / [rsi])
    //     vmovups xmmword ptr [rax+0x1B0], xmm1   (C5 F8 11 88 B0 01 00 00)
    // Only the source register of the player-pointer load changed (rsi -> rdi);
    // Dest2 stays at +0x1B0 and the 8 bytes the inline stub replays
    // (players.front()+3 .. +11) are byte-identical to TU 2.01, so the hook
    // contract and rax capture are unchanged.
    // Old (TU 2.01, FAIL on 2.02): "48 8B 06 C5 F8 11 88 B0 01 00 00"
    inline constexpr const char* kSig_MarkerPlayer =
        "48 8B 07 C5 F8 11 88 B0 01 00 00";

    // TU 2.02.00 verified (unique @ 0x14118A46E, marker-context function):
    //     mov rax, [rbp+...] ; mov byte ptr [rax+0x458], 1 ; lea rdx,[rbp-0x30]...
    // The protection flag displacement moved 0x454 -> 0x458. The trailing
    // "48 8D 55" (lea rdx,[rbp-...]) discriminates the true marker site from
    // a second, unrelated C6 80 58 04 site @ 0x14117DCCF (that one is followed
    // by 48 8B 5C 24 and its enclosing function has no marker-field accesses).
    // Site was chosen by fingerprint: only its +/-0x800 neighborhood contains
    // the destination-marker field disps (0x1EF / 0xE0).
    // Old (TU 2.01, FAIL on 2.02): "C6 80 54 04 00 00 01"
    inline constexpr const char* kSig_MarkerProtection =
        "C6 80 58 04 00 00 01 48 8D 55";

    inline constexpr uintptr_t kOff_Player_Dest0 = 0x90;  // Vec3 x, y, z
    inline constexpr uintptr_t kOff_Player_Dest1 = 0x1A0; // Vec3 x, y, z
    inline constexpr uintptr_t kOff_Player_Dest2 = 0x1B0; // Vec3 x, y, z (TU 2.01 locomotion helper)
    inline constexpr float     kMarker_CoordLimit = 1.0e9f;
    inline constexpr float     kMarker_DestLift   = 10.0f;

    // --- Inventory: item enumeration + quantity editing ---------------------
    // The player's inventory needs no pointer chain from the player object:
    // GetItemQuantity (IDB sub_14A1330) is called by the HUD every time it shows
    // a count, so hooking it captures the live inventory CONTAINER (its 1st arg)
    // within a frame of loading - no transaction, no player walk. From the
    // container, GetInventoryHolder (IDB sub_1CDD520) returns the item holder.
    // Both have unique byte signatures. (Live-confirmed: a walk from here lists
    // every item, and writing a slot's quantity sticks - the game even re-stacks
    // it. Money is the exception: its inventory slot is a passive mirror, so
    // editing it does not change spendable currency.)
    // 1.18.0.2 Native GetItemQuantity (sub_1582880 @ 0x141582880)
    // Called by HUD wallet, vendor shops, and crafting recipes
    inline constexpr const char* kSig_InvGetItemQty =
        "66 89 54 24 10 53 57 48 83 EC 28 0F B7 DA";
    // OBSOLETE in TU 2.02.00 (0 hits in final scan; kept for reference).
    inline constexpr const char* kSig_InvGetItemQty_Legacy =
        "48 89 5C 24 ? 48 89 6C 24 ? 48 89 74 24 ? 57 48 83 EC 20 49 8B E8 0F B7 DA";
    inline constexpr const char* kSig_InvGetHolder =
        
        "40 53 48 83 EC 20 48 8B 41 68 48 8B D9 48 8B 50 20 0F B7 52 30";
    // 4014: native GetHolder includes its CharacterInfo classification probe.
    inline constexpr const char* kSig_InvGetHolder_TU207 =
        "40 53 48 83 EC 20 48 8B 41 68 48 8B D9 48 8B 0D ?? ?? ?? ?? "
        "48 8B 50 20 0F B7 52 30";

    // The engine's OWN slot-expansion setter (TU 2.00 IDB sub_1CE8190;
    // TU 2.02 rebuild @ 0x1420801E0 - it moved into the bucket-cluster region
    // next to BucketForItem/CreateBucket):
    //     TU 2.00: void* f(holder, int* outErr, void* unused, u16 bucketType, u16 count)
    //     TU 2.02: void* f(holder, int* outErr, u16 bucketType, u16 count)
    // The 2.02 build DROPPED the dead 3rd pointer arg: bucketType now arrives
    // in r8 (`cmp word [bucket+0x10], r8w`) and count in r9 (`movzx ebp,r9w`).
    // Calling it with the old 5-arg prototype leaves nullptr in r8, the type
    // never matches, and the setter takes its not-found path (stores a global
    // error code through *outErr) - the expansion is never applied. That arg
    // shift is exactly why the pre-fix build never intercepted the engine's
    // re-stamps even when a setter-shaped function had been hooked.
    // Semantics unchanged (verified in the 2.02 disassembly):
    //     bucket[0x16] = count            ; buff accumulator
    //     bucket[0x1A] = count            ; _varyExpandSlotCount (the real one)
    //     bucket[0x14] = row._defaultSlotCount + count
    // where row comes from the same InventoryInfo-by-type resolver the mod
    // wraps elsewhere (call 0x140433240 with &bucket.type: bounds-checked
    // index into the global table's row array). Note `count` is the
    // EXPANSION, not the cap: the resulting cap is default + count, so a
    // target cap needs count = cap - _defaultSlotCount. Its final write is
    // NOT clamped to _maxSlotCount (the only row+0x4A read gates a dead
    // branch), so counts past the table max do take effect. Preferred over
    // writing kOff_InvBucket_MaxSlots directly, which only pokes a cache the
    // engine recomputes - see kOff_InvBucket_ExpandSlots.
    //
    // HOOKED, not just called, because the engine re-stamps VANILLA values
    // through it behind our back (found 2026-07-15 chasing "inventory full"
    // beside a screen of empty slots). The server-side expansion sync (IDB
    // sub_256DD40, fired from event dispatchers e.g. sub_FCC82B0 on event
    // type 83) recomputes the character-inventory expansion from the unlock
    // items the player actually OWNS: it probes six item-type ids from
    // config, picks the highest owned tier, maps it to a count from config
    // globals, drives this setter on the server holder, then replicates the
    // value to the client realm as network message 2137 (sub_243DDF0 packs
    // it; client handler sub_9B7330 -> sub_80ABC0 -> this setter again, after
    // mapping the wire id to a local InventoryType via qword_6181418). So a
    // poked expansion survives only until the next inventory event, in BOTH
    // realms - and a pickup planned inside that window fails the insert
    // planner's cap check while the on-screen grid still shows the raised
    // cap. Substituting the count inside the hook makes the engine's own
    // re-stamps apply the override, which closes the window for good.
    // TU 2.02.00 verified (unique @ 0x1420801E0): prologue + bucket-loop head.
    // It is the only function in the image writing +0x16, +0x1A and +0x14 in
    // sequence; exactly 2 E8 callers image-wide (0x140b3f50d, 0x142a8e384).
    inline constexpr const char* kSig_InvSetExpandSlots =
        
        "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 20 48 8B 41 18 41 0F B7 F1 8B 49 20 48 8B FA";
    // TU <=2.01 setter (5-arg convention). 0 hits in TU 2.02.00.
    inline constexpr const char* kSig_InvSetExpandSlots_Legacy =
        "48 89 5C 24 ?? 56 48 83 EC 20 48 8B 41 ?? 48 8B F2 8B 49";
    // WARNING - DO NOT HOOK. The sig above used to be published as "TU 2.02
    // verified @ 0x143804870", but that hit is an UNRELATED function (its
    // prologue reads [rcx+0x48], it never writes +0x16/+0x1A/+0x14). Hooking
    // it installed a detour on the wrong target and left the real setter
    // unhooked - the actual root cause of the 2.02 "engine re-stamps vanilla"
    // symptom. Kept only as a reference/warning.
    inline constexpr const char* kSig_InvSetExpandSlots_Bad20202 =
        "48 89 5C 24 ?? 56 48 83 EC 20 48 8B 41 48 48 8B F2 48 8B D9";

    // The slot-row vector's REALLOCATOR (found live on 2.04.08, PE 1.0.0.3576;
    // entry 0x1404DCB20 on that image): void (vector* v, uint32 newCapacity).
    // Allocates newCapacity * slotStride, move-constructs every existing row
    // into the new block, destroys the old block, stores data ptr (+0x00) and
    // capacity (+0x0C). It never touches size (+0x08) - the push path bumps
    // that itself after placing the item. Used by GrowSlotArray so a raised
    // slot cap also grows the array the insert planner scans
    // (needed + used > min(cap, size) is the planner's full-check).
    // Anchor = the body window `mov r12d,1FEh ; imul ecx,r15d,0C8h ; add
    // r12,[rax]` (unique image-wide); the function entry is kOff_...AnchorIn
    // bytes before it.
    inline constexpr const char* kSig_InvSlotArrayRealloc =
        "41 BC FE 01 00 00 41 69 CF C8 00 00 00 4C 03 20";
    inline constexpr uintptr_t kOff_InvSlotArrayRealloc_AnchorIn = 0x47;
    // TU 2.07.01 native TrItemValue array allocator at entry 14054B790;
    // function+47 = allocator TLS / C8 stride anchor, unique1 at 14054B7D7.
    inline constexpr const char* kSig_InvSlotArrayRealloc_TU207 =
        "41 BC 0E 02 00 00 41 69 CF C8 00 00 00 4C 03 20";
    inline constexpr uintptr_t kOff_InvSlotArrayRealloc_TU207_AnchorIn = 0x47;
    // slot vector capacity (u32) lives right after the u16 size at +0x08.
    inline constexpr uintptr_t kOff_InvBucket_Capacity  = 0x0C; // u32

    // The FREE-SPACE GATE (IDB sub_1CE8F40) - the check that actually throws
    // "inventory full" on a world pickup, BEFORE the insert planner runs:
    // the server-side give-items transaction (sub_2566C90) calls
    //     free = f(holder, keyPtr, bucketType, &itemTypeId, subType)
    // and refuses with eErrNoInventorySlotNotExist when free <= 0. What it
    // computes (decompiled 2026-07-15):
    //   - bucket = holder bucket with +0x10 == bucketType (0 if none -> full!)
    //   - non-stackable item: free = (i16)cap(+0x14) - (i16)used(+0x12)
    //   - stackable item:     free = (stackMax - owned%stackMax) % stackMax
    //                              + stackMax * max(0, cap - used)
    // Consequences worth remembering: for a stackable item you own a PARTIAL
    // stack of, the first term alone passes the gate even when cap<=used -
    // while an item you own none of fails it. That asymmetry is what
    // "full inventory on SOME pickups" looks like from the outside. Both
    // reads are SIGNED 16-bit, so a cap past 0x7FFF goes negative and fails
    // everything (the menu's 9999 limit keeps us clear of that). This is
    // what confirmed kOff_InvBucket_UsedSlots (below) as the field the mod's
    // quantity editor was leaving stale - see its comment for the fix.
    //
    // 2026-09-13 (trinity-bangeggi): the gate is still NOT hooked and the
    // kSig_InvFreeSpace name is still a placeholder. Static hunts on the
    // current EXE (375MB, Sep 2026) found no unique byte shape: the pair
    // read is signed i16 per the decompile (movsx 0F BF), the only
    // movsx 0x12/0x14 pair in .idata is a float-convert UI function, and
    // the refusal error (eErrNoInventorySlotNotExist = lookup3 hash
    // 0xD2023F88 per XeTrinityz-reference) is resolved at runtime - the
    // immediate appears nowhere in the image. Instead the mod now (a)
    // logs the refusing bucket's used/cap/arr/occ from the reliably-hooked
    // insert planner (hkHolderInsert) and (b) keeps the gate inputs healthy
    // via RepairUsedSlots + the anti-shrink guards in ApplySlotCapToHolder
    // / StampExpandOverride. Verified live in this EXE: the setter sig
    // still resolves unique @ 0x1420801E0 and the setter's own code
    // confirms the bucket layout (type +0x10, used +0x12, cap +0x14,
    // +0x16, +0x1A) is unchanged.

    // Per-holder insert planner (IDB sub_1F850C0). Its 3rd arg (r8) is the
    // inventory CONTAINER; it fires for BOTH the client mirror container AND the
    // server-authority container on every add/reconcile. We hook it purely to
    // CAPTURE the server container (the one whose holder != the client walk
    // holder) - the durable global walk only reaches the client, and there is
    // no client->server pointer link (live-confirmed: midscan + linkscan both
    // empty). Editing a quantity in the client holder alone reverts because a
    // per-frame server reconcile overwrites it; writing the SAME slot in BOTH
    // holders makes the edit real, usable, and non-reverting (live-proven).
    // TU 2.01+ Per-holder insert planner (unique match @ 0x142A18960 in .data2)
    inline constexpr const char* kSig_InvHolderInsert =
        "48 89 5C 24 20 4C 89 44 24 18 48 89 54 24 10 48 89 4C 24 08 55 56 57 41 54 "
        "41 55 41 56 41 57 48 8D AC 24 20 FE FF FF 48 81 EC E0 02 00 00";

    // TU 2.00 Per-holder insert planner (unique match @ 0x142A18960)
    inline constexpr const char* kSig_InvHolderInsert_TU200 =
        "48 89 5C 24 20 4C 89 44 24 18 48 89 54 24 10 48 89 4C 24 08 55 56 57 41 54 "
        "41 55 41 56 41 57 48 8D AC 24 20 FE FF FF 48 81 EC E0 02 00 00";

    // Legacy (pre-2.00) Per-holder insert planner
    // OBSOLETE in TU 2.02.00 (0 hits in final scan; kept for reference).
    inline constexpr const char* kSig_InvHolderInsert_Legacy =
        "48 89 5C 24 ? 4C 89 44 24 ? 48 89 54 24 ? 48 89 4C 24 ? 55 56 57 41 54 "
        "41 55 41 56 41 57 48 8D AC 24 ? ? ? ? 48 81 EC F0 02 00 00";

    // Inventory transaction COMMIT (IDB sub_1CE1E70), called by the transaction
    // orchestrator sub_1CC15C0 as `commit(holder, &err, CONTAINER, ...)` - its
    // 3rd arg (r8) is the container. This is the capture point for the
    // SERVER-AUTHORITY container, and the reason is worth spelling out:
    //
    // Loading a save is itself a big inventory transaction, and it drives commit
    // for EVERY realm's container - the server ones FIRST, before the client
    // container object even exists. Live-proven (attach at the title screen,
    // load a save, touch nothing):
    //     0x..0f0200  (server arena)   <- 1st
    //     0x..0f0500  (server arena)   <- 2nd  } both getHolder() to the SAME holder
    //     0x..bf48ac0 (client)         <- 3rd, LAST
    // So the server holder is available seconds after load with no player action.
    // holderInsert (above) does NOT fire at load - it only fires on a real
    // add/drop/buy, which is why edits used to need a "calibration" pickup.
    //
    // Do NOT gate the capture on resolving the client container first: at the
    // moment the server containers go by, that resolve is guaranteed to fail
    // (its global/mid/container chain is not built yet) and the capture is lost.
    // Record every distinct container here, decide which is the server one later.
    //
    // There is NO durable pointer chain to the server container - exhaustively
    // ruled out (2026-07-15): not <=2 hops from either world root
    // (qword_6180C28 / qword_6180C78, which both lead only to the CLIENT actor),
    // no module-global points at it, and the handle-keyed actor registry
    // (sub_2D889E0, world+0x110) does not contain the player at all. It always
    // lands at arena+0xF0200 in a 16MB-aligned server arena, but nothing
    // reachable points at that arena. Capture-at-load is the route; this is it.
    // Unique byte signature.
    // TU 2.01+ Transaction Commit (unique match @ 0x142A9A260)
    inline constexpr const char* kSig_InvCommit =
        "48 89 5C 24 20 48 89 54 24 10 55 56 57 41 54 41 55 41 56 41 57 48 8D AC 24 D0 FC FF FF 48 81 EC";

    // Legacy (TU 2.00 and earlier) Transaction Commit
    // OBSOLETE in TU 2.02.00 (0 hits in final scan; kept for reference).
    inline constexpr const char* kSig_InvCommit_Legacy =
        "4C 89 44 24 ? 48 89 54 24 ? 48 89 4C 24 ? 55 53 56 57 41 54 41 55 41 56 "
        "41 57 48 8D 6C 24 ? 48 81 EC 48 01 00 00 4D 8B D0 48 8B D1";

    // Fallback container resolution (the hook above only captures the
    // container when the game happens to query an item count, which is NOT
    // guaranteed at load - live sessions showed it hit-or-miss). The durable
    // path starts at the core global singleton (IDB qword_6180C28):
    //   global -> +0x30 -> +0x50 = inventory container
    //   container -> +0x68 -> +0xB8 = item holder
    // (That holder walk is GetInventoryHolder's own main path - its decompile
    // reads [[container+0x68]+0xB8] after a container-type check; instead of
    // replicating the type check we validate the RESULT structurally, i.e.
    // the holder must expose a sane bucket array. Live-confirmed: this walk
    // resolves the same container the hook captures, from load, with no
    // transaction.)
    // The global is anchored by the travel-manager wrapper (IDB sub_5019D0),
    // whose body is `mov rax, cs:<global>; mov rdx,[rax+30h]; mov rdx,[rdx+50h]`
    // - the exact chain we walk. Unique match; the mov's RIP operand is at
    // match+0x15 (7-byte instruction).
    // TU 2.01+ InvCoreGlobal (IDB 0x14035C6F0): unique match.
    // Body: push rbx; sub rsp,20; mov rbx,[rcx+8]; mov rax, cs:<global>; mov rcx,[rax+30h]
    inline constexpr const char* kSig_InvCoreGlobal =
        "40 53 48 83 EC 20 48 8B 59 08 48 8B 05 ? ? ? ? 48 8B 48 30 48 8B 83 A0 00 00 00";
    inline constexpr uintptr_t kOff_InvCoreGlobal_Mov = 10; // mov rax, cs:<global> (offset 10)

    // Legacy (TU 2.00) InvCoreGlobal
    // OBSOLETE in TU 2.02.00 (0 hits in final scan; kept for reference).
    inline constexpr const char* kSig_InvCoreGlobal_Legacy =
        "48 89 54 24 ? 53 48 83 EC 30 48 8B DA C7 44 24 20 00 00 00 00 "
        "48 8B 05 ? ? ? ? 48 8B 50 30 48 8B 52 50 48 8B CB E8";
    inline constexpr uintptr_t kOff_InvCoreGlobal_Mov_Legacy = 0x15; // mov rax, cs:<global>
    inline constexpr uintptr_t kOff_Global_Mid        = 0x30; // global+0x30 -> mid
    inline constexpr uintptr_t kOff_Mid_Container     = 0x50; // mid+0x50 -> container
    inline constexpr uintptr_t kOff_Container_Sub     = 0x68; // container+0x68 -> sub-object
    inline constexpr uintptr_t kOff_Sub_Holder        = 0xB8; // sub+0xB8 = item holder

    // holder -> buckets -> 192-byte item slots.
    //
    // A bucket is not a "type group" - it IS one of the game's storages, and
    // bucket+0x10 says which (see kStr_InventoryInfoTable below). That is why
    // one walk of this holder yields your pack, your Private Storage, your
    // Wardrobe and the Bank all at once, and why a stack in the Bank and one in
    // your pack used to show up as two identical, unexplained rows.
    //
    // Proven by the engine's own bucket lookup (IDB sub_1CE1020), which routes
    // an item to a bucket by matching that field against the item's default
    // storage:
    //     v9 = *(u16*)(itemDef + 66);          // ItemInfo._defaultPushInventoryInfo
    //     for (bucket : holder+0x18 .. +0x20)  // same array we walk
    //         if (*(u16*)(bucket + 0x10) == v9) break;
    // (It can be overridden per item via sub_1CEB790 - which is how the same
    // item can live in the Bank as well as in your pack.)
    inline constexpr uintptr_t kOff_InvHolder_Buckets = 0x18; // ptr[]
    inline constexpr uintptr_t kOff_InvHolder_Count   = 0x20; // u32 bucket count
    inline constexpr uintptr_t kOff_InvBucket_Slots   = 0x00; // ptr[] (slot array)
    // The slot array is a vector: data at +0x00, SIZE at +0x08, capacity at
    // +0x0C. Proven by the push path (IDB sub_ED65670), which grows it on
    // demand - `if (size <= idx) { if (cap < idx) realloc; resize(idx); }`.
    // Size is large headroom (~1460), NOT the storage's slot cap: the cap is
    // kOff_InvBucket_MaxSlots below. It still matters, because the insert
    // planner scans min(cap, size) - see kOff_InvBucket_ExpandSlots.
    inline constexpr uintptr_t kOff_InvBucket_Count   = 0x08; // u16 slot-array SIZE
    inline constexpr uintptr_t kOff_InvBucket_Type    = 0x10; // u16 InventoryType (which storage)
    // The LIVE effective slot cap for this bucket/storage - found 2026-07-15
    // via the RTTI-vtable route (type descriptor ".?AVCommonVaryMaxExpand-
    // InventorySlotBuffProcessor@pa@@" -> COL -> vtable -> the buff-apply
    // slot), not a memory hunt: decompiling that class's apply handler
    // (sub_1C6AB50) shows it resolves the holder (sub_1CDD520, our own
    // kSig_InvGetHolder) then calls a chain that bottoms out in
    // sub_1F85E70(bucket, out, deltaI16) - which finds the bucket the SAME
    // way we do (matches bucket+0x10 == bucketType), clamps against the
    // InventoryInfo row's own _defaultSlotCount/_maxSlotCount (its own
    // +0x48/+0x4A reads - same offsets as kOff_InvDef_DefSlots/MaxSlots
    // above), and writes the result here. This is the number an "is this
    // storage full" check would read - NOT the array capacity at bucket+0x08
    // (that is fixed headroom, ~1460, unrelated to what the UI shows/enforces).
    inline constexpr uintptr_t kOff_InvBucket_MaxSlots = 0x14; // u16, LIVE cap - write target
    // Two accompanying accumulators the same function also updates (raw and
    // clamped running totals of every delta ever applied to this bucket) -
    // not needed for an absolute set, kept here for completeness/future use.
    inline constexpr uintptr_t kOff_InvBucket_DeltaRaw    = 0x16; // u16
    inline constexpr uintptr_t kOff_InvBucket_DeltaClamped = 0x18; // u16

    // How many slots of this storage are IN USE. Both bucket constructors
    // (IDB sub_1CE84A0 / sub_DEB14F0) zero it, and the free-space getter
    // (sub_1CE8F40) is literally `bucket+0x14 - bucket+0x12`; the insert
    // planner's full-check (sub_1F850C0) is
    //     needed + bucket[0x12] > min(bucket[0x14], slot-array size)
    // which is why the array size above still matters.
    //
    // It is an INCREMENTAL accumulator, never recomputed from a scan: the
    // push path does `used += ceil(newQty/stackMax) - ceil(oldQty/stackMax)`.
    // Two consequences worth knowing: picking up an item that stacks onto an
    // existing stack without crossing a slot boundary legitimately moves this
    // by ZERO (not a bug), and writing a slot's quantity directly - as the
    // quantity editor does - bypasses the only code that maintains this, so
    // it goes stale.
    //
    // And the stale case is not cosmetic (LIVE-CAUGHT 2026-07-15): loading a
    // save rebuilds every bucket by pushing each saved stack through that
    // ceil math, so one editor-made stack of 999999 against a vanilla
    // stackMax of 50 books 20000 "used" slots on the spot - a real bucket
    // read used=27445 with cap=2000, at which point the insert planner AND
    // the pickup free-space gate (kSig_InvFreeSpace) refuse everything:
    // "inventory full" beside a screen of empty slots, locked slots in the
    // grouped UI. Inventory::Tick's RepairUsedSlots heals it by clamping
    // this DOWN to physical occupancy (1 per occupied slot - identical to
    // the engine's own accounting in any state the engine produced itself,
    // since it splits stacks at stackMax). Clamp down only, never up, and
    // let the engine keep applying its own deltas on top.
    inline constexpr uintptr_t kOff_InvBucket_UsedSlots = 0x12; // u16, used count
    // The storage's EXPANSION count - the "extra slots you own" beyond the
    // InventoryInfo row's _defaultSlotCount, and the value that actually
    // drives the cap. kOff_InvBucket_MaxSlots is a DERIVED cache of it:
    //     bucket[0x14] = row._defaultSlotCount + bucket[0x1A]
    // recomputed by the engine's own setter (IDB sub_1CE8190, our
    // kSig_InvSetExpandSlots) - and separately as
    //     bucket[0x14] = clamp(row._defaultSlotCount + bucket[0x16],
    //                          row._maxSlotCount)
    // by the slot-expansion buff path (sub_1F85E70). So writing 0x14 alone
    // is poking a cache: any expansion sync or buff apply/expire recomputes
    // it from 0x1A/0x16 and reverts us. Set this instead (or better, call
    // the setter, which maintains 0x16 + 0x1A + 0x14 together).
    //
    // The game's own save/replication schema names it, which is how it was
    // identified - the deserialiser strings spell the record out:
    //     InventoryElementSaveData { _inventoryKey    : InventoryType
    //                                _varyExpandSlotCount : TInventorySlotNo
    //                                _itemList }
    // (Same technique as the ItemInfo/ItemGroupInfo field maps: the table
    // deserialisers name each C++ member.) Nothing else in the binary reads
    // or writes 0x1A - sub_1CE8190 is its sole accessor.
    inline constexpr uintptr_t kOff_InvBucket_ExpandSlots = 0x1A; // u16, _varyExpandSlotCount

    inline constexpr uintptr_t kInvSlot_Stride        = 0xC8; // 200-byte slots in TU 1.16+
    inline constexpr uintptr_t kOff_InvSlot_TypeId    = 0x08; // u16 item type id
    inline constexpr uintptr_t kOff_InvSlot_Quantity  = 0x10; // i64 quantity (edit here)
    inline constexpr uint16_t  kInvSlot_EmptyType     = 0xFFFF;

    // --- Creating an item from nothing (the add-item path) --------------------
    // A slot IS a TrItemValue (same 0xC0 stride), and the game's own recipe for
    // making one lives in the server reconcile (IDB sub_25568A0, 0x2556FA0..
    // 0x255717B) - it creates a stack from nothing using these primitives. We
    // replay it verbatim; every step below was live-validated 2026-07-15 (a real,
    // usable, persistent item that survives save/reload):
    //
    //   container = *(holder+8)                       // kOff_InvHolder_Container
    //   tag       = *(*(container+0x88)+1)            // object-type tag
    //   owner     = (tag & 0xF7) ? *(container+0xA0) : container
    //   alloc     = *(*(owner+0x68)+0x10)             // instance-id allocator
    //   ctor(itemVal, &typeId, qty)                   // kSig_TrItemValueCtor
    //   itemVal+0x0A = 0
    //   itemVal+0x00 = InterlockedIncrement64(alloc+0x20)   // THE unique id
    //   bucket = the holder bucket whose +0x10 == itemDef+66
    //   plan(bucket, &err, container, {itemVal,1,1}, 0, &out, 0, 0, 1)
    //   for each 216-byte placement p in out:
    //       commit(holder, &err, 0, p, *(u16*)(p+208))
    //   freePlacements(&out); dtor(itemVal)
    //
    // WHY EACH PIECE MATTERS (each was a separate failed attempt):
    //  * The PLAN alone mutates nothing - it deep-copies the bucket and emits
    //    placement records. Calling it and seeing err=0 means nothing. The
    //    COMMIT is what writes, via sub_ED65670 (the only function in the whole
    //    chain that touches the live slot array).
    //  * The unique instance id is not optional. An earlier design memcpy'd a
    //    template slot and stamped typeId+qty; the item had no id and it BRICKED
    //    A SAVE. Never fabricate a slot - always go through ctor + allocator.
    //  * The REALM must match the target holder (see kTls_RealmFlag): the ctor
    //    reaches sub_ED69660, which reads the client-only storage base
    //    qword_6180EB0 and forces it to 0 in the server realm, so a client-realm
    //    item is subtly different from a server-realm one.
    //  * BOTH holders must be written, each in its own realm, sharing ONE
    //    allocator id - the same rule the quantity editor already follows. The
    //    server->client reconcile syncs quantities but does NOT create slots, so
    //    a server-only add is invisible until a save/reload.
    //
    // Buffer note: the ctor does NOT write every byte of the 192 (+0x0C, +0x3A,
    // +0x54, +0x8A.. are left untouched). The game gets away with an
    // uninitialised stack buffer because it copy-constructs before the value
    // goes anywhere; we hand ours straight to the planner, so ZERO IT FIRST or
    // the holes reach the live slot (live-seen: garbage at +0x0C).

    // TU 2.04 native create-item sequence (the game's own ctor -> id -> plan ->
    // commit -> free recipe). One anchor proves and resolves all of its callees:
    //   plan(bucket, &err, container, &items, u16 0, &placements, 0, 0, 1)
    //   commit(holder, &err, placement, u16 placement[+0xD8])
    //   free(&placements); dtor(itemVal)
    inline constexpr const char* kSig_AddItemRecipe =
        "C6 44 24 40 01 C6 44 24 38 00 C6 44 24 30 00 48 8D 45 ?? 48 89 44 24 28 66 44 89 7C 24 20 "
        "4C 8D 4D ?? 4D 8B C4 48 8D 55 ?? 48 8B CB E8 ?? ?? ?? ?? 48 8B 5D ?? 8B 45 ?? 48 69 F0 E0 00 00 00 "
        "48 03 F3 48 3B DE 74 ?? 0F 1F 80 00 00 00 00 44 0F B7 8B D8 00 00 00 4C 8B C3 48 8D 55 ?? 49 8B CE "
        "E8 ?? ?? ?? ?? 48 81 C3 E0 00 00 00 48 3B DE 75 ?? 48 8D 4D ?? E8 ?? ?? ?? ?? 90 48 8D 4D ?? "
        "E8 ?? ?? ?? ?? 90 48 8D 8D ?? ?? ?? ?? E8 ?? ?? ?? ??";
    inline constexpr uintptr_t kOff_AddItemRecipe_Plan   = 44;
    inline constexpr uintptr_t kOff_AddItemRecipe_Commit = 96;
    inline constexpr uintptr_t kOff_AddItemRecipe_Free   = 117;
    inline constexpr uintptr_t kOff_AddItemRecipe_Dtor   = 140;
    // TU 2.07.01 / PE 4014 native item create recipe, unique1 at 142FA3A62.
    inline constexpr const char* kSig_AddItemRecipe_TU207 =
        "C6 44 24 40 01 C6 44 24 38 00 C6 44 24 30 00 48 8D 45 C8 48 89 44 24 28 "
        "66 44 89 74 24 20 4C 8D 4D D8 4D 8B C4 48 8D 55 20 48 8B CB E8 ?? ?? ?? ?? "
        "48 8B 75 C8 8B 45 D0 4C 69 F8 E0 00 00 00";
    // PE 4014 item table root: native ItemInfo resolver consumer.
    inline constexpr const char* kSig_ItemInfoGlobal_TU207 =
        "49 83 79 10 00 0F 8E ?? ?? ?? ?? 8B D3 48 8B 0D ?? ?? ?? ?? E8 ?? ?? ?? ?? "
        "48 8B 0D ?? ?? ?? ?? 48 85 C0 48 0F 45 C8 66 83 79 58 FF";
    inline constexpr uintptr_t kOff_ItemInfoGlobal_TU207_RipIn = 13;
    // PE 4014 InventoryInfo table root: native slot expansion setter.
    inline constexpr const char* kSig_InventoryInfoGlobal_TU207 =
        "48 8B 0D ?? ?? ?? ?? 66 89 73 1A E8 ?? ?? ?? ?? 48 8B 0D ?? ?? ?? ?? "
        "48 85 C0 48 8B 74 24 38 48 0F 45 C8 C7 07 00 00 00 00 0F B7 41 0E 66 03 43 1A";
    // PE 4014 ItemGroupInfo resolver and stringinfo icon reader load their own roots.
    inline constexpr const char* kSig_ItemGroupInfoGlobal_TU207 =
        "8B D5 48 8B 0D ?? ?? ?? ?? E8 ?? ?? ?? ?? 48 8B 15 ?? ?? ?? ?? "
        "48 85 C0 48 0F 45 D0 44 8B 42 50";
    inline constexpr uintptr_t kOff_ItemGroupInfoGlobal_TU207_RipIn = 2;
    inline constexpr const char* kSig_StringInfoGlobal_TU207 =
        "41 0F B7 96 EA 00 00 00 48 8B 0D ?? ?? ?? ?? E8 ?? ?? ?? ?? "
        "48 8B 0D ?? ?? ?? ?? 48 85 C0 48 0F 45 C8 39 19";
    inline constexpr uintptr_t kOff_StringInfoGlobal_TU207_RipIn = 8;
    inline constexpr const char* kSig_EquipBatch_TU207 =
        "48 89 5C 24 10 55 56 57 41 54 41 55 41 56 41 57 48 8D AC 24 ?? ?? ?? ?? "
        "B8 ?? ?? ?? ?? E8 ?? ?? ?? ?? 48 2B E0 4D 8B F8 4C 8B E2 48 8B F1 "
        "4C 8B 71 08 48 8D 45 30 48 89 45 20 33 C9 89 4D 28 C7 45 2C 02 00 00 00 "
        "48 8D 85 00 02 00 00 48 89 85 F0 01 00 00 89 8D F8 01 00 00 "
        "C7 85 FC 01 00 00 14 00 00 00 49 8B 19";
    inline constexpr const char* kSig_EquipEffectRefresh_TU207 =
        "48 89 54 24 10 55 53 56 57 41 54 41 55 41 56 41 57 48 8D AC 24 ?? ?? ?? ?? "
        "B8 ?? ?? ?? ?? E8 ?? ?? ?? ?? 48 2B E0 4C 8B E2 4C 8B F9 48 8B 41 08 "
        "48 8D 50 08 33 FF 48 85 C0 48 0F 44 D7 41 B0 01 48 8B 12 "
        "48 8D 4C 24 60 E8 ?? ?? ?? ?? 90 49 8B 47 08 48 8B 50 68 48 8B 42 20 "
        "0F B7 50 30";

    // PE4014 COL-free equipment classes: exact constructor-written vtables.
    // Resolve the LEA below, then require owner+68 -> component-set+38 backlink.
    inline constexpr const char* kSig_EquipClientCtor_TU207 =
        "48 8B CF E8 ?? ?? ?? ?? 90 48 8D 05 ?? ?? ?? ?? 48 89 07 "
        "48 89 9F F8 01 00 00 48 89 9F 00 02 00 00 48 89 9F 08 02 00 00 "
        "48 89 9F 10 02 00 00 C6 87 18 02 00 00 00";
    inline constexpr const char* kSig_EquipServerCtor_TU207 =
        "48 8B CF E8 ?? ?? ?? ?? 90 48 8D 05 ?? ?? ?? ?? 48 89 07 "
        "48 89 9F F8 01 00 00 89 9F 00 02 00 00 48 C7 87 04 02 00 00 FF FF FF FF "
        "48 89 9F 10 02 00 00 66 C7 87 18 02 00 00 00 00 "
        "48 89 9F 20 02 00 00 48 89 9F 28 02 00 00 EB ??";
    inline constexpr const char* kSig_EquipCommonCtor_TU207 =
        "45 31 C9 4C 89 49 08 66 44 89 49 10 44 88 49 12 "
        "48 8D 05 ?? ?? ?? ?? 48 89 01 B8 FF FF 00 00 66 89 41 28";
    inline constexpr uintptr_t kOff_EquipClientCtor_TU207_Lea = 9;
    inline constexpr uintptr_t kOff_EquipServerCtor_TU207_Lea = 9;
    inline constexpr uintptr_t kOff_EquipCommonCtor_TU207_Lea = 16;

    // PE4014 native name consumers resolve published authored-name registries.
    inline constexpr const char* kSig_CharacterAuthoredKeyConsumer =
        "48 8B 0E 48 89 4D 7F 33 C0 89 45 67 48 8D 55 67 E8 ?? ?? ?? ?? 84 C0 75 4A";
    inline constexpr const char* kSig_ItemAuthoredKeyConsumer =
        "48 8B 0D ?? ?? ?? ?? 48 8B 09 E8 ?? ?? ?? ?? 66 44 89 A5 70 02 00 00 "
        "8B 95 78 02 00 00";
    // Not unique: filter the decoded pointer/count roots against the typed registry.
    inline constexpr const char* kSig_AuthoredKeyDescriptorUnregister =
        "8B 05 ?? ?? ?? ?? 33 DB 85 C0 0F 84 7E 00 00 00 4C 8D 05 ?? ?? ?? ?? "
        "48 8B 15 ?? ?? ?? ?? 90 8B F3";
    // Filter by the base constructor's typed vtable AND registered callback.
    // The derived constructor overwrites that temporary base vtable before publication.
    inline constexpr const char* kSig_AuthoredKeyPublishedDescriptorCtor =
        "48 89 4C 24 08 53 48 83 EC 20 48 89 CB E8 ?? ?? ?? ?? 90 "
        "48 8D 05 ?? ?? ?? ?? 48 89 03 31 C9 48 89 8B 80 00 00 00";

    // PE4014 native travel contracts, each proven unique over the full image.
    inline constexpr const char* kSig_TravelToNode_TU207 =
        "48 89 5C 24 10 48 89 74 24 18 48 89 7C 24 20 48 89 4C 24 08 "
        "55 41 56 41 57 48 8D AC 24 60 FE FF FF 48 81 EC A0 02 00 00 "
        "41 8B F9 45 8B F0 8B F2 33 DB 48 8D 55 C0 E8 ?? ?? ?? ??";
    inline constexpr const char* kSig_SceneTableCall_TU207 =
        "8B D6 48 8B 0D ?? ?? ?? ?? E8 ?? ?? ?? ?? 48 8B 15 ?? ?? ?? ?? "
        "48 85 C0 48 0F 45 D0 4B 8D 0C 76 48 C1 E1 06 48 03 4A 50";
    inline constexpr const char* kSig_LevelNameTableCall_TU207 =
        "48 8B 0D ?? ?? ?? ?? 8B D3 E8 ?? ?? ?? ?? 48 8B 35 ?? ?? ?? ?? "
        "48 85 C0 48 0F 45 F0";
    inline constexpr const char* kSig_EngineStringHash_TU207 =
        "48 89 5C 24 08 48 89 74 24 10 48 89 7C 24 18 8D 9A CD 1D BA DE "
        "48 8B FA 44 8B CB 44 8B DB F6 C1 03 0F 85 ?? ?? ?? ??";
    inline constexpr const char* kSig_NodeTransform_TU207 =
        "48 81 EC 18 01 00 00 C5 FA 10 0D ?? ?? ?? ?? 4C 8B C9 4C 8B C2 "
        "48 83 C1 70 E8 ?? ?? ?? ?? 84 C0 74 ?? C4 C1 7C 10 41 48 "
        "C4 C1 7B 10 49 68";
    inline constexpr uintptr_t kOff_SceneDesc_NodeCount_TU207 = 0x58;
    inline constexpr uintptr_t kOff_SceneDesc_NodeArray_TU207 = 0x50;
    inline constexpr uintptr_t kOff_SceneDesc_IsBlocked_TU207 = 0x08;
    inline constexpr uintptr_t kOff_SceneDesc_UseTeleport_TU207 = 0x0C;
    inline constexpr uintptr_t kNode_Stride_TU207 = 0xC0;
    inline constexpr uintptr_t kOff_Node_AliasName_TU207 = 0x20;
    inline constexpr uintptr_t kOff_Node_LevelName_TU207 = 0x18;
    inline constexpr uintptr_t kOff_NodeTransform_Position_TU207 = 0x1C;
    inline constexpr uintptr_t kOff_SceneTable_KeyBucketCount_TU207 = 0x58;
    inline constexpr uintptr_t kOff_SceneTable_KeySize_TU207 = 0x5C;
    inline constexpr uintptr_t kOff_SceneTable_KeyBuckets_TU207 = 0x68;
    inline constexpr uintptr_t kOff_SceneTable_KeyEntries_TU207 = 0x70;
    inline constexpr uintptr_t kOff_LvlEntry_Name_TU207 = 0x08;
    inline constexpr uintptr_t kOff_LvlEntry_Box_TU207 = 0x10;
    inline constexpr uintptr_t kOff_LvlEntry_IsSector_TU207 = 0x2C;

    // Typed TU207 item recipe call offsets relative to its entry anchor.
    inline constexpr uintptr_t kOff_AddItemRecipe207_Plan = 0x2C;
    inline constexpr uintptr_t kOff_AddItemRecipe207_Commit = 0xEE;
    inline constexpr uintptr_t kOff_AddItemRecipe207_Flag = 0xD7;
    inline constexpr uintptr_t kOff_AddItemRecipe207_Bucket = 0x68;
    inline constexpr uintptr_t kOff_AddItemRecipe207_Free = 0xAE;
    inline constexpr uintptr_t kOff_AddItemRecipe207_Dtor = 0xC5;
    // TrItemValue ctor (TU 2.01 verified @ 0x14234F210): void f(itemVal, u16* typeId, i64 qty).
    // Self-contained - fills subtype/durability/flags/sub-lists from the item
    inline constexpr const char* kSig_TrItemValueCtor =
        
        "48 89 5C 24 18 48 89 4C 24 08 55 56 57 41 54 41 55 41 56 41 57 48 8B EC 48 83 EC 70 4C 8B FA 4C 8B F1 48 C7 01 FF FF FF FF 0F B7 02 66 89 41 08";
    inline constexpr const char* kSig_TrItemValueCtor_TU207 =
        "48 89 5C 24 18 48 89 4C 24 08 55 56 57 41 54 41 55 41 56 41 57 "
        "48 8B EC 48 81 EC 80 00 00 00 4C 8B FA 4C 8B F1 48 C7 01 FF FF FF FF "
        "0F B7 02 66 89 41 08";

    // Legacy (TU 1.14 - 1.18.02) TrItemValue ctor
    // OBSOLETE in TU 2.02.00 (0 hits in final scan; kept for reference).
    inline constexpr const char* kSig_TrItemValueCtor_Legacy =
        "48 89 5C 24 ? 48 89 4C 24 ? 55 56 57 41 54 41 55 41 56 41 57 48 8B EC "
        "48 83 EC 60 4C 8B EA 48 8B F1 48 C7 01 FF FF FF FF 0F B7 02 66 89 41 08";
    // Per-placement COMMIT (IDB sub_1CE1020):
    //     void* f(holder, int* outErr, void* unused, void* placement, u16 slotIdx)
    // Re-finds the bucket from the item's own def (+66) and calls sub_ED65670,
    // which validates the item may live in that storage, copies it into an empty
    // slot (or merges onto an existing stack) and maintains the used-slot count.
    // 3rd arg is a genuine don't-care: it only supplies the high bits of a
    // scratch whose low word is immediately overwritten with the typeId.
    // TU 2.01+ Per-placement COMMIT (unique match @ 0x14207A2C0)
    inline constexpr const char* kSig_InvCommitPlacement =
        "48 89 5C 24 10 55 56 57 41 54 41 55 41 56 41 57 48 8D AC 24 C0 F3 FF FF 48 81 EC 40 0D 00 00";

    // Legacy (TU 2.00 and earlier) Per-placement COMMIT
    // OBSOLETE in TU 2.02.00 (0 hits in final scan; kept for reference).
    inline constexpr const char* kSig_InvCommitPlacement_Legacy =
        "48 89 5C 24 ? 4C 89 44 24 ? 55 56 57 48 83 EC 30 41 0F B7 59";
    // Free the planner's placement vector. The pre-1.17 build reached the
    // cleanup target through a 5-byte jmp thunk; 1.17 recompiles the target but
    // keeps the same vector ABI: [vec+0] data, [vec+8] count, [vec+10h] inline
    // storage sentinel, with 0xD8-byte placement records. The 1.17 target first
    // destroys [data, data + count*0xD8), then releases the backing allocation.
    // Re-derived against CrimsonDesert.exe SHA256
    // A1DFC0329E177240A978EE4CC3D331E5DDD1903D1055787816199C559E16857C.
    // The signature was unique in that build; Inventory::Install also re-checks
    // uniqueness before enabling Add Item.
    inline constexpr const char* kSig_InvFreePlacements =
        "48 89 4C 24 08 53 48 83 EC 20 48 8B D9 48 8B 09 8B 43 08 "
        "48 69 D0 D8 00 00 00 48 03 D1 E8 ? ? ? ? 90 48 8B 0B "
        "48 8D 43 10 48 3B C8";
    // TrItemValue dtor (IDB sub_ED6DF40, via thunk sub_1F88270). Destroys the
    // sub-objects the ctor allocated; does NOT free the buffer itself.
    // TU 2.02.00 status: EMPTY - the 2.00 dtor form is not byte-identical in this
    // build, and its generic prologue ("40 53 48 83 EC 20 ...") alone matches 419
    // sites image-wide, so it cannot be used without a caller-side anchor no
    // consumer currently provides. The 1.x form gives 0 hits. inventory.cpp
    // safely skips the dtor when null (inventory.cpp:4412 guards on oItemValueDtor),
    // so leaving this empty keeps only the crash-cleanup path inert.
    inline constexpr const char* kSig_TrItemValueDtor = "";

    inline constexpr uintptr_t kOff_InvHolder_Container = 0x08; // holder+8 -> container
    // ItemInfo._defaultPushInventoryInfo - which storage this item goes to by
    // default. The commit re-reads it, but we need it to pick the bucket too.
    // Working 0.13.2 ASI FUN_180012840 reads the holder bucket type from
    // itemDef+0x418 before selecting the matching client/server bucket.
    inline constexpr uintptr_t kOff_ItemDef_BucketType  = 0x240; // u16, TU 1.17-1.18.02
    // TU 2.00+ (PE rev >= 2625): moved to 0x428 — confirmed from binary:
    // InvHolderInsert (VA 0x142091150) reads def+0x428 then compares with bucket+0x10,
    // InvCommitPlacement (VA 0x141DF9CF0) same pattern. 225 binary hits at 0x428 vs 1 at 0x418.
    // BucketForItem() in inventory.cpp uses GetGameVersion().revision >= 2625 ? 0x428 : 0x418.
    //
    // ? The inventory CONTAINER *is* the player CHARACTER object - the very same
    // "owner" the player/god-mode code resolves. Live-confirmed 2026-07-15: the
    // container's type tag (kOff_Owner_TypeDesc -> +1) reads 1 = SelfPlayer, and
    // its possessor round-trips exactly as kOff_Owner_Possessor/
    // kOff_Possessor_Pawn describe. So the inventory and player systems are the
    // same object graph, and those constants are reused here rather than
    // redefined - see their comment above for why the round-trip is the true
    // single source of truth.
    //
    // What is new: each REALM has its OWN player character (client and server
    // hold different characters, with different possessors), and BOTH round-trip
    // - each is the live character of its own realm. That is precisely what the
    // add path needs, since it must find the live store on each side.
    //
    // It also means the round-trip is the only way to tell the live store from
    // the insert planner's short-lived DEEP COPIES of it: a copy carries the
    // original's possessor pointer, and a possessor can only point back at one
    // character. Copies mirror the player's contents ~99% and match on bucket
    // count and type tag, so nothing else rejects them - and they are freed,
    // so mistaking one for the real store means faulting on a dead holder.
    inline constexpr uintptr_t kOff_Sub_IdAllocator = 0x10; // (owner+0x68)+0x10 -> id allocator
    inline constexpr uintptr_t kOff_IdAlloc_Counter = 0x20; // i64, InterlockedIncrement64 target

    // Working 0.13.2 ASI FUN_180012540 clears 0x108 bytes before invoking the
    // 1.17 TrItemValue constructor. This working object is larger than the
    // live inventory-slot stride and must not be truncated to 0xC0.
    inline constexpr uintptr_t kItemVal_Size        = 0x108;
    inline constexpr uintptr_t kOff_ItemVal_InstanceId = 0x00; // i64 (-1 out of the ctor)
    inline constexpr uintptr_t kOff_ItemVal_Subtype    = 0x0A; // u16 (reconcile zeroes it)
    // Crimson Desert 1.17 working transaction ABI, recovered from the
    // known-good Trinity 0.13.2 ASI: records are 0xE0 bytes and the slot
    // index consumed by CommitPlacement is the u16 at +0xD8.
    inline constexpr uintptr_t kPlacement_Stride       = 0xE0;
    inline constexpr uintptr_t kOff_Placement_SlotIdx  = 0xD8; // u16

    // --- The client/server realm flag ----------------------------------------
    // The engine runs two realms in one process and selects between them with a
    // per-thread flag, inlined everywhere as:
    //     root = qword_6180F60; if (*(u8*)(TLS+498)) root = qword_6180F68;
    // where TLS = *(NtCurrentTeb()->ThreadLocalStoragePointer).
    // Item construction is realm-sensitive through it (see the add-item note
    // above), so building an item for the server holder means flipping this for
    // the duration and restoring it afterwards - leaving a game thread in the
    // wrong realm would corrupt whatever it touches next.
    //
    // Get the TEB via NtQueryInformationThread(ThreadBasicInformation): a plain
    // exported ntdll call. Do NOT hand-roll a `mov rax, gs:[30h]` stub - that
    // was tried and fails (bogus TEB, then an access violation on the second
    // call, almost certainly CFG rejecting an indirect call into our own page).
    inline constexpr uintptr_t kOff_Teb_TlsPointer = 0x58; // TEB.ThreadLocalStoragePointer
    // TU 2.04 (PE rev >= 3400) splits the realm into two TLS bytes, seen side by
    // side in the item paths: 0x1EB selects the client/server globals and 0x1FE
    // the matching allocator. A server thread has both set, so flip both.
    inline constexpr uintptr_t kTls_RealmGlobals_TU204 = 0x1EB; // u8
    inline constexpr uintptr_t kTls_RealmHeap_TU204    = 0x1FE; // u8
    // TU 2.07.01 / PE 4014: both selectors move by 0x10 (native ctor/dispatcher).
    inline constexpr uintptr_t kTls_RealmGlobals_TU207 = 0x1FB; // u8
    inline constexpr uintptr_t kTls_RealmHeap_TU207    = 0x20E; // u8
    inline constexpr uintptr_t kTls_RealmFlag_TU201 = 509; // u8: 0 = client, 1 = server (TU 2.01+ PE rev >= 2760, 0x1FD)
    inline constexpr uintptr_t kTls_RealmFlag       = 498; // u8: 0 = client, 1 = server (TU 2.00 / legacy, 0x1F2)

    // Item-info table (typeId -> item definition -> item key string, for names).
    // Its resolver is one of ~121 identical 16-bit-key table-resolver clones, so
    // - like the fast-travel/area-name tables above - it is located by string-
    // anchoring on its unique table name "iteminfo": find the string, find the
    // `lea r8,[rip+str]` that passes it, scan back to the clone prologue, and
    // read its RIP-relative `mov rbx, cs:<table global>`. The clone prologue
    // here differs from kSig_TableResolverPrologue only in loading a 16-bit key
    // (0F B7 39) instead of 32-bit (8B 39); the mov-global sits at +0x15.
    //   table +0x08 u32  count (typeId bound)
    //   table +0x58 ptr  def[]      (def = *(table+0x58 + 8*typeId))
    //   def   +0x08 ptr -> string object whose first qword is the key char*
    inline constexpr const char* kStr_ItemInfoTable = "iteminfo";
    inline constexpr uintptr_t kOff_ItemResolver_MovGlobal = 0x15;
    inline constexpr uintptr_t kOff_ItemTable_Count = 0x08; // u32
    // Working 0.13.2 ASI FUN_180014390 reads this pointer at +0x58 in 1.17.
    inline constexpr uintptr_t kOff_ItemTable_Defs  = 0x58; // ptr[]
    inline constexpr uintptr_t kOff_ItemDef_Key     = 0x00; // ptr -> string obj

    // --- Storages: what each bucket IS ---------------------------------------
    // "InventoryInfo" is the table describing every storage in the game - one
    // row per InventoryType, and bucket+0x10 (above) is that row's _key. Its
    // rows are what let the menu name a storage without hardcoding anything.
    // The 20 storages, by engine key (the game registers exactly these):
    //     Money, Character (your pack), PearlUser, PearlCharacter, Quest,
    //     PetAndVehicle, Wagon, CampWareHouse, WareHouse, Bank, CampStraw,
    //     BirdFeed, Recovery, Housing_Dresser, Housing_Refrigerator,
    //     Housing_Symbol, Housing_Collecting, Housing_GatheredMaterials, Kuku,
    //     InvisibleInventory
    // Which key maps to which NUMBER is deliberately not recorded here: the
    // order those statics are declared in is NOT the enum value (live rows come
    // back in an order that contradicts it), and nothing needs to know - we read
    // the number off the bucket and let the table say what it is. Do not
    // reintroduce a hardcoded ordinal list; it would be guesswork.
    //
    // It is another 16-bit-key resolver clone (IDB sub_516050, 176-byte rows,
    // row loader sub_517460, deserializer sub_1171F30) and shares the table
    // layout above (+0x08 count, +0x50 def[]), so DefForRow walks it unchanged.
    //
    // The ONE difference that matters: this clone loads its table-name string
    // INDIRECTLY - `mov r8, cs:<slot>` where the slot holds a char* to
    // "Inventory" - rather than `lea r8, "iteminfo"`, because that name is a
    // shared/interned string. Same clone shape otherwise (the name load sits at
    // fn+0x4E either way), so the only change needed was to let the table hunt
    // follow the extra indirection. Verified unique: exactly one site in the
    // image both loads this name pointer AND has the clone prologue above it;
    // the only other site is the table loader, which the prologue check already
    // rejects - the same discriminator "iteminfo" relies on.
    inline constexpr const char* kStr_InventoryInfoTable = "Inventory";
    // TU 2.02.00 re-verified: MULTI by design (25786 raw hits image-wide) - a
    // generic 7-byte mov r8, cs:[rip+..]. Used ONLY through FindPatternIf +
    // IsTableRef anchor-hunt ("Inventory" name string, inventory.cpp:2229); the
    // surviving Inventory site has its prologue at d=0x59. Do not pin.
    inline constexpr const char* kSig_MovR8Rip = "4C 8B 05 ?? ?? ?? ??";
    //
    // InventoryInfo fields we consume (field->offset recovered from the
    // deserializer's own per-field error strings, exactly as for ItemInfo):
    inline constexpr uintptr_t kOff_InvDef_Key      = 0x00; // _stringKey -> "WareHouse"
    // _InventoryNameUIText is the game's own label, but it is NOT unique: several
    // rows share "Inventory", because in the game's own screens the surrounding
    // UI says which one you are looking at (the warehouse has both a "focus
    // Inventory" and a "focus WareHouse" pane). A flat list has to qualify the
    // repeats itself - see the storage naming in inventory.cpp.
    inline constexpr uintptr_t kOff_InvDef_Name     = 0x68; // _InventoryNameUIText (loc-string)
    // LIVE-PROVEN 2026-11-12 on PE 3576 (game running, RPM row dump):
    // row+0x10 = _defaultSlotCount (Character=50, WareHouse=240, Quest=300),
    // row+0x14 = _maxSlotCount (240/300/1000...). The 3446-era layout json
    // (0x48/0x4A) is DEAD on 2.04.08 - those bytes are a pointer there, and
    // reading them as slots produced cap=5088 garbage written to buckets every
    // tick. If the "used / default" footer ever disagrees again, probe the row
    // live (scratch/live_rowdump.py) instead of trusting a static json.
    inline constexpr uintptr_t kOff_InvDef_DefSlots = 0x10; // u16 _defaultSlotCount
    inline constexpr uintptr_t kOff_InvDef_MaxSlots = 0x14; // u16 _maxSlotCount
    // _InventoryNameUIText is built by the SAME builder as ItemInfo._itemName
    // (IDB sub_FF6460), so the localised-name walk below reads it verbatim.
    inline constexpr uintptr_t kOff_InvDef_DefaultSlots_TU207 = 0x0E;
    inline constexpr uintptr_t kOff_InvDef_MaxSlots_TU207 = 0x12; // u16
    inline constexpr uintptr_t kOff_ItemDef_DefaultStorage_TU207 = 0x248; // two u16 values
    inline constexpr uintptr_t kOff_ItemDef_DefaultStorageSecondary_TU207 = 0x24A; // u16, not byte
    inline constexpr uintptr_t kOff_ItemDef_ApplyMaxStackCap_TU207 = 0x32; // u8 bool
    inline constexpr uintptr_t kOff_ItemDef_Tier_TU207 = 0x3A; // u8
    inline constexpr uintptr_t kOff_ItemDef_Icons_TU207 = 0x110; // vector of 32-byte elements
    inline constexpr uintptr_t kOff_ItemDef_Groups_TU207 = 0x1F8; // vector of u16 row indices
    inline constexpr uintptr_t kOff_ItemDef_Cooltime_TU207 = 0x1E0; // optional pointer to three i64 values
    inline constexpr uintptr_t kOff_ItemDef_RespawnTimeSeconds_TU207 = 0x228; // i64
    inline constexpr uintptr_t kOff_GrpDef_Order_TU207 = 0x0E; // u16
    inline constexpr uintptr_t kOff_GrpDef_Icon_TU207 = 0x10; // u16 row index

    // --- Item taxonomy: the inventory's REAL category tree -------------------
    // Every "*info" table row is built by a GENERATED deserializer whose
    // per-field failure message names the C++ member it was reading, e.g.
    //   "ItemGroupInfo? _groupName? ?????? ????."
    //     ( = "failed to read ItemGroupInfo's _groupName" )
    // Walking that deserializer's disassembly and pairing each field read with
    // the error string in its failure block recovers the field->offset map
    // EXACTLY - no guessing. (IDB: ItemInfo = sub_1177130, 1016-byte row;
    // ItemGroupInfo = sub_11782F0, 120-byte row.) This is a general technique
    // for this binary; reuse it for any table.
    //
    // ItemInfo fields we consume (offsets into the def resolved above):
    inline constexpr uintptr_t kOff_ItemDef_Name   = 0x90;  // _itemName (loc-string struct)
    inline constexpr uintptr_t kOff_ItemDef_Groups = 0x1F0; // _itemGroupInfoList (vector)
    inline constexpr uintptr_t kOff_ItemDef_Tier   = 0x39; // u8 _itemTier (rarity 0..5)
    // _maxStackCount / _applyMaxStackCap: the per-item stack cap. Most rows
    // already carry 999999 (an effectively-unlimited default) - the cap that
    // actually bites for outliers (equipment, key items, some consumables) is
    // whatever _applyMaxStackCap gates. Inventory::SetAllMaxStackSizes forces
    // both to one uniform value/enabled across every row in one pass.
    inline constexpr uintptr_t kOff_ItemDef_MaxStackCount    = 0x10;  // i64
    inline constexpr uintptr_t kOff_ItemDef_ApplyMaxStackCap = 0x31; // u8 bool
    //
    // "ItemGroupInfo" (note the capitals - it is NOT lowercase like "iteminfo")
    // is the inventory's category tree, and it is what the UI actually shows.
    // Its resolver is another 16-bit-key clone, byte-identical in prologue to
    // the iteminfo one, so the same string-anchor finds it and the table layout
    // is shared (+0x08 count, +0x50 def[]). ItemInfo._itemGroupInfoList holds
    // ROW INDICES into it - that is the item -> category link.
    //   grpDef +0x08 ptr _stringKey ("ItemGroup_SubCategory_Equip_Weapon_Range")
    //   grpDef +0x18     _groupName  <- LOCALISED display text ("Ranged Weapon")
    //   grpDef +0x38 vec _itemGroupInfoList (child groups)
    //   grpDef +0x48 vec _itemInfoList
    //   grpDef +0x68 u16 _orderIndex
    //   grpDef +0x6C u16 _iconPath
    //   grpDef +0x6E u8  _isShowCategoryString
    //
    // _orderIndex alone encodes the whole hierarchy (live-verified across a
    // real inventory - every item resolves to exactly this shape):
    //     1..5    the top tabs      (Equipment, Food, Materials, Documents, Others)
    //     1300..8900 on a decade base = the sub-category the game displays
    //                (1500 "Two-Handed Weapon", 1600 "Ranged Weapon",
    //                 5100 "Elixir", 6600 "Crafting and Refinement Material",
    //                 7000 "Currency", 7800 "Projectile", 8300 "Enhanced Kuku Pot")
    //     base+n  leaf groups, which always sort INSIDE their own sub-category
    //             (1509 "Two-Handed Sword" < 1600 "Ranged Weapon")
    //     65535   internal semantic groups ("Material_Alchemy_HP_Main_Tier2")
    //             that must never be displayed - the sentinel is what tells
    //             display rows apart from bookkeeping rows.
    // So: drop 65535, take <=5 as the tab (OPTIONAL - e.g. Lubricant/Cogwheel
    // have no tab, only Currency), and the smallest remaining order is the
    // category. Nothing about this is hardcoded, and it tracks game updates.
    inline constexpr const char* kStr_ItemGroupInfoTable = "ItemGroupInfo";
    inline constexpr uintptr_t kOff_GrpDef_Name    = 0x18; // loc-string struct
    inline constexpr uintptr_t kOff_GrpDef_Order   = 0x10; // u16 _orderIndex
    inline constexpr uint16_t  kGrpOrder_Internal  = 0xFFFF; // never displayed
    inline constexpr uint16_t  kGrpOrder_MaxTopTab = 5;      // 1..5 = top tabs
    // Engine vector shape shared by the *List fields above.
    inline constexpr uintptr_t kOff_Vec_Data  = 0x00; // T*
    inline constexpr uintptr_t kOff_Vec_Count = 0x08; // u32

    // --- Icons: the game's own sprite names, for items AND categories --------
    // ItemInfo._itemIconList (+0x90) is the same vector shape, over 32-byte
    // ItemIconData rows (deserializer sub_1196CB0, fields named by its error
    // strings exactly as above):
    //     +0x00 u16 _iconPath      +0x02 u16 _highlightIconPath
    //     +0x04 u8  _checkExistSealedData
    //     +0x08 vec _gimmickStateList      +0x18 u8 _checkUsable
    // _iconPath is NOT text - it is a u16 ROW INDEX into the `stringinfo`
    // table. (Its field reader, sub_1187F20, maps the on-disk u32 key to a row
    // index through the table's key map at +0x60; the u16 it leaves behind is
    // that row.) ItemGroupInfo._iconPath (+0x6C) goes through the SAME reader,
    // so a category's icon is the identical walk - which is why one code path
    // serves both.
    //
    // stringinfo is another 16-bit-key resolver clone (IDB sub_304590, row
    // loader sub_3069F0), byte-identical in prologue, so the shared table
    // layout (+0x08 count, +0x50 def[]) and the same string-anchor find it:
    //     +0x00 u32 _key    +0x08 _stringKey (EMPTY on the icon rows)
    //     +0x10 u8  _isBlocked
    //     +0x18     _buffer   <- the payload: the icon sprite name
    // The sprite name lowercased + ".dds" is the icon's file in pak chunk 0012
    // under ui/texture/icon. Live-verified: item 6476 "Righteous Verdict" ->
    // "ItemIcon_Prefab_cd_phm_02_sword_0039" -> itemicon_prefab_cd_phm_02_sword_0039.dds,
    // and category "Two-Handed Weapon" -> "ItemIcon_ItemGroup_twohand_weapon"
    // -> itemicon_itemgroup_twohand_weapon.dds (71 such category icons ship).
    // Note the strings' casing is inconsistent in the data ("itemIcon_...",
    // "ItemIcon_...") - lowercase before using one as a file name.
    //
    // The resolver has a lazy row-load path, but every row an item points at is
    // already populated at load (live-checked: 38 of 38 items, zero nulls), so
    // this stays a pure pointer walk and never calls into the game.
    inline constexpr const char* kStr_StringInfoTable = "stringinfo";
    inline constexpr uintptr_t kOff_StrDef_Buffer  = 0x10; // ptr -> string obj
    inline constexpr uintptr_t kOff_ItemDef_Icons  = 0x108; // _itemIconList (vector)
    inline constexpr uintptr_t kOff_IconData_Path  = 0x00; // u16 -> stringinfo row
    inline constexpr uintptr_t kOff_GrpDef_Icon    = 0x12; // u16 -> stringinfo row
    inline constexpr uint16_t  kIconPath_None      = 0xFFFF;

    // PE4014 No Bounty: native forgiveness (payPrice=false), and the
    // authority crime producer's pre-registration boolean. No static prices.
    inline constexpr const char* kSig_BountyClear4014 =
        "48 89 5C 24 18 48 89 54 24 10 48 89 4C 24 08 55 56 57 41 54 41 55 41 56 41 57 48 8D 6C 24 E1 48 81 EC E0 00 00 00 45 0F B6 F1 41 0F B7 F0";
    inline constexpr const char* kSig_BountyClearCaller4014 =
        "48 83 EC 38 48 8B 42 10 48 8D 54 24 48 45 0F B6 48 22 45 0F B7 40 20 48 8B 48 68 48 8B 89 20 01 00 00 E8 ?? ?? ?? ??";
    inline constexpr const char* kSig_BountyServerType4014 =
        "48 8D 05 ?? ?? ?? ?? 48 89 07 EB 03 48 8B FB 48 89 5D 58 48 8B C3 48 85 FF 48 0F 45 C7 48 89 45 58 4C 8D 4D 58 41 B8 24 00 00 00 48 8D 55 50 48 8B CE E8 ?? ?? ?? ??";
    inline constexpr const char* kSig_BountyFaction4014 =
        "80 79 18 02 0F B6 FA 48 8B D9 75 52 0F B7 51 28 48 8B 0D ?? ?? ?? ?? E8 ?? ?? ?? ?? 4C 8B 05 ?? ?? ?? ?? 48 85 C0 8B 4B 38 4C 0F 45 C0 48 8B 43 30";
    inline constexpr const char* kSig_BountyRegister4014 =
        "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 41 54 41 55 41 56 41 57 48 83 EC 70 4D 8B E1 4D 8B F0 48 8B FA 48 8B D9 33 F6";
    inline constexpr const char* kSig_BountyRegisterCaller4014 =
        "48 8B 85 60 03 00 00 48 89 44 24 28 0F B6 85 58 03 00 00 88 44 24 20 4C 8B 8D 50 03 00 00 4D 8B C5 49 8B D7 48 8B CE E8 ?? ?? ?? ?? 84 C0 0F 84 ?? ?? ?? ??";
    // PE 4090 verified unique @ 0x14E3822B0: ServerBountyComponent::vtable+0x140 tick.
    // Runs on the genuine server thread (TLS+0x1FB == 1, TLS+0x260 != NULL) with no locks held,
    // allowing g_clearBounty4014 to publish PacketA16 cleanly to clear client Wanted HUD and guards.
    inline constexpr const char* kSig_BountyServerTick4014 =
        "48 89 5C 24 08 57 48 83 EC 40 48 89 CB E8 ?? ?? ?? ?? 84 C0 74 5B 48 8B 4B 08 48 8D";

    // --- Wanted level & Bounty (WantedInfo table & Crime Evaluator hook) ----
    // _increasePrice is how much a crime adds to your bounty (WantedInfo+0x18).
    inline constexpr const char* kStr_WantedInfoTable = "WantedInfo";
    inline constexpr uintptr_t kOff_WantedDef_IncreasePrice = 0x10; // i64
    inline constexpr uintptr_t kOff_WantedDef_IsBlocked     = 0x0A; // u8
    inline constexpr uint32_t  kWantedRows_Max = 4096;

    // Legacy read-only aggregate: RCX component, RDX uint64 cutoff, BYTE result.
    inline constexpr const char* kSig_EvaluateCrimeWantedState =
        "48 89 5C 24 08 48 8B 41 40 45 33 D2 8B 49 48 48 8B DA 4C 6B D9 38 41 B0 07";

    // REMOVED (v1.4.5): kSig_RegisterCrimeEvent was misidentified.
    // The function at CrimsonDesert.exe+0x1E4F170 receives a 64-bit C-string
    // pointer in RDX (crime name), not a uint32_t crimeId. Hooking it with
    // the wrong signature caused pointer truncation and crash at 0x1E4F217.
    // This function is called during ordinary world loading, so suppressing
    // it crashes the game even with No Bounty OFF. No Bounty feature works
    // via kSig_EvaluateCrimeWantedState alone.
    //
    // inline constexpr const char* kSig_RegisterCrimeEvent =
    //     "48 89 5C 24 10 55 56 57 41 54 41 55 41 56 41 57 48 8D 6C 24 D9 48 81 EC C0 00 00 00 4D 8B F0";

    // --- Category icons the game ships but never names ------------------------
    // A handful of displayed categories have NO usable _iconPath: the sprite
    // name they would need is simply absent from `stringinfo`, so no row can
    // point at it. "Packaged Trade Goods" is one - stringinfo carries
    // "ItemIcon_ItemGroup_trade" but nothing for trade_packed - yet
    // itemicon_itemgroup_trade_packed.dds IS in pak chunk 0012 all the same.
    // The art exists; only the data link is missing.
    //
    // We load icons from the pak BY FILE NAME and never touch stringinfo, so we
    // can name the file ourselves. The group's _stringKey gives it away, because
    // the two follow one convention:
    //     ItemGroup_SubCategory_trade_Packed -> ItemIcon_ItemGroup_trade_Packed
    //                                        -> itemicon_itemgroup_trade_packed.dds
    // Checked against the shipped data: of the 50 SubCategory rows, 43 derive to
    // a .dds that exists. That is a rule, not a coincidence - and a derived name
    // that happens to miss just draws blank, exactly as the row does today.
    inline constexpr uintptr_t   kOff_GrpDef_Key      = 0x00; // ptr -> string obj
    inline constexpr const char* kGrpKey_SubCatPrefix = "ItemGroup_SubCategory_";
    inline constexpr const char* kIconPrefix_ItemGroup = "ItemIcon_ItemGroup_";
    // Last resort, for a category we can name no icon for at all - chiefly our
    // synthetic "Uncategorised" bucket, which is not a game row and so has no
    // key to derive from. This is the game's own "unknown category" art, and it
    // ships. It pairs with the "Uncategorised" label fallback: a row that falls
    // back on one falls back on the other.
    inline constexpr const char* kIcon_Uncategorised  = "ItemIcon_ItemGroup_special_unknown";

    // --- Localised display names (real in-game text) -------------------------
    // ItemInfo._itemName is a 32-byte localised-string struct; its first qword
    // is a "provider" object whose vtable slot 3 is the text getter. That getter
    // (IDB sub_FF6430) is only a bounds-checked pointer walk, so we replicate it
    // as guarded reads instead of calling into the game from the render thread:
    //     off  = *(u32*)(provider + 0x10);          // 0xFFFFFFFF until interned
    //     blob = *(void**)(locMgr + 0x08);          // +0x00 data, +0x08 u32 size
    //     name = off < size ? *(char**)blob + off : "";
    // The bounds check is what makes this safe: an unresolved (-1) offset can
    // only ever yield "", never a wild pointer. The blob is a ~9.8MB interned
    // char pool holding the CURRENT language's text, which is why this beats a
    // baked-in name table (the community one this replaced had gone stale - it
    // mapped Money_Copper to "Silver"; the game says "Copper").
    // Anchored on the getter itself: 0x22 bytes, unique, and its
    // `mov rax, cs:<locMgr>` sits at +0x03 (7-byte instruction).
    // 1.17.00/1.18.x note: this getter was recompiled across updates.
    // Localisation is optional; inventory falls back to prettified engine keys.
    inline constexpr const char* kSig_LocStringGet =
        "8B 41 18 48 8B 0D ? ? ? ? 3B 41 60 72 08 "
        "48 8D 05 ? ? ? ? C3 48 03 41 58 C3";
    // OBSOLETE in TU 2.02.00 (0 hits in final scan; kept for reference).
    inline constexpr const char* kSig_LocStringGet_Alt1 =
        "8B 51 10 48 8B 05 ?? ?? ?? ?? 48 8B 48 08";
    // OBSOLETE in TU 2.02.00 (0 hits in final scan; kept for reference).
    inline constexpr const char* kSig_LocStringGet_Alt2 =
        "48 8B 05 ?? ?? ?? ?? 48 8B 48 08 3B 51 08";
    // OBSOLETE in TU 2.02.00 (0 hits in final scan; kept for reference).
    inline constexpr const char* kSig_LocStringGet_Legacy =
        "8B 41 10 48 8B 05 ?? ?? ?? ?? 48 8B 48 08";
    inline constexpr uintptr_t kOff_LocGet_MovGlobal = 0x03; // mov rax, cs:<locMgr>
    inline constexpr uintptr_t kOff_LocProv_Offset   = 0x18; // u32 offset into blob
    inline constexpr uintptr_t kOff_LocMgr_Blob      = 0x58; // ptr -> blob
    inline constexpr uintptr_t kOff_LocBlob_Data     = 0x00; // char*
    inline constexpr uintptr_t kOff_LocBlob_Size     = 0x08; // u32 used bytes

    // --- World: Game Speed (fixed-timestep override) ------------------------
    // The engine's per-frame timing update (IDB sub_8FBD80) measures the real
    // frame delta, applies UI/pause/native-timescale factors, and stores the
    // master delta the whole simulation (animation, physics, AI, ability
    // timers) advances by. Its tail carries a FIXED-TIMESTEP override, used by
    // the game's own video/demo capture so recorded frames are smooth and
    // deterministic regardless of render rate:
    //     if (byte_606B9CE == 1)                 // enable flag
    //         frameDelta = dword_615A4F0;        // forced seconds-per-frame
    // Capture start (IDB sub_34B35D0) sets dword_615A4F0 = 1.0f/targetFps
    // (default 60 -> 0.0166667) and flips the flag on; capture stop
    // (sub_34B3950 / sub_3635600) clears it. Nothing in the frame loop clears
    // the flag, so writing it ourselves sticks (live-confirmed by the user).
    //
    // Repurposed as Game Speed: forcing a larger delta advances more sim-time
    // per frame (faster); a smaller one is slow-motion. We drive the multiplier
    // relative to the engine's own 60 FPS reference (dword_615A4F0 = mult/60).
    //
    // Both globals are BSS (zero in the static dump), so they are located by a
    // signature over the override block and resolved from its RIP operands:
    //   match+2 : disp32 of `cmp cs:byte_606B9CE, 1`  (flag; next instr +7)
    //   match+37: `vmovss xmm0, cs:dword_615A4F0`     (value; 8-byte instr)
    // IDB match at 0x8FC348. Unique block.
    // TU 2.07.01 direct entry, unique @ 0x140C8A8D0; appMgr+68 -> delta+6C/scaled+68.
    inline constexpr const char* kSig_FrameTimerBody_TU207 =
        "48 8B C4 48 89 58 10 48 89 68 18 48 89 70 20 57 41 54 41 55 41 56 41 57 "
        "48 81 EC C0 01 00 00 C5 F8 29 70 C8";
    inline constexpr const char* kSig_FrameTimerBody =
        "48 8B C4 48 89 58 10 48 89 68 18 56 57 41 54 41 56 41 57 48 81 EC B0 01 00 00 C5 F8 29 70";

    // Legacy (TU 2.00 and earlier) body scan
    // OBSOLETE in TU 2.02.00 (0 hits in final scan; kept for reference).
    inline constexpr const char* kSig_FrameTimerBody_Legacy =
        "48 8B F9 48 8B 41 60 C5 FA 10 40 64 C5 FA 11 40 60";
    inline constexpr uintptr_t kOff_TimeStruct_Delta       = 0x64; // f32: Frame Delta (seconds)
    inline constexpr uintptr_t kOff_TimeStruct_ScaledDelta = 0x68; // f32: Scaled Frame Delta (seconds)

    // --- Time of Day: the master field clock (World feature, world.cpp) -------
    // The REAL day/night clock is two BSS globals (client / server realm), each
    // a 32-byte struct of int32s. The per-frame sun/sky update reads them (IDB
    // sub_1CA3890 -> sub_871360) and writes them (IDB sub_8719B0 / sub_1D44970).
    // Everything else about time-of-day is downstream: the "TimeOfDayManager"
    // and its +0x3D0 "currentTimeOfDay" float are a RENDER MIRROR that nothing
    // reads back (writing it is a no-op, live-confirmed), and the engine
    // timeScale is a GLOBAL sim scale that freezes the whole world - both were
    // dead ends. These two globals are the source of truth; writing them moves
    // the clock and the change sticks and keeps flowing (live-verified).
    //
    // Struct layout (from the h/m/s reconstruction math in sub_871360, and
    // live-confirmed 2026-07-20: read day=42 hour=13 min=46 sec=39 matched the
    // in-game clock exactly):
    //   +0x00 i32 day    +0x04 i32 hour    +0x08 i32 minute    +0x0C i32 second
    //
    // Located by a unique signature over sub_1CA3890's realm-select read: the
    // TLS realm probe `mov edx, 1F2h` (498 = the client/server selector byte)
    // followed by the two `vmovups ymm0, cs:<global>` (server if TLS[498], else
    // client). The two RIP operands resolve to the server and client globals.
    inline constexpr const char* kSig_FieldTimeRealm =
        "BA ?? 01 00 00 48 8B 08 0F B6 04 0A 84 C0 74 0A "
        "C5 FC 10 05 ?? ?? ?? ?? EB 08 C5 FC 10 05 ?? ?? ?? ??";
    // Within the match: server `vmovups` at +0x10, client `vmovups` at +0x1A;
    // each is 8 bytes (4-byte opcode C5 FC 10 05 + 4-byte disp at its tail).
    inline constexpr uintptr_t kOff_FieldTime_ServerVmovups = 0x10;
    inline constexpr uintptr_t kOff_FieldTime_ClientVmovups = 0x1A;
    inline constexpr int       kLen_FieldTime_Vmovups       = 8;
    // Time struct fields (int32 each).
    inline constexpr uintptr_t kOff_FieldTime_Day  = 0x00;
    inline constexpr uintptr_t kOff_FieldTime_Hour = 0x04;
    inline constexpr uintptr_t kOff_FieldTime_Min  = 0x08;
    inline constexpr uintptr_t kOff_FieldTime_Sec  = 0x0C;

    // --- Time of Day: FREEZE via the field-time tick -------------------------
    // sub_871360 is the per-frame FieldTime tick. Its very first act is
    //   [mgr+0x2C] += frameDeltaSeconds   (a float accumulator)
    // and EVERYTHING downstream advances from it: the reconstruction that
    // rewrites the two realm clock globals above (every game tick, via
    // sub_8719B0) and the sun/sky sync. So freezing the clock is simply forcing
    // that delta to 0 while frozen - the accumulator holds, the globals stop
    // being rewritten, the sun stops, and NOTHING else is touched (physics, AI
    // and combat advance on their own deltas).
    //
    // This supersedes the old pin-the-globals-every-frame freeze, which lost a
    // race against this very function: it rewrites the globals every game tick
    // from its accumulator, so a per-frame pin from another thread never held.
    //
    // The tick is __fastcall(rcx=mgr, xmm1=delta, xmm2=unused); the delta is a
    // single float in xmm1, so the detour prototype declares `float delta` to
    // land on xmm1 and zeroes it. Signature = the ABI-fixed prologue plus the
    // distinctive accumulator add `vaddss xmm0, xmm1, [rcx+2Ch]`
    // (make_signature_for_function, unique in this build).
    // TU 2.01+ FieldTimeTick (unique match @ 0x1409BC623)
    inline constexpr const char* kSig_FieldTimeTick =
        
        "48 89 5C 24 08 48 89 74 24 10 48 89 7C 24 18 4C 89 74 24 20 55 48 8B EC 48 83 EC 70 48 8B F9 C5 F2 58 41 2C";

    // Legacy (TU 2.00 and earlier) FieldTimeTick
    // OBSOLETE in TU 2.02.00 (0 hits in final scan; kept for reference).
    inline constexpr const char* kSig_FieldTimeTick_Legacy =
        "48 89 5C 24 ?? 48 89 74 24 ?? 48 89 7C 24 ?? 55 41 56 41 57 48 8B EC "
        "48 83 EC 70 48 8B F9 C5 F2 58 41 2C";

    // --- Time of Day: FREEZE the visible SUN via the RENDER manager ----------
    // The numeric field clock above is only half the story. The visible
    // day/night (sun/moon/sky) is driven by the RENDER "TimeOfDay" manager's
    // currentTimeOfDay float, which advances on its OWN per-frame accumulator -
    // so freezing the field-time tick stops the numeric clock but the SUN
    // keeps moving (the long-standing "Freeze only freezes the clock" bug).
    //
    // The engine's own debug commands PROVE this is the right layer:
    // PearlAbyssEngine.Debug.TimeOfDayForward / Backward / *x2 (handlers
    // sub_2F616F0 / sub_2F61690 / sub_2F617B0 / sub_2F61750) all call the
    // manager's AdvanceTime (vtable +0x130) to move the sun, and the engine
    // console's /settimeofdaylowerlimit + /settimeofdayupperlimit (handlers
    // sub_31FB810 / sub_31FB860) clamp currentTimeOfDay into [lower,upper].
    // So the reliable sun freeze = force lower == upper == the captured hour
    // every tick; the engine pins the sun to it while real time keeps flowing.
    // Restored to the originals on disable/unload.
    //
    // Runtime chain (current build, re-RE'd 2026-07-21):
    //   engine  = *qword_648F688
    //   manager = *(engine + 0x2F8)   (engine vtable slot 8 getter sub_36341F0
    //                                  = `return *(engine + 0x2F8)`)
    //   manager+0x3D0 f32 currentTimeOfDay (hours 0..24)
    //   manager+0x3D4 f32 lowerLimit
    //   manager+0x3D8 f32 upperLimit
    //
    // qword_648F688 is BSS (runtime-populated by the engine-console registrar
    // sub_31FAB10). Anchored on its one-time init store, guarded by the
    // dword_648F680 == -1 check that precedes it:
    //   cmp cs:dword_648F680, -1 ; jnz ; mov cs:qword_648F688, rbx ; mov cs:.., rdi
    // The engine global = RIP target of that first `mov cs:<g>, rbx` store.
    inline constexpr const char* kSig_TodEngineGlobal =
        "83 3D ?? ?? ?? ?? FF 75 ?? 48 89 1D ?? ?? ?? ?? 48 89 3D ?? ?? ?? ?? "
        "44 89";
    inline constexpr uintptr_t kOff_TodEngineGlobal_Mov = 9; // the `48 89 1D <disp32>`
    inline constexpr int       kLen_TodEngineGlobal_Mov = 7; // 3-byte opcode + disp32
    inline constexpr uintptr_t kOff_Tod_Manager     = 0x2F8; // engine -> render manager
    inline constexpr uintptr_t kOff_Tod_CurrentHour = 0x3B8; // f32 hours 0..24
    inline constexpr uintptr_t kOff_Tod_LowerLimit  = 0x3BC; // f32 clamp lower
    inline constexpr uintptr_t kOff_Tod_UpperLimit  = 0x3C0; // f32 clamp upper

    // --- Weather & Atmosphere (world.cpp) ------------------------------------
    // Dynamic AOB patterns for weather intensity hooks in TU 1.18.00+:
    inline constexpr const char* kSig_WeatherRain =
        
        "48 8B 51 60 4C 8B D1 48 85 D2 B9 48 00 00 00 48 8D 42 20 48 0F 44 C1 41 80 7A 31 00 4C 8B 08 4D 8D 81 70 01 00 00";

    inline constexpr const char* kSig_WeatherSnow =
        
        "48 8B 51 60 4C 8B D1 48 85 D2 B9 48 00 00 00 48 8D 42 20 48 0F 44 C1 41 80 7A 31 00 4C 8B 08 4D 8D 81 6C 01 00 00";

    inline constexpr const char* kSig_WeatherDust =
        
        "48 8B 41 60 41 B8 48 00 00 00 48 85 C0 41 B9 60 01 00 00 48 8D 50 20 B8 D4 01 00 00 49 0F 44 D0";
    // TU 2.07.01: weather source moved +60 -> +38, selector into [+30]+29.
    // Unique native entries: rain 1442EFA60, snow 1442EFB10, dust 1442EFBC0.
    inline constexpr const char* kSig_WeatherRain_TU207 =
        "48 8B 51 38 4C 8B D1 48 85 D2 B9 48 00 00 00 48 8D 42 20 48 0F 44 C1 "
        "4C 8B 08 49 8B 42 30 4D 8D 81 70 01 00 00 80 78 29 00 74 12";
    inline constexpr const char* kSig_WeatherSnow_TU207 =
        "48 8B 51 38 4C 8B D1 48 85 D2 B9 48 00 00 00 48 8D 42 20 48 0F 44 C1 "
        "4C 8B 08 49 8B 42 30 4D 8D 81 6C 01 00 00 80 78 29 00 74 12";
    inline constexpr const char* kSig_WeatherDust_TU207 =
        "48 8B 41 38 41 B8 48 00 00 00 48 85 C0 41 B9 60 01 00 00 48 8D 50 20 "
        "B8 D4 01 00 00 49 0F 44 D0 4C 8B 02 4D 85 C0 49 8D 90 AC 01 00 00";

    // TU 2.01+ WindPack (unique match @ 0x143CC9B10)
    inline constexpr const char* kSig_WindPack =
        "48 89 5C 24 08 57 48 83 EC 20 48 8B 01 48 8B D9 48 85 C0 48 8B FA B9 40 00 00 00 4C 8D 40 18 4C 0F 44 C1";

    // Legacy (TU 2.00 and earlier) WindPack
    // OBSOLETE in TU 2.02.00 (0 hits in final scan; kept for reference).
    inline constexpr const char* kSig_WindPack_Legacy =
        "48 89 5C 24 08 57 48 83 EC 30 48 8B 01 48 8B D9 48 85 C0 48 8B FA B9 40 00 00 00 4C 8D 40 18 4C 0F 44 C1";

    // Safe EnvManager resolution and cloud/atmosphere nodes.
    // TU 2.02.00 verified (unique @ 0x14340CA3B):
    //     mov rcx, [rip+disp]      ; g_env (0x146B52FF0)
    //     mov rax, [rcx]           ; vtable
    //     call qword ptr [rax+0x60] ; virtual slot moved 0x40 -> 0x60 in 2.02
    //     mov rcx, [rax+0xEE0]     ; member UNCHANGED from TU 1.18-2.01
    //     mov rax, [rcx+0x90]      ; trailing deref pins this isolated site
    // All 16 equivalent mov rcx,[rip] / call [rax+0x60] / mov rcx,[rax+0xEE0]
    // runs in the 2.02 build resolve to the SAME global 0x146B52FF0, so even
    // if the trailing pin drifts, the rip-resolve stays correct.
    // Old (TU 1.18-2.01, FAIL on 2.02):
    //     "48 8B 0D ?? ?? ?? ?? 48 8B 01 FF 50 40 48 8B D7 48 8B 88 E0 0E 00 00"
    inline constexpr const char* kSig_EnvManager =
        
        "48 8B 0D ?? ?? ?? ?? 48 8B 01 FF 50 60 48 8B 88 70 0F 00 00 48 8B 81 90 00 00 00";
    // TU 2.07.01 @ 140F1E610: same virtual +60 / entity+F70, new pinned caller.
    // RIP target 146FBDA88; weather-field id +100 distinguishes this site.
    inline constexpr const char* kSig_EnvManager_TU207 =
        "48 8B 0D ?? ?? ?? ?? 48 8B 01 FF 50 60 8B 93 00 01 00 00 C5 F8 28 D6 "
        "48 8B 88 70 0F 00 00 E8 ?? ?? ?? ??";
    inline constexpr uintptr_t kOff_EnvManager_Mov = 3;
    inline constexpr int       kLen_EnvManager_Mov = 7;

    namespace CN {
        inline constexpr ptrdiff_t FOG_A           = 0x134;
        inline constexpr ptrdiff_t DUST_BASE       = 0x138;
        inline constexpr ptrdiff_t CLOUD_TOP       = 0x13C;
        inline constexpr ptrdiff_t CLOUD_THICK     = 0x140;
        inline constexpr ptrdiff_t CLOUD_BASE      = 0x144;
        inline constexpr ptrdiff_t DUST_WIND_SCALE = 0x15C;
        inline constexpr ptrdiff_t DUST_THRESH     = 0x1A0;
        inline constexpr ptrdiff_t STORM_THRESH    = 0x1A4;
        inline constexpr ptrdiff_t FOG_B           = 0x1A8;
        inline constexpr ptrdiff_t DUST_ADD        = 0x1AC;
    }

    namespace WN {
        inline constexpr ptrdiff_t DIR_X          = 0x18;
        inline constexpr ptrdiff_t DIR_Z          = 0x1C;
        inline constexpr ptrdiff_t TURB_DENS      = 0x60;
        inline constexpr ptrdiff_t TURB_SCALE     = 0x64;
        inline constexpr ptrdiff_t TURB_LIFT      = 0x68;
        inline constexpr ptrdiff_t SPEED          = 0x88;
        inline constexpr ptrdiff_t GUST           = 0x9C;
        inline constexpr ptrdiff_t CLOUD_SCROLL_X = 0xD0;
        inline constexpr ptrdiff_t CLOUD_SCROLL_Z = 0xD4;
    }

    // --- Armor dye / material / repair-condition (dye.cpp) -------------------
    // The dyehouse system, fully RE'd 2026-07-17 from the server's own dye
    // transaction (IDB sub_257C330 - it logs "sql->dyeItem"):
    //
    // An item's dye state is a vector of 16-byte "dye records" ON THE ITEM
    // VALUE ITSELF - the same 192-byte TrItemValue the inventory code already
    // edits (which is why dye survives unequip/re-equip and saves: it is item
    // state, persisted to the save DB by that transaction). Record layout
    // (field roles derived from this build's own record copier, IDB
    // sub_D20110):
    //     +0  u32  color-group key (dyecolorgroupinfo._key; the dyehouse UI's
    //              color family). The renderer reads the RGB verbatim - this
    //              key just records WHICH palette the color came from - but
    //              write a real one so the game's own dye UI stays coherent.
    //     +4  u16  material template 1..10 into partprefabdyetexturepalleteinfo
    //              (cloth/leather/metal texture variants); 0xFFFF = the item's
    //              natural material.
    //     +6  u8   channel ("mod" 0..11) - WHICH colorable zone of the mesh.
    //              An item defines up to 12 (partprefabdyeslotinfo); records
    //              are keyed by this byte, one per channel.
    //     +7  u8 r, +8 u8 g, +9 u8 b, +10 0xFF
    //     +11 u8   repair condition: 0 = pristine .. 0x7F = fully weathered
    //              (0xFF = legacy "no override", renders pristine)
    //     +13 u8   0x04 on channels 0 and 3 in natural records (mirrored for
    //              shape fidelity; the engine accepts records without it)
    //
    // The vector lives at itemVal+0x70 (data) / +0x78 (u32 count), capped at
    // 12 records; the engine upserts by channel byte. The same TrItemValue
    // shape (with a u16 slot tag appended at +0xC0, stride 0xC8) is what the
    // equip component keeps per equipped slot in its table at comp+0x88 -
    // walking that table IS "what am I wearing right now".
    //
    // HOW WE APPLY: the client's own dye-ack handler (IDB sub_7D9C50) - what
    // runs when the dyehouse server transaction acks (message 2440) - takes
    // (equipComponent, int* err, batchBlob) and does everything: upserts the
    // records into the equipped entry, live-updates the rendered materials
    // per channel (sub_7DA640 set / sub_7DB870 clear - no mesh teardown, no
    // re-equip), propagates to linked parts, and kicks the HUD refresh. We
    // build the blob and call it - the game's own code path end to end.
    // Server-side validation of the record is NONE (the wire handler
    // sub_24588D0 passes arbitrary RGB through), so free-color dyeing works.
    //
    // The batch blob is 10 blocks x 196 bytes: u16 slotTag (0xFFFF = block
    // unused), u16 pad, then 12 x 16-byte records. Records whose channel byte
    // has the high bit set (we use 0xFF) are skipped; an all-zero record with
    // material 0xFFFF and repair 0xFF means CLEAR that channel.
    //
    // PERSISTENCE: worn equipment is NOT in any inventory holder, so there is
    // no inventory item to mirror dye onto - the equip table IS the item's
    // home while it is worn. Proven by the equip path (IDB sub_7D7470): when a
    // slot is vacated it PUTS THE OLD ITEM BACK into a bucket
    // (sub_1CE2600 -> sub_F4B8F50, "copy item value into bucket slot, or add
    // to the stack there"), which would duplicate the item if equipping had
    // left it in the bag. The entry carries the item whole - the item-value
    // copy (sub_F4DAD00) copies the dye vector (+0x70/+0x78) with it, which is
    // also why dye survives an unequip.
    //
    // So the durable target is the SERVER realm's equip component, not a
    // holder. sub_7D9C50 renders, and we only ever call it on the client's
    // component; the server's entry is written as plain data with the engine's
    // own upsert primitive (sub_1F8CB40: find record by channel, overwrite,
    // else append via sub_D20110 if count < 12) - no render calls on a server
    // actor. The append can ALLOCATE, so that write runs with the realm flag
    // flipped (kTls_RealmFlag), exactly like the add-item path.
    //
    // (An earlier design searched both holders by instance id and always came
    // up empty - live-confirmed 2026-07-17, every slot: "no client-side item
    // with instance id 1001675". The visual apply was fine; the item was never
    // there to find.)
    //
    // The dyehouse's own server transaction (sub_257C330) addresses items by
    // (storageType, slotIndex) via sub_1CE3CB0 - i.e. it dyes an item sitting
    // in a bucket, then broadcasts the result, which is the ack we call
    // directly. That path is no use to us for worn gear, for the reason above.

    // The equip component of a character: *(*(actor + 0x68) + 0x38). The
    // engine's own route - the dye-ack dispatcher (IDB sub_9BDF30) resolves
    // the broadcast's actor and calls the applier with
    // `*(*(actor + 104) + 56)`, and BatchEquip reaches the same object from
    // the other side (`*(*(comp+8) + 104) + 56`). comp+0x08 is the owning
    // actor, which makes the walk self-validating: resolve the component from
    // an actor, then require it to point back.
    //
    // This is what lets us reach BOTH realms without waiting on a hook: the
    // character actor IS what inventory.cpp calls a container (its holder walk
    // *(*(actor+0x68)+0xB8) is sub_1CDE460 verbatim), and that file already
    // resolves the client's by global walk and the server's from the commit
    // hook's capture list. A hooked component is whichever realm happened to
    // fire, and only re-fires when the player changes gear.
    inline constexpr uintptr_t kOff_Sub_EquipComp = 0x38; // (actor+0x68)+0x38
    inline constexpr uintptr_t kOff_EquipComp_Owner = 0x08; // -> the actor

    // The equip-batch function (IDB sub_7C98D0, "BatchEquip"): its rcx is the
    // component whose +0x88 table drives everything above.
    // Hooked as a FALLBACK capture path for the walk above (and as the signal
    // that a gear change happened). Fires on every player equip change
    // including the initial load-in dress-up. Signature = full
    // prologue through the arg shuffle (mov r15,r8; mov r12,rdx; mov r14,rcx;
    // mov r13,[rcx+8]); stack/frame immediates wildcarded. Unique.
    // TU 2.01+ EquipBatch (sub_142B474B0): unique match.
    inline constexpr const char* kSig_EquipBatch =
        "48 89 5C 24 10 55 56 57 41 54 41 55 41 56 41 57 48 8D 6C 24 D9 48 81 EC ?? 00 00 00 4D 8B F8 4C 8B E2 48 8B D9 4C 8B 69 08";

    // TU 2.01+ EquipBatch (sub_142B474B0) wildcarded prologue (matches even if hooked by MinHook or other detours)
    inline constexpr const char* kSig_EquipBatch_Hooked =
        "?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? 48 8D 6C 24 D9 48 81 EC ?? 00 00 00 4D 8B F8 4C 8B E2 48 8B D9 4C 8B 69 08";

    // Legacy (TU 2.00) EquipBatch
    // OBSOLETE in TU 2.02.00 (0 hits in final scan; kept for reference).
    inline constexpr const char* kSig_EquipBatch_TU200 =
        "48 89 5C 24 10 55 56 57 41 54 41 55 41 56 41 57 "
        "48 8D AC 24 ? ? ? ? B8 ? ? ? ? "
        "E8 ? ? ? ? 48 2B E0 4D 8B E0 4C 8B EA 4C 8B F1 4C 8B 79 08";

    // Legacy (TU 1.14 - 1.16) EquipBatch
    // OBSOLETE in TU 2.02.00 (0 hits in final scan; kept for reference).
    inline constexpr const char* kSig_EquipBatch_Legacy =
        "48 89 5C 24 10 55 56 57 41 54 41 55 41 56 41 57 "
        "48 8D AC 24 ? ? ? ? B8 ? ? ? ? "
        "E8 ? ? ? ? 48 2B E0 4D 8B F8 4C 8B E2 4C 8B F1 4C 8B 69 08";

    // The client dye-ack applier (IDB sub_7D9C50):
    //     int* f(void* equipComponent, int* outErr, void* batch1960)
    // Called directly with our crafted batch. Signature = prologue + the
    // literal 0x120 frame + arg shuffle (mov r12,r8; mov rsi,rdx). If a patch
    // resizes the frame, re-find via xrefs to the dye upsert (kSig_DyeUpsert)
    // The per-slot equipped dye applier (sub_142B3FE00 / TU 2.01; TU 2.02 verified
    // @ 0x142B41E60 — ABI SWAPPED in 2.02: disasm shows arg3 is a SIGNED int
    // (test/jle = integer semantics) and arg4 the record pointer, i.e.
    //     TU 2.01: void f(void* comp, uint16_t slotTag, const uint8_t rec[16], int channel)
    //     TU 2.02: void f(void* comp, uint16_t slotTag, int channel, const uint8_t* rec)
    // Works universally for ALL equipped components (Player characters AND Mounts/Vehicles).
    inline constexpr const char* kSig_DyeApplySlot =
        "48 89 5C 24 18 4C 89 4C 24 20 66 89 54 24 10 55 56 57 41 54 41 55 41 56 41 57 48 83 EC 30 4D 8B";
    // OBSOLETE in TU 2.02.00 (0 hits in final scan; kept for reference).
    inline constexpr const char* kSig_DyeApplySlot_Legacy =
        "48 83 EC 30 41 0F B7 D9 48 8B FA 48 8B E9 48 8B 41 08 48 8D 50 08 45 33 FF";

    // The client dye-ack applier (sub_140915B80 / TU 2.01 verified):
    //     int* f(void* equipComponent, int* outErr, void* batch1960)
    // Called directly with our crafted batch. Checks possessor and triggers GPU material update.
    inline constexpr const char* kSig_DyeApplyBatch =
        "4C 89 44 24 18 48 89 54 24 10 55 53 56 57 41 54 41 55 41 56 41 57 48 8B EC 48 83 EC 68 49 8B F0";

    // Legacy (TU 2.00) client dye-ack applier
    inline constexpr const char* kSig_DyeApplyBatch_TU200 =
        "4C 89 4C 24 20 4C 89 44 24 18 48 89 54 24 10 55 53 56 57 41 54 41 55 41 56 41 57 "
        "48 8D AC 24 58 EE FF FF";

    // Legacy (TU 1.14 - 1.16) client dye-ack applier
    // OBSOLETE in TU 2.02.00 (0 hits in final scan; kept for reference).
    inline constexpr const char* kSig_DyeApplyBatch_Legacy =
        "48 89 5C 24 ? 48 89 54 24 ? 55 56 57 41 54 41 55 41 56 41 57 "
        "48 8D 6C 24 ? 48 81 EC 20 01 00 00 4D 8B E0 48 8B F2";

    // The dye-record upsert primitive (IDB sub_1F8CB40):
    //     void f(void* itemVal, const uint8_t record[16])
    // Finds the record whose +6 channel matches, overwrites it; else appends
    // (growing the vector in the CALLING THREAD'S REALM) while count < 12.
    // Used for the inventory-instance mirror. The `49 C1 E0 04` is the
    // 16-byte record stride (shl r8,4) - semantic, keep literal.
    // TU 2.01+ DyeUpsert (sub_1423542D0) - 100% unique match
    inline constexpr const char* kSig_DyeUpsert =
        "48 8B 41 78 4C 8D 49 78 45 8B 51 08 41 8B CA 48 C1 E1 04";

    // Legacy (TU 2.00) DyeUpsert
    inline constexpr const char* kSig_DyeUpsert_Legacy =
        "48 89 5C 24 18 48 89 6C 24 20 56 57 41 54 41 56 41 57 48 83 EC 30 4C 8B 51 78";

    // Legacy (TU 1.14 - 1.16) DyeUpsert
    // OBSOLETE in TU 2.02.00 (0 hits in final scan; kept for reference).
    inline constexpr const char* kSig_DyeUpsert_TU116 =
        "48 8B 41 ? 4C 8B D1 44 8B 41 ? 49 C1 E0 04";

    // --- WHY DyeApplyBatch SILENTLY NO-OPS ON COMPANIONS (RE 2026-08-25) ------
    // Disassembly of sub_814BD0 (kSig_DyeApplyBatch @ VA 0x1408157D0): before
    // touching any equipped entry it resolves a RENDER context through the
    // possessor chain -
    //     [[comp+8] + 0xA0] -> possessor, [+0xD0] -> pawn,
    //     [[pawn+0x68] + 0x110] -> render/equip view; NULL => *outErr=err,
    // early return.
    // For the possessed player that chain is alive, so Kliff dyes instantly.
    // For companion bodies (Damiane / Oongka summoned, and mount actors) the
    // view resolves to nothing: the applier returns an error without ever
    // reaching the per-channel material update, so records land as DATA only
    // and the mesh keeps its natural palette until a full reload - no amount
    // of weapon-switching refreshes it, because equipping never reads these
    // records back into the render state.
    //
    // Everything downstream of that prologue, however, needs NO possessor:
    // per 16-byte record the batch loop just walks comp+0x80's table to the
    // slot-tag entry (rsi), runs the data upsert (entry, record) =
    // 0x14206EB70 (= kSig_DyeUpsert), then drives the RENDER LEAF below -
    // which reads only [comp+8] -> actor -> [actor+0x68] render structures
    // that every protagonist body owns. Driving those leaves directly is the
    // universal live apply, possessed or not:
    //
    // Visual SET leaf (sub_140916670 / TU 2.01 verified):
    //     void f(void* comp, void* entry, const uint8_t rec[16],
    //            uint16_t slotTag, uint8_t stackCh /*=channel*/,
    //            uint8_t stackZero /*=0*/)
    // Builds the material parameter block from `rec` and pushes the override
    // into the item's GPU material instance (call 0x1403847d0 inside).
    inline constexpr const char* kSig_DyeVisualSet =
        
        "48 89 5C 24 18 55 56 57 41 54 41 55 41 56 41 57 48 8D AC 24 40 FF FF FF 48 81 EC C0 01 00 00 45 0F B7 F1";
    // OBSOLETE in TU 2.02.00 (0 hits in final scan; kept for reference).
    inline constexpr const char* kSig_DyeVisualSet_Legacy =
        "48 89 5C 24 18 55 56 57 41 54 41 55 41 56 41 57 "
        "48 8D AC 24 10 FF FF FF 48 81 EC F0 01 00 00 "
        "45 0F B7 F1 49 8B F0 48 8B FA";

    // Visual CLEAR leaf (sub_140917D20 / TU 2.01 verified): drops the
    // rendered override for one channel so the piece shows its natural
    // material again.
    //     void f(void* comp, void* entry, uint16_t slotTag,
    //            uint8_t channel, uint8_t stackZero /*=0*/)
    inline constexpr const char* kSig_DyeVisualClear =
        
        "48 89 5C 24 18 44 88 4C 24 20 55 56 57 41 54 41 55 41 56 41 57 48 8B EC 48 83 EC 70 45 0F B7 F0 48 8B FA 48 8B F1";
    // OBSOLETE in TU 2.02.00 (0 hits in final scan; kept for reference).
    inline constexpr const char* kSig_DyeVisualClear_Legacy =
        "48 89 5C 24 18 44 88 4C 24 20 55 56 57 41 54 41 55 41 56 41 57 "
        "48 8D 6C 24 A9 48 81 EC 90 00 00 00 45 0F B6 F1 45 0F B7 E8 48 8B FA 48 8B F1";

    // The dye toast ("Item dyed successfully.") shown by DyeApplyBatch's own
    // success tail (call @ batch+0x565 -> sub_140926DC0, TU 2.02 verified:
    // rcx = [[global]+0x80]+0x4F8 UI object, r8d = -1; builds + pushes the
    // localized notification). Hooked so the auto-restore's batch replays can
    // suppress it - only the USER's dye action should toast. Tail-call/jmp
    // forms may exist in other TUs; re-find via the call inside kSig_DyeApplyBatch.
    inline constexpr const char* kSig_DyeNotify =
        "4C 8B DC 49 89 5B 10 49 89 6B 20 45 89 43 18 56 57 "
        "41 54 41 56 41 57 48 83 EC 50 41 8B D8";
    // Data remove-by-channel - OBSOLETE in TU 2.02.00. The 2.01 leaf
    // (sub_206EBF0 @ VA 0x14206EBF0, "mov r10d,[rcx+0x80]" scan head) no
    // longer exists as a standalone function: TU 2.02 INLINED the channel
    // scan into DyeApplyBatch's clear branch (cmp byte [r9+rcx*8+6], r10b
    // @ 0x140916835) and the record shift-out was factored into a separate
    // helper @ 0x140F1D1E0 that takes (vecWrapper{data,count}, INDEX) - NOT
    // (entry, channel) - so it cannot substitute the old contract.
    // Container layout is UNCHANGED (proven by kSig_DyeUpsert @ 0x142355870
    // reading [entry+0x78] data / [entry+0x80] count, 16-byte records,
    // channel byte at record+6), so the mod's in-place removal fallback in
    // CallDyeRecordRemove (dye.cpp) covers this path without g_dyeRecRemove.
    // Kept for reference / older builds only - both forms FAIL on 2.02:
    inline constexpr const char* kSig_DyeRecordRemove =
        "44 8B 91 80 00 00 00 33 C0 4C 8B D9 45 85 D2 0F 84";
    inline constexpr const char* kSig_DyeRecordRemove_Legacy =
        "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 20 48 8B D9 41 0F B6 F8 48 8B F2 48 8B 0D ?? ?? ?? ??";

    // Equip component layout (verified in THIS build from BatchEquip's own
    // table walk: `a1[17]` -> desc, `*(desc+8) + 200*i`, tag at +192).
    inline constexpr uintptr_t kOff_EquipComp_Table  = 0x80; // 1.17 -> table descriptor (live client/server chain capture)
    inline constexpr uintptr_t kOff_EquipTable_Array = 0x08; // entry[] base
    inline constexpr uintptr_t kOff_EquipTable_Count = 0x10; // u32
    inline constexpr uintptr_t kEquipEntry_Stride    = 0xD0; // TU 2.00 / 1.17: TrItemValue stride
    inline constexpr uintptr_t kOff_EquipEntry_SlotTag = 0xC8; // TU 2.00 / 1.17 u16 slot tag
    inline constexpr uintptr_t kEquipEntry_Stride_TU201     = 0xC8; // TU 2.01: TrItemValue stride (200 bytes)
    inline constexpr uintptr_t kOff_EquipEntry_SlotTag_TU201 = 0xC0; // TU 2.01 u16 slot tag (192 bytes)
    // Within an entry, the TrItemValue fields reuse kOff_ItemVal_InstanceId /
    // kOff_InvSlot_TypeId / kOff_InvSlot_Quantity above, plus:
    inline constexpr uintptr_t kOff_ItemVal_DyeData  = 0x78; // TU 2.00 / 1.17 -> 16-byte record[]
    inline constexpr uintptr_t kOff_ItemVal_DyeCount = 0x80; // TU 2.00 / 1.17 u32 count (capacity at +0x84)
    inline constexpr uintptr_t kOff_ItemVal_DyeData_TU201  = 0x78; // TU 2.01 -> 16-byte record[]
    inline constexpr uintptr_t kOff_ItemVal_DyeCount_TU201 = 0x80; // TU 2.01 u32 count
    inline constexpr uint32_t  kDye_MaxChannels      = 12;

    // --- Abyss Gear sockets (live-cracked 2026-07-18; see the abyss-gear note) -
    // Every worn item's TrItemValue carries a socket list right next to its dye
    // vector: a PRE-ALLOCATED 5-slot vector of 6-byte records, plus a separate
    // inline count of how many sockets are actually unlocked. The record array
    // is index-addressed (record[i] = socket i); the unlocked count is the real
    // "how many sockets" driver, not the record's own index byte. Both fields
    // ride with the item value on save (sub_F4DAD00 deep-copies the +0x58 vector
    // and the +0x68 count), so a server-realm write persists exactly like dye.
    //
    // Add/remove a gear touches ONLY a record's bytes (that is all the game's own
    // Witch-socket does); unlocking a NEW socket also grows a save-data sublist
    // inside the +0x58 target at +0xC0, which we do NOT reproduce - so unlocking
    // renders live but is not durable yet (see Equipment::UnlockAll).
    inline constexpr uintptr_t kOff_ItemVal_SocketData        = 0x60; // 1.17+: -> record[] vector data
    inline constexpr uintptr_t kOff_ItemVal_SocketData_Legacy = 0x58; // Legacy: -> record[]
    inline constexpr uintptr_t kOff_ItemVal_SocketSize        = 0x68; // u32 vector size (always 5)
    inline constexpr uintptr_t kOff_ItemVal_SocketCap         = 0x6C; // u32 vector capacity (5)
    inline constexpr uintptr_t kOff_ItemVal_SocketUnlocked    = 0x70; // u8 unlocked count; +71..73 are padding
    inline constexpr uintptr_t kSocketRec_Stride              = 6;
    inline constexpr int       kSocket_Max                    = 5;    // absolute max (matches the vector capacity)
    // Record layout (6 bytes):
    inline constexpr uintptr_t kOff_SockRec_GearId = 0; // u16 abyss-gear typeId (0xFFFF = empty)
    inline constexpr uintptr_t kOff_SockRec_Marker = 2; // u16 0xFFFF when filled, 0x0000 when empty
    inline constexpr uintptr_t kOff_SockRec_Index  = 4; // u8  socket index (0xFF = the game's "locked" record)
    inline constexpr uintptr_t kOff_SockRec_State  = 5; // u8  0x05 filled, 0x00 empty
    inline constexpr uint16_t  kSock_Empty         = 0xFFFF;

    // --- Refinement level (the equipment "refinement"/enhancement upgrade) -----
    // Every piece refines up to level 10 (wiki: "Refinement"; internally the
    // enhancement/"??" concept). The level lives inline on the TrItemValue at
    // +0x0A - the SAME u16 offsets.h otherwise calls the item subtype: a freshly
    // made stack reads 0 there, a refined piece carries its level (seen 7->8 live
    // in the value copier sub_F4DAD00). Because sub_F4DAD00 copies +0x0A, the
    // level rides with the item value on save, so - exactly like dye/sockets - a
    // write mirrored into BOTH realms persists (a client-only write is undone by
    // the server->client reconcile, which zeroes a client +0x0A). Two things stay
    // live-verify-only, so treat them as unconfirmed until tested in-game:
    //   * whether bumping +0x0A alone re-derives the piece's stats (real
    //     refinement also rebuilds derived data and spins a new item instance);
    //     we trigger the same effect refresh a socket edit does as the best lever.
    //   * whether the server accepts an out-of-band level on reconcile/save.
    inline constexpr uintptr_t kOff_ItemVal_RefineLevel = 0x0A; // u16 refinement/enhancement level (== kOff_ItemVal_Subtype)
    inline constexpr int       kRefine_Max              = 10;
    inline constexpr uintptr_t kOff_ItemVal_Durability  = 0x40; // u16 durability (max ~10000 or 1000)

    // Native ResizeSocketVector: void f(void* pVectorHeader, uint32_t newCount)
    // TU 2.02.00: the function was cloned 51x by the linker - every clone is
    // BYTE-IDENTICAL for the entire body (sig extended below to the full
    // 31-byte body incl. the not-taken epilogue; still 51 hits). Raw E8 call
    // xrefs (~8 per clone incl. false positives from embedded rel32 bytes)
    // show no byte-level way to tell the socket-vector instance apart, so a
    // unique sig is NOT derivable statically. This sig is currently unused by
    // any .cpp (the TU-update mod resolves sockets via EquipEffectRefresh),
    // and any future consumer must disambiguate via a caller-side anchor.
    inline constexpr const char* kSig_ResizeSocketVector_TU201 =
        "48 89 5C 24 18 56 48 83 EC 20 8B F2 48 8B D9 3B 51 0C 77 0D "
        "32 C0 48 8B 5C 24 40 48 83 C4 20 5E C3";

    // The equipped-item EFFECT refresh (IDB sub_7C88A0): re-applies every
    // equipped item's effects - re-reading each item's abyss-gear sockets and
    // REBUILDING its derived effect data (sub_7C55B0 per item), then the final
    // recompute pass (sub_7E1160 -> sub_7CB670/sub_7CCBD0). This is exactly what
    // the Witch's own socket action runs. A raw socket write updates the record
    // but leaves the derived effect structure stale, so the gear stays dormant
    // until a reload; calling this on the client equip component (game thread)
    // makes it take hold live. (An earlier attempt called only the last-stage
    // re-aggregators sub_7CB670/sub_7CCBD0 - they READ the derived structure and
    // do not rebuild it, so they did nothing on a raw write. Live trace of the
    // Witch's socketing found sub_7C88A0 as the real entry.)
    // Signature: void* f(equipComponent, int* out).
    // DO NOT CALL ON TU 2.02/rev2850: this pattern matches 0x140E7C580,
    // UIGamePlayControlChallengeDescription's virtual member (vtable +8),
    // not equipment refresh. Retained solely for the older-build path.
    inline constexpr const char* kSig_EquipEffectRefresh =
        "48 89 5C 24 10 55 56 57 48 83 EC 40 48 8B DA 48 8B F9 80 49 22 20 4C 8D";
    // Modern TU 1.17 - 1.18+ EquipEffectRefresh
    // OBSOLETE in TU 2.02.00 (0 hits in final scan; kept for reference).
    // TU 2.04: void* f(equipComponent, int* err). Holds the owner's lock, walks the
    // character's slot list and re-applies each equipped item through the diff apply
    // with an empty old list. Native callers: EquipSlotListCacheData and
    // TrocTrCharacterViewModeEquipDevAck.
    inline constexpr const char* kSig_EquipEffectRefresh_TU204 =
        "48 89 5C 24 20 48 89 54 24 10 55 56 57 41 54 41 55 41 56 41 57 48 8D AC 24 ?? ?? ?? ?? "
        "B8 ?? ?? ?? ?? E8 ?? ?? ?? ?? 48 2B E0 4C 8B E2 4C 8B F9 48 8B 41 08 48 8D 50 08 33 FF "
        "48 85 C0 48 0F 44 D7 41 B0 01";
    inline constexpr const char* kSig_EquipEffectRefresh_Legacy =
        "48 89 5C 24 10 55 56 57 41 54 41 55 41 56 41 57 48 8B EC 48 83 EC 60 4C 8B F2 48 8B F1 80 49 22 20 4C 8D 81 00 01 00 00";

    // --- Why live REMOVAL of an abyss gear does not strip its effect -----------
    // (RE 2026-07-19, static trace of the whole effect cluster around sub_7C88A0)
    //
    // The applied stat/skill effects do NOT live in any list we can just clear.
    // The engine applies them through a DIFF ENGINE: sub_7CA0E0(comp, err,
    // &newList, flag, &oldList) -> sub_7CFBD0(comp, &newList, &oldList) computes
    // new-minus-old and pushes the delta into the character stat aggregator. An
    // effect is only REMOVED when the gone gear is present in the caller's OLD
    // list. Every apply path (sub_7C98D0 batch equip, sub_7D7470 single equip,
    // sub_7DE320 per-slot) funnels through sub_7CA0E0.
    //
    // Two dead ends already tried and disproven live:
    //   * sub_7CB670 / sub_7CCBD0 - READ the derived data, do not rebuild it.
    //   * the append-only accumulator acc = *(*(actor+0x68)+0x178) (list
    //     {data@+0x118, count@+0x120, cap@+0x124}, sub_7C55B0 appends to it) -
    //     clearing its count before sub_7C88A0 did NOT strip the effect, because
    //     the effect was already pushed downstream by the diff apply; the list is
    //     just a working ledger, not the applied state.
    //
    // The caller always re-derives its "old" list from the item's CURRENT socket
    // records, so once we have already emptied the record a raw refresh (or even
    // the game's own unequip/re-equip) can never see the removed gear in "old" ->
    // nothing to subtract. Only a full reload fixes it, because the item's whole
    // effect state is rebuilt from scratch on load. A correct live fix must drive
    // sub_7CA0E0 with an OLD list that still contains the removed gear (or call
    // the game's own Witch unsocket handler) - needs a live trace to pin, do NOT
    // ship another blind clear.

    // Batch blob geometry for kSig_DyeApplyBatch.
    inline constexpr size_t    kDyeBatch_Blocks     = 10;
    inline constexpr size_t    kDyeBatch_BlockSize  = 196;  // u16 tag + pad + 12*16
    inline constexpr size_t    kDyeBatch_RecordsOff = 4;
    inline constexpr size_t    kDyeBatch_Size       = kDyeBatch_Blocks * kDyeBatch_BlockSize;

    // The color families (dyecolorgroupinfo keys + preset shades) and the
    // dyeable-prefab registry (partprefabdyeslotinfo) live in dye_data.h,
    // generated straight from this install's own data tables by
    // scripts/gen_dye_data.py - rerun it after a game patch.

    // PE4014: transaction prepare owns the actor at [rcx]. Its sole signed
    // arithmetic call passes operation+30 (0x78-byte working record), source
    // byte operation+28, requested i64 gain operation+20 and three stack args.
    // Source names are parsed by native 141D67350: 1=Greet, 2=Present,
    // 3=QuestComplete, 14=Talk (observed NPC dialogue +5). See native proof and
    // work/trust-observed-source-fix.md; the source gate is intentionally named.
    inline constexpr const char* kSig_FriendlyPrepare4014 =
        "48 89 54 24 10 48 89 4C 24 08 55 53 56 57 41 54 41 55 41 56 41 57 "
        "48 8D 6C 24 E1 48 81 EC 88 00 00 00 4C 8B 21 33 DB 4C 8B FA";
    inline constexpr const char* kSig_FriendlyArithmeticCall4014 =
        "45 0F B6 40 28 88 44 24 28 48 8D 45 D7 48 89 44 24 20 C5 F8 77 "
        "E8 ?? ?? ?? ?? 8B 00 85 C0";
    // Final derived ServerFriendly component construction, not its base-class
    // initializer or client replica. LEA at +5 binds the exact vtable.
    inline constexpr const char* kSig_FriendlyServerType4014 =
        "66 44 89 6F 68 48 8D 05 ?? ?? ?? ?? 48 89 07 EB 03 48 8B FB 48 89 5D 58";

    // --- Trust Multiplier: scale the friendly ("Friendly"/???) gain --------
    // "Friendly" is the engine's TRUST value for both NPCs (gifting) and
    // animals/mounts (feeding-to-tame): strings UI_Gift_Friendly_IncreaseAmount
    // and UI_Vehicle_FriendlyLevelUp, runtime field _varyFriendly. It is a
    // 0..100 value; reaching 100 is what completes taming.
    //
    // The value is stored in a per-relationship 0x58-byte RECORD held in the
    // friendly component, and EVERY write to it - gift, feed, AI, save-load,
    // and the network sync - funnels through ONE of two leaf setters (both
    // live-confirmed: a HW watchpoint on an NPC's trust value broke at the
    // update store 0xDBE114F inside the NPC setter). The batch/RPC path
    // (sub_613220) does NOT fire on a direct gift - it is downstream of these,
    // so hooking the setters is strictly more complete:
    //   _DWORD* setNpc(void* npcMap /*=comp+0x18 owner*/, void* record)  // IDB sub_DBE1000
    //   _DWORD* setPet(void* petMap /*=comp+0x38 owner*/, void* record)  // IDB sub_1AD4710
    // Both take the destination map owner in rcx and the SOURCE record in rdx;
    // they locate/insert the matching slot and copy the 0x58-byte record in.
    // Record layout (the copy is 4 SIMD stores at +0x00/+0x20/+0x40/+0x50):
    //   record +0x00 : u32  record key   (matched within the bucket)
    //   record +0x04 : u16  group key    (selects the bucket)
    //   record +0x20 : i64  TRUST value  (the field written at 0xDBE114F; the
    //                       same field sub_613220 compares >= 100 to tame)
    // The two setters differ only by which map they target (NPC comp+0x18 vs
    // pet/vehicle comp+0x38), which is the byte the prologue's `lea rbp,[rcx+..]`
    // encodes - that displacement is the signature discriminator.
    //
    // The Trust Multiplier scales the GAIN: for each write, compare the record's
    // new value to the last value we let through for that (map,group,key) and,
    // if it went up, rewrite value = clamp(old + (new-old)*mult, 0, 100). The
    // cache is seeded (unscaled) the first time a key is seen - and because the
    // save-loader drives these SAME setters at login, every relationship is
    // pre-seeded there, so the first in-game gift/feed is already scaled and a
    // CDtrustA (TU 2.02.00 verified, Site 1 @ 0x141E2C1F8, inside SetNpc
    // (kSig_FriendlySetNpc @ 0x141E2C090, +0x168)): the copy-loop tail
    //     cmp rcx,rdx ; jne loop ; jmp +0x3B
    //    (48 3B CA 75 F3 EB 3B - was "mov eax,r8d ; jmp +0x4E" in TU 2.01)
    // followed by the same vector-append copy block. Hook lands on the
    // vmovups [rcx+0x20],ymm1 store at sig+0x14 (TU 2.01: sig+0x12):
    //     vmovups [rcx+0x20], ymm1
    //     vmovups ymm0, [rdi+0x40]     <- 2.02 widened +0x40 copy to YMM
    //     vmovups [rcx+0x40], ymm0
    inline constexpr const char* kSig_FriendlyTrustSiteA =
        "48 3B CA 75 F3 EB 3B C5 FC 10 07 C5 FC 11 01 C5 FC 10 4F 20 C5 FC 11 49 20";
    inline constexpr size_t kOff_FriendlyTrustSiteA_Hook = 0x14;

    // CDtrustB (TU 2.02.00 verified, Site 2 @ 0x14D87BE28, inside SetPet
    // (kSig_FriendlySetPet @ 0x14D87BCB0, +0x178)): same shape as Site A with
    // the reversed cmp encoding (48 39 D1 instead of 48 3B CA).
    inline constexpr const char* kSig_FriendlyTrustSiteB =
        "48 39 D1 75 F3 EB 3B C5 FC 10 07 C5 FC 11 01 C5 FC 10 4F 20 C5 FC 11 49 20";
    inline constexpr size_t kOff_FriendlyTrustSiteB_Hook = 0x14;

    // Original 15 bytes replaced at hook site (TU 2.02.00: the 2.01 record
    // stride grew, widening the +0x40 copy from XMM to YMM - bytes 6 and 11
    // changed 0xF8 -> 0xFC; both sites byte-identical):
    // vmovups [rcx+20h], ymm1   (C5 FC 11 49 20)
    // vmovups ymm0, [rdi+40h]   (C5 FC 10 47 40)   <- was C5 F8 (xmm0) in 2.01
    // vmovups [rcx+40h], ymm0   (C5 FC 11 41 40)   <- was C5 F8 (xmm0) in 2.01
    inline constexpr uint8_t kOrig_FriendlyTrustBytes[15] = {
        0xC5, 0xFC, 0x11, 0x49, 0x20, 0xC5, 0xFC, 0x10, 0x47, 0x40, 0xC5, 0xFC, 0x11, 0x41, 0x40
    };

    // Direct SetNpc and SetPet function prologues for TU 2.01 (stack frame 0x68):
    // TU 2.04: both setters are gone/inlined, so the multiplier polls the component:
    // owner -> +0x68 -> +0x140 friendly comp; +0x1C u32 size, +0x30 entry*[];
    // entry +0x00/+0x04 identify the relationship, +0x08 -> record, record +0x08 i64 trust.
    inline constexpr uintptr_t kOff_Sub_FriendlyComp     = 0x140;
    inline constexpr uintptr_t kOff_FriendlyComp_Size    = 0x1C;
    inline constexpr uintptr_t kOff_FriendlyComp_Entries = 0x30;
    inline constexpr uintptr_t kOff_FriendlyEntry_Record = 0x08;
    inline constexpr uintptr_t kOff_FriendlyRecord_Value = 0x08;

    inline constexpr const char* kSig_FriendlySetNpc =
        "4C 8B DC 53 55 56 57 41 56 41 57 48 83 EC 68 48 8B FA 48 8B F1 0F B7 42 04";

    // TU 2.04 (PE 3446, IDA-verified 2026-11-01): SetNpc/SetPet are inlined, but the
    // shared relationship-record writer survived as sub_142076590 (found via the YMM
    // record-copy tail C5 FC 11 49 20 C5 FC 10 47 40 C5 FC 11 41 40). Prologue:
    //   mov [rsp+8],rbx; pushes; sub rsp,70h; mov rdi,r8; mov r13,rcx?; mov rax,gs:[58h]
    // The gs:[0x58] TLS fetch + the exact push sequence make it unique. The function
    // receives (component a1/rcx?, tag a2, record a3) and copies the 0x78-byte record
    // into the per-tag map of a1 - for BOTH realms (the realm global is picked inside
    // via TLS byte 0x1EB). Hooking the entry lets us scale the source record BEFORE the
    // game copies it into the ledger, whichever realm the call serves.
    inline constexpr const char* kSig_FriendlyLedgerWrite =
        "48 89 5C 24 08 55 56 57 41 54 41 55 41 56 41 57 48 83 EC 70 49 8B F8 4C 8B E9 "
        "65 48 8B 04 25 58 00 00 00";

    // TU 2.04.03 (3460): the gain-writer prologue shape, found live by the f3460
    // in-process probe @ 0x1418E5615 (same family as the 3446 writer: pushes,
    // sub rsp,70h, mov r8,rcx; mov r13,rcx; movzx ebx,dx; mov rsi,rcx; test r9,r9).
    // NOT HOOKED: it is reached from the world-load path through the same ledger
    // build the reverted detour corrupted, and the popup value is produced by the
    // poll/sweep path already. Kept as a locator for offline analysis.
    inline constexpr const char* kSig_FriendlyWriter3460 =
        "48 89 6C 24 10 48 89 74 24 18 57 48 83 EC 70 49 8B C1 49 8B E8 0F B7 DA 48 8B F1 4D 85 C9";

    // TU 2.04.03 (3460) realm-processing function sub_1418E3650 - locator kept
    // for OFFLINE ANALYSIS ONLY; it must never be detoured.
    //
    // Proof from the unpacked runtime image (Trinity_runtime_3460.bin @ 0x18E3650):
    //     1418E3650  48 89 5C 24 18   mov [rsp+0x18], rbx    <- 5-byte RSP-relative store
    //     1418E3655  4C 89 4C 24 20   mov [rsp+0x20], r9     <- another one
    // MinHook needs >= 5 bytes, so it copies that first store into the trampoline.
    // The trampoline is reached by CALL (RSP shifted by 8), so the spill lands in
    // the wrong argument-home slot and the callee reads garbage: observed faults
    // at +0x9A (call [rax+0x1A8] - vtable dispatch through a non-vtable first
    // qword, RAX held UTF-16 text), +0xF6 (mov [rcx], rax with rcx = -0x493E0)
    // and +0x106 (mov rax,[rcx+0x88] with rcx = 0x493E0, a millisecond duration
    // where a pointer belongs). Four sessions, identical register sets, every one
    // of them with this detour installed and no Trinity trust write logged.
    //
    // A working detour needs a prologue-aware install (relocate the RSP-relative
    // stores, or place the detour past them) - not a plain 5-byte patch.
    // TU 2.04.03/2.04.04 (3460/3462): the TRUST APPLY function. This is the one
    // hookable point on the whole gain path, and it is the point that decides what
    // the game's own "+N Trust" popup shows.
    //
    // The realm processor reads the value, calls this to apply the delta, then
    // reads the value AGAIN to compute the popup delta:
    //     1418E38BB  call lookup      ; value before
    //     1418E3935  call APPLY       ; <- 0x1418EAAF0 -> 0x14B5D5B40
    //     1418E3960  call lookup      ; value after  <- popup uses this
    //     1418E3982  mov rax,[rax+8]  ; delta = after - before
    // so scaling the delta HERE scales the popup, unlike a poll that writes after
    // the popup has already rendered.
    //
    // ABI, agreed by all five call sites (0x1418CD5A8, 0x1418E3935, 0x1418E5CD4,
    // 0x142BB2598, 0x142BB2CB0):
    //     rcx = component      rdx = tag (u16)      r8 = DELTA (signed)
    //     r9  = secondary arg  [rsp+0x20] = out
    // The apply body re-derives the record from (rcx,dx) via 0x1418E5260, then
    // calls the upsert 0x14B5D7FC0(rec, delta, secondary) which clamps to the
    // record's own min/max at +0x18/+0x20/+0x28 and stores through 0x14B5DBEA0.
    inline constexpr const char* kSig_FriendlyApply3460 =
        "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 48 83 EC 20 0F B7 FA "
        "4C 89 CB 0F B7 D7 4C 89 C6 E8 ?? ?? ?? ?? 49 89 D8";

    // Same function reached through a 5-byte jmp thunk. Prefer this one when
    // present: the thunk is `e9 xx xx xx xx` with no stack frame at all, so
    // MinHook's 5-byte copy cannot disturb any argument home.
    inline constexpr const char* kSig_FriendlyApplyThunk3460 =
        "E9 4B B0 CE 09";

    inline constexpr const char* kSig_FriendlyRealmWriter3460 =
        "48 89 5C 24 18 4C 89 4C 24 20 48 89 54 24 10 48 89 4C 24 08 "
        "55 56 57 41 54 41 55 41 56 41 57 48 8D AC 24 20 FF FF FF "
        "48 81 EC E0 01 00 00 49 8B";

    inline constexpr const char* kSig_FriendlySetPet =
        "49 89 E3 53 55 56 57 41 56 41 57 48 83 EC 68 48 89 D7 48 89 CE 0F B7 42 04";

    // Legacy (TU 2.00) SetNpc and SetPet function prologues (stack frame 0x60):
    // OBSOLETE in TU 2.02.00 (0 hits in final scan; kept for reference).
    inline constexpr const char* kSig_FriendlySetNpc_Legacy =
        "4C 8B DC 53 55 56 57 41 56 48 83 EC 60 48 8B FA 48 8D 69 38";

    // OBSOLETE in TU 2.02.00 (0 hits in final scan; kept for reference).
    inline constexpr const char* kSig_FriendlySetPet_Legacy =
        "49 89 E3 53 55 56 57 41 56 48 83 EC 60 48 89 D7";

    // NpcTrustWriter (0x141BDF910): The direct internal relation writer for NPCs (Greet, Gift, Dialogue)
    inline constexpr const char* kSig_FriendlyNpcTrustWriter =
        "48 89 5C 24 10 66 44 89 44 24 18 55 56 57 41 54 41 55 41 56 41 57 48 8D 6C 24 E1 48 81 EC E0 00";

    // FactionRelationAlertDispatcher (0x142759760): The authoritative UI and Faction dispatcher
    // OBSOLETE in TU 2.02.00 (0 hits in final scan; kept for reference).
    inline constexpr const char* kSig_FriendlyAlertDisp =
        "48 89 5C 24 10 66 44 89 44 24 18 55 56 57 41 54 41 55 41 56 41 57 48 8D 6C 24 B0 48 81 EC 50 01";

    inline constexpr uintptr_t kOff_FriendlyRec_Key   = 0x00; // u32 record key
    inline constexpr uintptr_t kOff_FriendlyRec_Group = 0x04; // u16 group/bucket key
    inline constexpr uintptr_t kOff_FriendlyRec_Value = 0x28; // i64 trust value (confirmed: QWORD @ +0x28 in TU 2.00)
    inline constexpr int64_t   kFriendly_Max          = 100;  // the taming/NPC cap (0..100)

}

