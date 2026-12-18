#include "teleport.h"
#include "../core/tick_metrics.h"
#include "../core/version_detect.h"

#include <Windows.h>
#include <TlHelp32.h>
#include <Xinput.h>
#include <intrin.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <unordered_map>
#include <string>
#include <utility>
#include <vector>

#include <MinHook.h>

#include "offsets.h"
#include "map_marker.h"
#include "info_table.h"
#include "info_keys.h"
#include "marker_teleport_logic.h"
#include "player.h"
#include "world.h"
#include "inventory.h"
#include "dye.h"
#include "equipment.h"
#include "friendly.h"
#include "../mem/scanner.h"
#include "../mem/safe_memory.h"
#include "../mem/hooks.h"
#include "../hooks/xinput_hook.h"
#include "../core/logger.h"
#include "../core/state.h"

namespace trinity::game
{
    using mem::ReadPtr;
    using mem::Read32;
    using mem::Read8;
    using mem::ReadFloat;
    using mem::Write8;
    using mem::Write16;
    using mem::Write32;
    using mem::WriteFloat;
    using mem::ReadCString;
    using mem::ReadVec3;
    using mem::ReadEngineString;

    namespace
    {
        std::atomic<float>    g_posX{0.0f}, g_posY{0.0f}, g_posZ{0.0f};
        std::atomic<bool>     g_posValid{false};

        // sub_3A3E140(rcx=moveController, rdx, r8, r9, stackArg5, stackArg6,
        // stackArg7) - only rcx matters to us; the rest are passed through
        // untouched so the original keeps working exactly as before.
        using MoveUpdate_t = uint64_t(__fastcall*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
        MoveUpdate_t oMoveUpdate = nullptr;
        void* g_moveUpdateTarget = nullptr;

        // --- Fast-travel catalog / trigger ---------------------------------
        // sub_505140(ignored, sceneId, nodeIndex, flag) - the game's own fast travel.
        using TravelFn = char(__fastcall*)(void*, int, unsigned int, unsigned int);
        TravelFn   g_travelFn = nullptr;

        // Legacy row resolvers capture their table internally. TU 2.07's
        // getters take the table explicitly; its name-anchored loader returns
        // a status object, not a descriptor, and is never called through here.
        using TableResolve_t = uintptr_t(__fastcall*)(uint32_t*, uint32_t);
        TableResolve_t g_sceneResolver = nullptr; // LevelGimmickSceneObjectInfo
        uintptr_t      g_registryGlobal = 0;      // qword holding the scene registry ptr
        TableResolve_t g_lvlResolver = nullptr;   // FieldLevelNameTableInfo (area names)
        uintptr_t      g_lvlRegistryGlobal = 0;
        using InfoTableGetter = uintptr_t(__fastcall*)(uintptr_t, uint32_t);
        using NodeTransform = uintptr_t(__fastcall*)(uintptr_t, float*);
        InfoTableGetter g_sceneGetter = nullptr;
        InfoTableGetter g_lvlGetter = nullptr;
        NodeTransform g_nodeTransform = nullptr;
        bool g_modernTravel = false;
        bool g_wideLegacyNodes = false;

        // Locomotion sub-step driver (IDB sub_1435C1EE0 / 0x1435C1EE0) - Super Run's hook point.
        // Prototype: void __fastcall hkLocoStep(uintptr_t comp, float* pDt)
        // RCX = comp, RDX = pDt (sub-step delta time pointer, [rdx] = dt0, [rdx+4] = dt1).
        using LocoStep_t = void(__fastcall*)(uintptr_t comp, float* pDt);
        LocoStep_t oLocoStep = nullptr;
        void* g_locoStepTarget = nullptr;


        // A travel request queued from the menu thread, fired once on the game
        // thread inside hkMoveUpdate (matching how the game itself calls it).
        std::atomic<int>  g_pendScene{-1};
        std::atomic<int>  g_pendIndex{-1};
        std::atomic<bool> g_pendValid{false};

        // A node carries its own source sceneId (not just its index) because a
        // curated category can merge nodes from several raw engine scenes -
        // TravelToNode needs the scene the node actually came from.
        struct TpNode { int sceneId = 0; int index = 0; float x = 0.0f, y = 0.0f, z = 0.0f; std::string label; };
        struct TpCategory
        {
            std::string name;
            std::vector<TpNode> nodes;
            // Label-assignment bookkeeping only (running "#N" counters, keyed
            // by whatever prefix that node's LabelMode produces) - build-time
            // scratch state, not part of the public catalog surface.
            std::map<std::string, int> counters;
        };
        std::vector<TpCategory> g_categories;

        // The catalog is built ON THE GAME THREAD (inside hkMoveUpdate): the
        // area-box table lazy-loads rows on first touch, so its resolver must
        // only ever be called where the game itself would call it. The menu
        // thread requests a build and polls the ready flag; g_categories is
        // never mutated again once ready - the whole catalog (every scene in
        // the curated table below) is built in one eager pass.
        std::atomic<bool> g_catalogRequested{false};
        std::atomic<bool> g_catalogReady{false};

        // Named world-space AABBs from FieldLevelNameTableInfo (game data:
        // every level chunk has a name + bounds). Built once, game thread.
        struct AreaBox { float mn[3] = {}; float mx[3] = {}; std::string name; };
        std::vector<AreaBox> g_areaBoxes;
        bool g_areaBoxesBuilt = false;

        // --- Map Marker Teleport state & hooks (clean-room marker capture) --
        struct Vec3
        {
            float x = 0.0f;
            float y = 0.0f;
            float z = 0.0f;
        };

        struct CandidateSlot
        {
            alignas(8) std::atomic<uint64_t> xyBits{0};
            std::atomic<uint32_t>            zBits{0};
            alignas(4) std::atomic<uint32_t> writer{0};
            std::atomic<uint32_t>            valid{0};
            alignas(8) std::atomic<uint64_t> seq{0};
        };

        struct InlineHook
        {
            uintptr_t target = 0;
            size_t length = 0;
            std::array<uint8_t, 32> original{};
            void* stub = nullptr;
        };

        alignas(8) std::atomic<uintptr_t> g_markerPlayer{0};
        std::atomic<uintptr_t> g_playerMoveOwner{0};
        constexpr uintptr_t    kOff_MoveComp_MoveOwner       = 0x298; // TU 2.00
        constexpr uintptr_t    kOff_MoveComp_MoveOwner_TU201 = 0x2B8; // TU 2.01
        constexpr uintptr_t    kOff_MoveComp_MoveOwner_TU202 = 0x2C0; // TU 2.02.00 (PE 1.0.0.2944)
        constexpr uintptr_t    kOff_MoveComp_MoveOwner_TU207 = 0x2D0; // TU 2.07.03 (PE 1.0.0.4090 @ 0x143B84E5A)

        std::array<CandidateSlot, kExpected_MarkerMatches> g_markerCandidates{};
        std::atomic<uint64_t> g_markerProtectFlag{0};
        std::atomic<uint64_t> g_markerProtectDeadline{0};
        std::atomic<uint64_t> g_protectionStartTime{0};
        std::atomic<bool> g_pendingMarkerTp{false};
        std::atomic<bool> g_pendingMarkerNotify{false};
        std::atomic<bool> g_pendingFromMapMarker{false};
        std::atomic<unsigned int> g_pendingMarkerAttempts{0};
        std::atomic<float> g_pendingDestX{0.0f};
        std::atomic<float> g_pendingDestY{0.0f};
        std::atomic<float> g_pendingDestZ{0.0f};
        std::atomic<float> g_pendingMarkerX{0.0f}, g_pendingMarkerY{0.0f}, g_pendingMarkerZ{0.0f};
        std::atomic<Teleport::MarkerStatus> g_markerResult{Teleport::MarkerStatus::WriteFailed};
        std::atomic<bool> g_markerResultReady{false};

        bool WriteTeleportPosition(void*, uintptr_t address, const MapMarkerPosition& value)
        {
            __try
            {
                *reinterpret_cast<Vec3*>(address) = {value.x, value.y, value.z};
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                return false;
            }
        }

        bool ReadTeleportPosition(void*, uintptr_t address, MapMarkerPosition& value)
        {
            return mem::ReadVec3(address, &value.x);
        }

        bool ReadMarkerPointer(uintptr_t address, uintptr_t* out)
        {
            return mem::ReadPtr(address, out);
        }

        bool ReadMarkerPosition(uintptr_t address, float* out)
        {
            return mem::ReadVec3(address, out);
        }

        bool ReadMarkerByte(uintptr_t address, uint8_t* out)
        {
            return mem::Read8(address, out);
        }

        uintptr_t g_markerOriginAddress = 0;
        uintptr_t g_legacyMarkerOriginGlobal = 0;
        uintptr_t g_originOffsetGlobal = 0;
        uintptr_t g_originSectorXGlobal = 0;
        uintptr_t g_originSectorZGlobal = 0;
        Vec3      g_resolvedWorldOrigin{ 0.0f, 0.0f, 0.0f };
        using RaycastWorld_t = bool(__fastcall*)(
            void* unusedThis, uint32_t layer, uint8_t flag,
            const float* originWorld, const float* dir, float maxDist,
            float* outHitDist, float* outNormal, uint8_t* outIsTerrain);
        RaycastWorld_t g_raycastWorldFn = nullptr;
        uintptr_t      g_raycastPhysicsWorld = 0;
        uintptr_t g_markerDestinationGlobal = 0;
        int g_markerCachedCandidate = -1;
        bool g_markerReady = false;
        bool g_markerProtectionReady = false;
        std::vector<InlineHook> g_markerHooks;

        enum class AutoGroundPhase
        {
            Idle,
            WaitingForTerrain,
            GroundSettle,
            Descending,
        };
        struct AutoGroundState
        {
            AutoGroundPhase phase = AutoGroundPhase::Idle;
            float destWorldX = 0.0f;
            float destWorldZ = 0.0f;
            float probeY = 0.0f;
            float settledY = 0.0f;
            float knownGroundY = 0.0f;
            bool  hasKnownGroundY = false;
            ULONGLONG wallStartMs = 0;
            ULONGLONG activePhaseMs = 0;
            ULONGLONG phaseBudgetMs = 0;
            ULONGLONG activeTotalMs = 0;
            Vec3  lastOrigin{ 0.0f, 0.0f, 0.0f };
            float lastCurPos[3]{ 0.0f, 0.0f, 0.0f };
            bool  hasLastCurPos = false;
            bool  hasMovedDown = false;
            float minObservedY = 0.0f;
            int   retries = 0;
            int   descendFrames = 0;
            int   groundedFrames = 0;
            float prevY = 0.0f;
            bool  hasPrevY = false;
            bool  pausedLogged = false;
        };
        AutoGroundState g_autoGround{};
        std::atomic<bool> g_cancelAutoGround{ false };

        // Native SetDestinationMarker hook (sub_140D63C90)
        using SetDestinationMarker_t = void(__fastcall*)(uintptr_t, const float*);
        SetDestinationMarker_t oSetDestinationMarker = nullptr;
        void* g_setDestMarkerTarget = nullptr;
        uintptr_t g_destMarkerExpectedRet = 0;
        std::atomic<uintptr_t> g_destMarkerController{ 0 };
        alignas(8) std::atomic<uint64_t> g_destMarkerXY{ 0 };
        std::atomic<uint32_t> g_destMarkerZ{ 0 };
        std::atomic<bool> g_destMarkerHasCoords{ false };
        bool g_authoritativeHooksInstalled = false;
        alignas(8) std::atomic<uint8_t> g_destMarkerPinLogged{ 0 };
        alignas(8) std::atomic<uint8_t> g_destMarkerClearLogged{ 0 };

        void __fastcall hkSetDestinationMarker(uintptr_t controller, const float* coords)
        {
            if (core::GetGameVersion().revision == 4014 || core::GetGameVersion().revision == 4090)
            {
                // This is a generic moving-icon position setter, not a pin event.
                if (oSetDestinationMarker) oSetDestinationMarker(controller, coords);
                return;
            }
            const uintptr_t authCtrl = g_destMarkerController.load(std::memory_order_acquire);
            if (authCtrl != 0)
            {
                // Authoritative destination pin is active:
                // ONLY allow updates if controller is the authoritative controller.
                // This completely eliminates route particle / breadcrumb spam from overwriting our pin!
                if (controller != authCtrl)
                {
                    if (oSetDestinationMarker)
                        oSetDestinationMarker(controller, coords);
                    return;
                }
            }
            else if (g_authoritativeHooksInstalled)
            {
                // If authoritative hooks are active and authCtrl is 0, no destination pin is active.
                // Ignore any generic icon / route updates.
                if (oSetDestinationMarker)
                    oSetDestinationMarker(controller, coords);
                return;
            }

            // Fallback for legacy builds or if controller matches authCtrl:
            const uintptr_t retAddr = reinterpret_cast<uintptr_t>(_ReturnAddress());
            bool isTargetCaller = false;
            if (g_destMarkerExpectedRet != 0)
            {
                if (retAddr == g_destMarkerExpectedRet)
                    isTargetCaller = true;
            }
            else if (retAddr >= kMinPointer)
            {
                // Confirmation bytes at return site in WorldMapManager destination dispatcher:
                // 48 8B 5C 24 58 48 83 C4 30 5E C3
                // (mov rbx, [rsp+0x58]; add rsp, 0x30; pop rsi; ret)
                static const uint8_t kExpectedRetBytes[11] = {
                    0x48, 0x8B, 0x5C, 0x24, 0x58, 0x48, 0x83, 0xC4, 0x30, 0x5E, 0xC3
                };
                if (memcmp(reinterpret_cast<const void*>(retAddr), kExpectedRetBytes, sizeof(kExpectedRetBytes)) == 0)
                {
                    isTargetCaller = true;
                }
            }

            if (isTargetCaller && coords)
            {
                // Ignore dummy / map-center reset coordinates (e.g. 0.0, 1000.15, 0.0)
                // Real world destination pins have absolute coordinates far from (0, 0).
                if (std::abs(coords[0]) >= 2.0f || std::abs(coords[2]) >= 2.0f)
                {
                    g_destMarkerController.store(controller, std::memory_order_release);
                    uint64_t xy = 0;
                    uint32_t z = 0;
                    memcpy(&xy, coords, 8);
                    memcpy(&z, coords + 2, 4);
                    g_destMarkerXY.store(xy, std::memory_order_release);
                    g_destMarkerZ.store(z, std::memory_order_release);
                    g_destMarkerHasCoords.store(true, std::memory_order_release);
                }
            }

            if (oSetDestinationMarker)
            {
                oSetDestinationMarker(controller, coords);
            }
        }


        class ThreadSuspender final
        {
        public:
            bool SuspendOthersAvoiding(uintptr_t rangeStart, size_t rangeLength)
            {
                for (unsigned attempt = 0; attempt < 64; ++attempt)
                {
                    if (!CollectAndSuspend()) return false;
                    bool conflict = false;
                    if (rangeLength != 0)
                    {
                        for (HANDLE thread : handles_)
                        {
                            CONTEXT context{};
                            context.ContextFlags = CONTEXT_CONTROL;
                            if (!GetThreadContext(thread, &context))
                            {
                                conflict = true;
                                break;
                            }
                            const uintptr_t rip = static_cast<uintptr_t>(context.Rip);
                            if (rip >= rangeStart && rip < rangeStart + rangeLength)
                            {
                                conflict = true;
                                break;
                            }
                        }
                    }
                    if (!conflict) return true;
                    ResumeAll();
                    Sleep(1);
                }
                return false;
            }

            ~ThreadSuspender()
            {
                ResumeAll();
            }

        private:
            bool CollectAndSuspend()
            {
                const DWORD processId = GetCurrentProcessId();
                const DWORD currentThreadId = GetCurrentThreadId();
                HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
                if (snapshot == INVALID_HANDLE_VALUE) return false;

                THREADENTRY32 entry{ sizeof(entry) };
                if (Thread32First(snapshot, &entry))
                {
                    do
                    {
                        if (entry.th32OwnerProcessID != processId || entry.th32ThreadID == currentThreadId)
                            continue;
                        HANDLE thread = OpenThread(
                            THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                            FALSE, entry.th32ThreadID);
                        if (thread == nullptr)
                        {
                            const DWORD error = GetLastError();
                            if (error == ERROR_INVALID_PARAMETER) continue;
                            CloseHandle(snapshot);
                            ResumeAll();
                            return false;
                        }
                        handles_.push_back(thread);
                    } while (Thread32Next(snapshot, &entry));
                }
                CloseHandle(snapshot);

                for (HANDLE thread : handles_)
                {
                    if (SuspendThread(thread) == static_cast<DWORD>(-1))
                    {
                        ResumeAll();
                        return false;
                    }
                    ++suspendedCount_;
                }
                return true;
            }

            void ResumeAll()
            {
                while (suspendedCount_ != 0)
                {
                    --suspendedCount_;
                    ResumeThread(handles_[suspendedCount_]);
                }
                for (HANDLE thread : handles_)
                    CloseHandle(thread);
                handles_.clear();
            }

            std::vector<HANDLE> handles_;
            size_t suspendedCount_{ 0 };
        };

        void* AllocateNear(uintptr_t target, size_t size)
        {
            SYSTEM_INFO info{};
            GetSystemInfo(&info);
            const uintptr_t granularity = info.dwAllocationGranularity;
            const uintptr_t aligned = target & ~(granularity - 1);
            constexpr uintptr_t kMaxDistance = 0x7FFF0000ULL;

            for (uintptr_t distance = 0; distance <= kMaxDistance; distance += granularity)
            {
                const uintptr_t high = aligned + distance;
                if (high >= aligned)
                {
                    if (void* block = VirtualAlloc(reinterpret_cast<void*>(high), size,
                                                   MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE))
                        return block;
                }
                if (distance != 0 && aligned > distance)
                {
                    const uintptr_t low = aligned - distance;
                    if (void* block = VirtualAlloc(reinterpret_cast<void*>(low), size,
                                                   MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE))
                        return block;
                }
            }
            return nullptr;
        }

        void AppendBytes(std::vector<uint8_t>& code, std::initializer_list<uint8_t> bytes)
        {
            code.insert(code.end(), bytes.begin(), bytes.end());
        }

        template <typename T>
        void AppendVal(std::vector<uint8_t>& code, T value)
        {
            const auto* bytes = reinterpret_cast<const uint8_t*>(&value);
            code.insert(code.end(), bytes, bytes + sizeof(T));
        }

        bool AppendRel32Jump(std::vector<uint8_t>& code, uintptr_t codeBase, uintptr_t destination)
        {
            const uintptr_t instructionEnd = codeBase + code.size() + 5;
            const auto delta = static_cast<int64_t>(destination) - static_cast<int64_t>(instructionEnd);
            if (delta < (std::numeric_limits<int32_t>::min)() || delta > (std::numeric_limits<int32_t>::max)())
                return false;
            code.push_back(0xE9);
            AppendVal(code, static_cast<int32_t>(delta));
            return true;
        }

        bool PatchTarget(InlineHook& hook, const std::vector<uint8_t>& stubCode, const uint8_t* expectedBytes)
        {
            if (hook.length < 5 || hook.length > hook.original.size() || hook.stub == nullptr)
                return false;
            memcpy(hook.original.data(), reinterpret_cast<const void*>(hook.target), hook.length);
            memcpy(hook.stub, stubCode.data(), stubCode.size());

            const auto delta = static_cast<int64_t>(reinterpret_cast<uintptr_t>(hook.stub)) -
                               static_cast<int64_t>(hook.target + 5);
            if (delta < (std::numeric_limits<int32_t>::min)() || delta > (std::numeric_limits<int32_t>::max)())
                return false;

            ThreadSuspender suspension;
            suspension.SuspendOthersAvoiding(hook.target, hook.length); // Best-effort suspension
            if (memcmp(reinterpret_cast<const void*>(hook.target), expectedBytes, hook.length) != 0)
                return false;

            DWORD oldProtect = 0;
            if (!VirtualProtect(reinterpret_cast<void*>(hook.target), hook.length,
                                PAGE_EXECUTE_READWRITE, &oldProtect))
                return false;

            auto* target = reinterpret_cast<uint8_t*>(hook.target);
            target[0] = 0xE9;
            const auto relative = static_cast<int32_t>(delta);
            memcpy(target + 1, &relative, sizeof(relative));
            std::fill(target + 5, target + hook.length, static_cast<uint8_t>(0x90));
            FlushInstructionCache(GetCurrentProcess(), target, hook.length);
            DWORD ignored = 0;
            VirtualProtect(target, hook.length, oldProtect, &ignored);
            return true;
        }

        bool InstallMarkerHook(uintptr_t target, CandidateSlot& slot)
        {
            static const uint8_t kExpected[7] = { 0xC5, 0xFB, 0x11, 0x02, 0x8B, 0x47, 0x08 };
            InlineHook hook{ target, 7 };
            if (memcmp(reinterpret_cast<const void*>(target), kExpected, hook.length) != 0)
                return false;

            hook.stub = AllocateNear(target, 160);
            if (hook.stub == nullptr) return false;

            const auto stubBase = reinterpret_cast<uintptr_t>(hook.stub);
            std::vector<uint8_t> code;
            code.push_back(0x9C);                                         // pushfq
            code.push_back(0x51);                                         // push rcx
            AppendBytes(code, { 0x41, 0x53 });                            // push r11
            AppendBytes(code, { 0x49, 0xBB });                            // mov r11, &slot.writer
            AppendVal(code, reinterpret_cast<uintptr_t>(&slot.writer));
            AppendBytes(code, { 0x31, 0xC0 });                            // xor eax, eax
            AppendBytes(code, { 0xB9, 0x01, 0x00, 0x00, 0x00 });         // mov ecx, 1
            AppendBytes(code, { 0xF0, 0x41, 0x0F, 0xB1, 0x0B });         // lock cmpxchg [r11], ecx
            const size_t jumpIfBusy = code.size();
            AppendBytes(code, { 0x75, 0x00 });                            // jne busyReplay
            AppendBytes(code, { 0x41, 0x5B });                            // pop r11
            code.push_back(0x59);                                         // pop rcx
            code.push_back(0x9D);                                         // popfq
            AppendBytes(code, { 0x48, 0x8B, 0x07 });                      // mov rax, [rdi]
            AppendBytes(code, { 0x48, 0xA3 });                            // mov [abs], rax
            AppendVal(code, reinterpret_cast<uintptr_t>(&slot.xyBits));
            AppendBytes(code, { 0x8B, 0x47, 0x08 });                      // mov eax, [rdi+8]
            code.push_back(0xA3);                                         // mov [abs], eax
            AppendVal(code, reinterpret_cast<uintptr_t>(&slot.zBits));
            code.push_back(0x50);                                         // push rax
            AppendBytes(code, { 0xB8, 0x01, 0x00, 0x00, 0x00 });         // mov eax, 1
            code.push_back(0xA3);                                         // mov [abs], eax
            AppendVal(code, reinterpret_cast<uintptr_t>(&slot.valid));
            AppendBytes(code, { 0x48, 0xB8 });                            // mov rax, &slot.seq
            AppendVal(code, reinterpret_cast<uintptr_t>(&slot.seq));
            AppendBytes(code, { 0xF0, 0x48, 0xFF, 0x00 });                // lock inc qword ptr [rax]
            AppendBytes(code, { 0x48, 0xB8 });                            // mov rax, &slot.writer
            AppendVal(code, reinterpret_cast<uintptr_t>(&slot.writer));
            AppendBytes(code, { 0xC7, 0x00, 0x00, 0x00, 0x00, 0x00 });   // mov dword ptr [rax], 0
            code.push_back(0x58);                                         // pop rax
            AppendBytes(code, { 0xC5, 0xFB, 0x11, 0x02 });                // original store XY
            AppendBytes(code, { 0x8B, 0x47, 0x08 });                      // original load Z
            if (!AppendRel32Jump(code, stubBase, target + hook.length))
            {
                VirtualFree(hook.stub, 0, MEM_RELEASE);
                return false;
            }

            const size_t busyReplay = code.size();
            AppendBytes(code, { 0x41, 0x5B });                            // pop r11
            code.push_back(0x59);                                         // pop rcx
            code.push_back(0x9D);                                         // popfq
            AppendBytes(code, { 0xC5, 0xFB, 0x11, 0x02 });                // original store XY
            AppendBytes(code, { 0x8B, 0x47, 0x08 });                      // original load Z
            if (!AppendRel32Jump(code, stubBase, target + hook.length))
            {
                VirtualFree(hook.stub, 0, MEM_RELEASE);
                return false;
            }

            const auto busyDelta = static_cast<int64_t>(busyReplay) - static_cast<int64_t>(jumpIfBusy + 2);
            if (busyDelta < (std::numeric_limits<int8_t>::min)() || busyDelta > (std::numeric_limits<int8_t>::max)())
            {
                VirtualFree(hook.stub, 0, MEM_RELEASE);
                return false;
            }
            code[jumpIfBusy + 1] = static_cast<uint8_t>(static_cast<int8_t>(busyDelta));

            if (!PatchTarget(hook, code, kExpected))
            {
                VirtualFree(hook.stub, 0, MEM_RELEASE);
                return false;
            }
            g_markerHooks.push_back(hook);
            return true;
        }



        bool InstallMarkerPlayerHook(uintptr_t target)
        {
            static const uint8_t kExpected[8] = { 0xC5, 0xF8, 0x11, 0x88, 0xB0, 0x01, 0x00, 0x00 };
            InlineHook hook{ target, 8 };
            if (memcmp(reinterpret_cast<const void*>(target), kExpected, hook.length) != 0)
                return false;

            hook.stub = AllocateNear(target, 128);
            if (hook.stub == nullptr) return false;

            const auto stubBase = reinterpret_cast<uintptr_t>(hook.stub);
            std::vector<uint8_t> code;
            AppendBytes(code, { 0x48, 0xA3 });                            // mov [abs], rax
            AppendVal(code, reinterpret_cast<uintptr_t>(&g_markerPlayer));
            AppendBytes(code, { 0xC5, 0xF8, 0x11, 0x88, 0xB0, 0x01, 0x00, 0x00 }); // original
            if (!AppendRel32Jump(code, stubBase, target + hook.length) ||
                !PatchTarget(hook, code, kExpected))
            {
                VirtualFree(hook.stub, 0, MEM_RELEASE);
                return false;
            }
            g_markerHooks.push_back(hook);
            return true;
        }

        bool InstallMarkerProtectionHook(uintptr_t target)
        {
            static const uint8_t kExpected[7] = { 0x48, 0x8B, 0x46, 0x08, 0x48, 0x89, 0xF1 };
            InlineHook hook{ target, 7 };
            if (memcmp(reinterpret_cast<const void*>(target), kExpected, hook.length) != 0)
                return false;

            hook.stub = AllocateNear(target, 160);
            if (hook.stub == nullptr) return false;

            const auto stubBase = reinterpret_cast<uintptr_t>(hook.stub);
            std::vector<uint8_t> code;
            code.push_back(0x9C);                                         // pushfq
            AppendBytes(code, { 0x48, 0xA1 });                            // mov rax, [abs]
            AppendVal(code, reinterpret_cast<uintptr_t>(&g_markerProtectFlag));
            AppendBytes(code, { 0x48, 0x85, 0xC0 });                      // test rax, rax
            const size_t jumpIfOff = code.size();
            AppendBytes(code, { 0x74, 0x00 });                            // jz replay
            AppendBytes(code, { 0x80, 0x3E, 0x00 });                      // cmp byte ptr [rsi], 0
            const size_t jumpIfBusy = code.size();
            AppendBytes(code, { 0x75, 0x00 });                            // jne replay
            AppendBytes(code, { 0x48, 0x8B, 0x46, 0x18 });                // mov rax, [rsi+18]
            AppendBytes(code, { 0x48, 0x89, 0x46, 0x08 });                // mov [rsi+8], rax
            const size_t replay = code.size();
            code[jumpIfOff + 1] = static_cast<uint8_t>(replay - (jumpIfOff + 2));
            code[jumpIfBusy + 1] = static_cast<uint8_t>(replay - (jumpIfBusy + 2));
            code.push_back(0x9D);                                         // popfq
            AppendBytes(code, { 0x48, 0x8B, 0x46, 0x08 });                // original: mov rax, [rsi+8]
            AppendBytes(code, { 0x48, 0x89, 0xF1 });                      // original: mov rcx, rsi
            if (!AppendRel32Jump(code, stubBase, target + hook.length) ||
                !PatchTarget(hook, code, kExpected))
            {
                VirtualFree(hook.stub, 0, MEM_RELEASE);
                return false;
            }
            g_markerHooks.push_back(hook);
            return true;
        }

        bool InstallAuthoritativeSetPinHook(uintptr_t target)
        {
            static const uint8_t kExpected[16] = {
                0xC5, 0xF8, 0x10, 0x87, 0xB0, 0x05, 0x00, 0x00,
                0xC5, 0xF8, 0x11, 0x83, 0xF8, 0x01, 0x00, 0x00
            };
            InlineHook hook{ target, 16 };
            if (memcmp(reinterpret_cast<const void*>(target), kExpected, hook.length) != 0)
                return false;

            hook.stub = AllocateNear(target, 160);
            if (hook.stub == nullptr) return false;

            const auto stubBase = reinterpret_cast<uintptr_t>(hook.stub);
            std::vector<uint8_t> code;

            // pushfq, push rax, push rcx, push rdx
            code.push_back(0x9C);
            code.push_back(0x50);
            code.push_back(0x51);
            code.push_back(0x52);

            // mov rax, rbx (authoritative destination marker controller)
            AppendBytes(code, { 0x48, 0x89, 0xD8 });

            // mov rcx, &g_destMarkerController; mov [rcx], rax
            AppendBytes(code, { 0x48, 0xB9 });
            AppendVal(code, reinterpret_cast<uintptr_t>(&g_destMarkerController));
            AppendBytes(code, { 0x48, 0x89, 0x01 });

            // mov rax, [rdi + 0x5B0] (X, Y floats)
            AppendBytes(code, { 0x48, 0x8B, 0x87, 0xB0, 0x05, 0x00, 0x00 });

            // mov rcx, &g_destMarkerXY; mov [rcx], rax
            AppendBytes(code, { 0x48, 0xB9 });
            AppendVal(code, reinterpret_cast<uintptr_t>(&g_destMarkerXY));
            AppendBytes(code, { 0x48, 0x89, 0x01 });

            // mov eax, [rdi + 0x5B8] (Z float)
            AppendBytes(code, { 0x8B, 0x87, 0xB8, 0x05, 0x00, 0x00 });

            // mov rcx, &g_destMarkerZ; mov [rcx], eax
            AppendBytes(code, { 0x48, 0xB9 });
            AppendVal(code, reinterpret_cast<uintptr_t>(&g_destMarkerZ));
            AppendBytes(code, { 0x89, 0x01 });

            // mov rcx, &g_destMarkerHasCoords; mov byte ptr [rcx], 1
            AppendBytes(code, { 0x48, 0xB9 });
            AppendVal(code, reinterpret_cast<uintptr_t>(&g_destMarkerHasCoords));
            AppendBytes(code, { 0xC6, 0x01, 0x01 });

            // mov rcx, &g_destMarkerPinLogged; mov byte ptr [rcx], 1
            AppendBytes(code, { 0x48, 0xB9 });
            AppendVal(code, reinterpret_cast<uintptr_t>(&g_destMarkerPinLogged));
            AppendBytes(code, { 0xC6, 0x01, 0x01 });

            // pop rdx, pop rcx, pop rax, popfq
            code.push_back(0x5A);
            code.push_back(0x59);
            code.push_back(0x58);
            code.push_back(0x9D);

            // original instructions:
            // vmovups xmm0, [rdi + 0x5B0]
            AppendBytes(code, { 0xC5, 0xF8, 0x10, 0x87, 0xB0, 0x05, 0x00, 0x00 });
            // vmovups [rbx + 0x1F8], xmm0
            AppendBytes(code, { 0xC5, 0xF8, 0x11, 0x83, 0xF8, 0x01, 0x00, 0x00 });

            if (!AppendRel32Jump(code, stubBase, target + hook.length) ||
                !PatchTarget(hook, code, kExpected))
            {
                VirtualFree(hook.stub, 0, MEM_RELEASE);
                return false;
            }
            g_markerHooks.push_back(hook);
            return true;
        }

        bool InstallAuthoritativeClearPinHook(uintptr_t target)
        {
            static const uint8_t kExpected[16] = {
                0x66, 0xC7, 0x87, 0xED, 0x01, 0x00, 0x00, 0x00, 0x03,
                0xC6, 0x87, 0xEF, 0x01, 0x00, 0x00, 0x00
            };
            InlineHook hook{ target, 16 };
            if (memcmp(reinterpret_cast<const void*>(target), kExpected, hook.length) != 0)
                return false;

            hook.stub = AllocateNear(target, 128);
            if (hook.stub == nullptr) return false;

            const auto stubBase = reinterpret_cast<uintptr_t>(hook.stub);
            std::vector<uint8_t> code;

            // pushfq, push rax, push rcx
            code.push_back(0x9C);
            code.push_back(0x50);
            code.push_back(0x51);

            // mov rcx, &g_destMarkerController; mov qword ptr [rcx], 0
            AppendBytes(code, { 0x48, 0xB9 });
            AppendVal(code, reinterpret_cast<uintptr_t>(&g_destMarkerController));
            AppendBytes(code, { 0x48, 0xC7, 0x01, 0x00, 0x00, 0x00, 0x00 });

            // mov rcx, &g_destMarkerHasCoords; mov byte ptr [rcx], 0
            AppendBytes(code, { 0x48, 0xB9 });
            AppendVal(code, reinterpret_cast<uintptr_t>(&g_destMarkerHasCoords));
            AppendBytes(code, { 0xC6, 0x01, 0x00 });

            // mov rcx, &g_destMarkerClearLogged; mov byte ptr [rcx], 1
            AppendBytes(code, { 0x48, 0xB9 });
            AppendVal(code, reinterpret_cast<uintptr_t>(&g_destMarkerClearLogged));
            AppendBytes(code, { 0xC6, 0x01, 0x01 });

            // pop rcx, pop rax, popfq
            code.push_back(0x59);
            code.push_back(0x58);
            code.push_back(0x9D);

            // original instructions:
            // mov word ptr [rdi + 0x1ED], 0x300
            AppendBytes(code, { 0x66, 0xC7, 0x87, 0xED, 0x01, 0x00, 0x00, 0x00, 0x03 });
            // mov byte ptr [rdi + 0x1EF], 0
            AppendBytes(code, { 0xC6, 0x87, 0xEF, 0x01, 0x00, 0x00, 0x00 });

            if (!AppendRel32Jump(code, stubBase, target + hook.length) ||
                !PatchTarget(hook, code, kExpected))
            {
                VirtualFree(hook.stub, 0, MEM_RELEASE);
                return false;
            }
            g_markerHooks.push_back(hook);
            return true;
        }

        void RemoveMarkerHooks()
        {
            mem::RemoveHook(&g_setDestMarkerTarget);
            g_destMarkerController.store(0, std::memory_order_relaxed);
            g_destMarkerHasCoords.store(false, std::memory_order_relaxed);
            g_authoritativeHooksInstalled = false;

            for (auto it = g_markerHooks.rbegin(); it != g_markerHooks.rend(); ++it)
            {
                ThreadSuspender suspension;
                if (!suspension.SuspendOthersAvoiding(it->target, it->length))
                    continue;
                auto* target = reinterpret_cast<uint8_t*>(it->target);
                int32_t relative = 0;
                if (target[0] != 0xE9) continue;
                memcpy(&relative, target + 1, sizeof(relative));
                if (it->target + 5 + relative != reinterpret_cast<uintptr_t>(it->stub))
                    continue;

                DWORD oldProtect = 0;
                if (VirtualProtect(reinterpret_cast<void*>(it->target), it->length,
                                   PAGE_EXECUTE_READWRITE, &oldProtect))
                {
                    memcpy(reinterpret_cast<void*>(it->target), it->original.data(), it->length);
                    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(it->target), it->length);
                    DWORD ignored = 0;
                    VirtualProtect(reinterpret_cast<void*>(it->target), it->length, oldProtect, &ignored);
                }
                if (it->stub)
                {
                    VirtualFree(it->stub, 0, MEM_RELEASE);
                    it->stub = nullptr;
                }
            }
            g_markerHooks.clear();
        }

        void ServiceProtectionExpiry()
        {
            const uint64_t deadline = g_markerProtectDeadline.load(std::memory_order_relaxed);
            if (deadline != 0 && GetTickCount64() >= deadline)
            {
                g_markerProtectFlag.store(0, std::memory_order_release);
                g_markerProtectDeadline.store(0, std::memory_order_relaxed);
            }

            if (g_destMarkerPinLogged.exchange(0, std::memory_order_acq_rel) != 0)
            {
                float x = 0.0f, y = 0.0f, z = 0.0f;
                uint64_t xy = g_destMarkerXY.load(std::memory_order_acquire);
                uint32_t zBits = g_destMarkerZ.load(std::memory_order_acquire);
                memcpy(&x, &xy, 4);
                memcpy(&y, reinterpret_cast<const char*>(&xy) + 4, 4);
                memcpy(&z, &zBits, 4);
                const uintptr_t ctrl = g_destMarkerController.load(std::memory_order_acquire);
                LOG_OK("teleport: destination marker pin set (authoritative)! ctrl=0x%p coords=(%.2f, %.2f, %.2f)",
                       reinterpret_cast<void*>(ctrl), x, y, z);
            }

            if (g_destMarkerClearLogged.exchange(0, std::memory_order_acq_rel) != 0)
            {
                LOG_INFO("teleport: destination marker pin cleared.");
            }
        }

        bool InitMarkerSubsystem()
        {
            g_markerReady = false;
            g_markerProtectionReady = false;
            g_authoritativeHooksInstalled = false;
            g_markerProtectDeadline.store(0, std::memory_order_relaxed);
            g_markerPlayer.store(0, std::memory_order_relaxed);
            g_markerProtectFlag.store(0, std::memory_order_relaxed);
            g_protectionStartTime.store(0, std::memory_order_relaxed);
            g_markerCachedCandidate = -1;
            g_destMarkerController.store(0, std::memory_order_relaxed);
            g_destMarkerHasCoords.store(false, std::memory_order_relaxed);
            g_destMarkerPinLogged.store(0, std::memory_order_relaxed);
            g_destMarkerClearLogged.store(0, std::memory_order_relaxed);
            g_destMarkerExpectedRet = 0;
            g_markerOriginAddress = 0;
            g_legacyMarkerOriginGlobal = 0;
            g_originOffsetGlobal = 0;
            g_originSectorXGlobal = 0;
            g_originSectorZGlobal = 0;
            g_resolvedWorldOrigin = { 0.0f, 0.0f, 0.0f };
            g_raycastWorldFn = nullptr;
            g_raycastPhysicsWorld = 0;
            g_autoGround = {};
            g_cancelAutoGround.store(false, std::memory_order_relaxed);

            for (auto& slot : g_markerCandidates)
            {
                slot.writer.store(0, std::memory_order_relaxed);
                slot.valid.store(0, std::memory_order_relaxed);
            }

            // 0. Resolve Destination Marker UI Global (authoritative map waypoint read from UI state)
            g_markerDestinationGlobal = 0;
            const auto destinationRefs = mem::FindAllMatches(kSig_DestinationMarker_GlobalRef, 2);
            if (!destinationRefs.empty())
            {
                g_markerDestinationGlobal = mem::ResolveRipAt(destinationRefs.front(), 7);
                LOG_OK("teleport: destination marker UI global resolved to 0x%p (from %s).",
                       reinterpret_cast<void*>(g_markerDestinationGlobal), kSig_DestinationMarker_GlobalRef);
            }

            // 1. Install Authoritative Destination Marker Set Hook (sub_14374FA00)
            const uintptr_t authSetPin = mem::FindPattern(kSig_Authoritative_SetPin);
            if (authSetPin)
            {
                if (InstallAuthoritativeSetPinHook(authSetPin))
                {
                    g_authoritativeHooksInstalled = true;
                    LOG_OK("teleport: authoritative destination pin setter hooked @ 0x%p.",
                           reinterpret_cast<void*>(authSetPin));
                }
                else
                {
                    LOG_WARN("teleport: authoritative destination pin setter hook failed.");
                }
            }

            // 1. Resolve Destination Marker Dispatcher to identify the specific return address
            const uintptr_t dispMatch = mem::FindPattern(kSig_SetDestinationMarker_Dispatcher);
            if (dispMatch)
            {
                // In dispatcher: C6 44 24 28 0C FF 90 48 05 00 00 48 85 C0 0F 84 ?? ?? ?? ?? 48 8B D6 48 8B C8 E8
                // Offset of E8 (call 0xd63c90) is +26. Return address is +26 + 5 = +31 (0x1F).
                g_destMarkerExpectedRet = dispMatch + 31;
                LOG_OK("teleport: destination marker dispatcher resolved (call at 0x%p, expectedRet=0x%p).",
                       reinterpret_cast<void*>(dispMatch + 26), reinterpret_cast<void*>(g_destMarkerExpectedRet));
            }
            else
            {
                LOG_WARN("teleport: destination marker dispatcher signature not found.");
            }

            // 2. Hook SetDestinationMarker (sub_140D63C90)
            if (!mem::InstallHook("teleport: destination-marker-setter", kSig_SetDestinationMarker_Fn,
                                  "native destination marker hook failed",
                                  &hkSetDestinationMarker, &oSetDestinationMarker, &g_setDestMarkerTarget))
            {
                mem::InstallHook("teleport: destination-marker-setter legacy", kSig_SetDestinationMarker_Legacy,
                                 "legacy native destination marker hook failed",
                                 &hkSetDestinationMarker, &oSetDestinationMarker, &g_setDestMarkerTarget);
            }

            // 3. Resolve marker origins for candidate fallback
            const auto origins = mem::FindAllMatches(kSig_MarkerOriginPrefix, 64);
            if (!origins.empty())
            {
                std::unordered_map<uintptr_t, size_t> originVotes;
                for (const uintptr_t hit : origins)
                {
                    int32_t displacement = 0;
                    memcpy(&displacement, reinterpret_cast<const void*>(hit + 4), sizeof(displacement));
                    const uintptr_t resolved = hit + 8 + displacement;
                    if (resolved >= kMinPointer)
                    {
                        originVotes[resolved]++;
                    }
                }

                uintptr_t origin = 0;
                size_t maxVotes = 0;
                for (const auto& [cand, count] : originVotes)
                {
                    if (count > maxVotes)
                    {
                        maxVotes = count;
                        origin = cand;
                    }
                }
                g_legacyMarkerOriginGlobal = origin;
                if (g_legacyMarkerOriginGlobal)
                {
                    LOG_OK("teleport: legacy marker origin address resolved to 0x%p (%zu votes).",
                           reinterpret_cast<void*>(g_legacyMarkerOriginGlobal), maxVotes);
                }
            }

            // 3b. Resolve TU 2.07+ authoritative world-origin sector globals (int16 secX/secZ * 1000 + offset).
            if (core::GetGameVersion().revision >= 4014 && mem::CountMatches(kSig_OriginSector_TU207, 2) == 1)
            {
                const uintptr_t secMatch = mem::FindPattern(kSig_OriginSector_TU207);
                if (secMatch)
                {
                    g_originOffsetGlobal  = mem::ResolveRipAt(secMatch + 0x00, 8);
                    g_originSectorXGlobal = mem::ResolveRipAt(secMatch + 0x18, 7);
                    g_originSectorZGlobal = mem::ResolveRipAt(secMatch + 0x1F, 8);
                    LOG_OK("teleport: TU 2.07 origin sector globals resolved (off=0x%p, secX=0x%p, secZ=0x%p).",
                           reinterpret_cast<void*>(g_originOffsetGlobal),
                           reinterpret_cast<void*>(g_originSectorXGlobal),
                           reinterpret_cast<void*>(g_originSectorZGlobal));
                }
            }

            // 3c. Resolve TU 2.07+ native world-space physics raycast for instant direct-to-ground landing.
            if (core::GetGameVersion().revision >= 4014 && mem::CountMatches(kSig_RaycastWorld_TU207, 2) == 1)
            {
                const uintptr_t rayFn = mem::FindPattern(kSig_RaycastWorld_TU207);
                if (rayFn)
                {
                    g_raycastWorldFn = reinterpret_cast<RaycastWorld_t>(rayFn);
                    g_raycastPhysicsWorld = mem::ResolveRipAt(rayFn + kOff_RaycastWorld_PhysicsObjRip, 7);
                    LOG_OK("teleport: TU 2.07 native ground raycast resolved @ 0x%p (world=0x%p).",
                           reinterpret_cast<void*>(rayFn),
                           reinterpret_cast<void*>(g_raycastPhysicsWorld));
                }
            }
            // Point marker origin reads at our continuously synced live world origin
            // (derived from the player's own transform sector+local vs physics pos, with engine sector fallback).
            g_markerOriginAddress = reinterpret_cast<uintptr_t>(&g_resolvedWorldOrigin);

            // 4. Install candidate inline hooks
            const auto players = mem::FindAllMatches(kSig_MarkerPlayer, 2);
            const auto markers = mem::FindAllMatches(kSig_MarkerPattern, 16);
            const auto protections = mem::FindAllMatches(kSig_MarkerProtection, 2);

            if (players.size() == 1)
            {
                if (!InstallMarkerPlayerHook(players.front() + 3))
                    LOG_WARN("teleport: marker player hook failed (fallback to move-owner).");
            }

            size_t installedHooks = 0;
            for (size_t i = 0; i < markers.size(); ++i)
            {
                if (InstallMarkerHook(markers[i] + 4, g_markerCandidates[i]))
                {
                    ++installedHooks;
                }
                else
                {
                    LOG_WARN("teleport: marker hook index %zu skipped (best-effort).", i);
                }
            }

            if (protections.size() == 1)
                g_markerProtectionReady = InstallMarkerProtectionHook(protections.front());

            g_markerReady = (g_markerDestinationGlobal != 0 || g_authoritativeHooksInstalled || g_setDestMarkerTarget != nullptr || installedHooks > 0);
            LOG_OK("teleport: map marker teleport subsystem initialized (destUI=0x%p, authHooks=%s, destMarkerHook=%s, hooks=%zu/%zu, ready=%s).",
                   reinterpret_cast<void*>(g_markerDestinationGlobal),
                   g_authoritativeHooksInstalled ? "yes" : "no",
                   g_setDestMarkerTarget ? "yes" : "no",
                   installedHooks, markers.size(),
                   g_markerReady ? "yes" : "no");
            return g_markerReady;
        }

        bool FiniteCoordinate(const Vec3& value)
        {
            if (!std::isfinite(value.x) || !std::isfinite(value.y) || !std::isfinite(value.z))
                return false;
            if (std::abs(value.x) > kMarker_CoordLimit || std::abs(value.y) > kMarker_CoordLimit ||
                std::abs(value.z) > kMarker_CoordLimit)
                return false;
            return true;
        }

        bool ValidMarker(const Vec3& value)
        {
            return FiniteCoordinate(value) && (value.x != 0.0f || value.y != 0.0f || value.z != 0.0f);
        }

        bool ReadMarkerCandidate(size_t index, Vec3& value, uint64_t& outSeq)
        {
            if (index >= g_markerCandidates.size()) return false;
            CandidateSlot& slot = g_markerCandidates[index];
            uint32_t expected = 0;
            if (!slot.writer.compare_exchange_strong(expected, 1, std::memory_order_acquire, std::memory_order_relaxed))
                return false;
            const bool valid = (slot.valid.load(std::memory_order_relaxed) != 0);
            const uint64_t xy = slot.xyBits.load(std::memory_order_relaxed);
            const uint32_t z = slot.zBits.load(std::memory_order_relaxed);
            outSeq = slot.seq.load(std::memory_order_relaxed);
            slot.writer.store(0, std::memory_order_release);
            if (!valid) return false;
            memcpy(&value.x, &xy, sizeof(xy));
            memcpy(&value.z, &z, sizeof(z));
            return ValidMarker(value);
        }

        bool FindActiveMarker(Vec3& marker)
        {
            if (core::GetGameVersion().revision == 4014 || core::GetGameVersion().revision == 4090)
            {
                // A cleared/unreadable native waypoint is final: movement and
                // route captures must never resurrect it as a manual map pin.
                MapMarkerPosition current{};
                if (!ReadCurrentMapMarker(g_markerDestinationGlobal, &ReadMarkerPointer,
                                          &ReadMarkerPosition, current)) return false;
                marker = {current.x, current.y, current.z};
                return true;
            }
            if (g_markerDestinationGlobal != 0)
            {
                MapMarkerPosition current{};
                if (ReadCurrentMapMarker(g_markerDestinationGlobal, &ReadMarkerPointer,
                                         &ReadMarkerPosition, current))
                {
                    marker = { current.x, current.y, current.z };
                    return true;
                }
            }

            const uintptr_t ctrl = g_destMarkerController.load(std::memory_order_acquire);
            if (ctrl >= kMinPointer)
            {
                uint8_t active = 0;
                const bool hasActiveFlag = (Read8(ctrl + kOff_DestMarker_Active, &active) && active != 0);
                const bool hasCoords = g_destMarkerHasCoords.load(std::memory_order_acquire);
                if (hasActiveFlag || hasCoords)
                {
                    if (hasCoords)
                    {
                        uint64_t xy = g_destMarkerXY.load(std::memory_order_acquire);
                        uint32_t zBits = g_destMarkerZ.load(std::memory_order_acquire);
                        memcpy(&marker.x, &xy, 8);
                        memcpy(&marker.z, &zBits, 4);
                        if (ValidMarker(marker) && (std::abs(marker.x) >= 2.0f || std::abs(marker.z) >= 2.0f))
                            return true;
                    }
                    float x = 0.0f, y = 0.0f, z = 0.0f;
                    if (ReadFloat(ctrl + kOff_DestMarker_Coord3D, &x) &&
                        ReadFloat(ctrl + kOff_DestMarker_Coord3D + 4, &y) &&
                        ReadFloat(ctrl + kOff_DestMarker_Coord3D + 8, &z))
                    {
                        Vec3 v{ x, y, z };
                        if (ValidMarker(v) && (std::abs(v.x) >= 2.0f || std::abs(v.z) >= 2.0f))
                        {
                            marker = v;
                            return true;
                        }
                    }
                    if (ReadFloat(ctrl + kOff_DestMarker_X, &x) &&
                        ReadFloat(ctrl + kOff_DestMarker_Y, &y) &&
                        ReadFloat(ctrl + kOff_DestMarker_Z, &z))
                    {
                        Vec3 v{ x, y, z };
                        if (ValidMarker(v) && (std::abs(v.x) >= 2.0f || std::abs(v.z) >= 2.0f))
                        {
                            marker = v;
                            return true;
                        }
                    }
                }
            }
            else if (g_destMarkerHasCoords.load(std::memory_order_acquire))
            {
                uint64_t xy = g_destMarkerXY.load(std::memory_order_acquire);
                uint32_t zBits = g_destMarkerZ.load(std::memory_order_acquire);
                memcpy(&marker.x, &xy, 8);
                memcpy(&marker.z, &zBits, 4);
                if (ValidMarker(marker) && (std::abs(marker.x) >= 2.0f || std::abs(marker.z) >= 2.0f))
                    return true;
            }

            // Candidate fallback (navigation route capture)
            uint64_t bestSeq = 0;
            Vec3 bestMarker{};
            bool found = false;

            for (size_t i = 0; i < g_markerCandidates.size(); ++i)
            {
                Vec3 cand{};
                uint64_t seq = 0;
                if (ReadMarkerCandidate(i, cand, seq))
                {
                    if (!found || seq >= bestSeq)
                    {
                        bestSeq = seq;
                        bestMarker = cand;
                        found = true;
                    }
                }
            }
            if (found)
            {
                marker = bestMarker;
                return true;
            }
            return false;
        }

        bool PendingMapMarkerCurrent()
        {
            if ((core::GetGameVersion().revision != 4014 && core::GetGameVersion().revision != 4090) ||
                !g_pendingFromMapMarker.load(std::memory_order_relaxed)) return true;
            Vec3 current{};
            return FindActiveMarker(current) &&
                current.x == g_pendingMarkerX.load(std::memory_order_relaxed) &&
                current.y == g_pendingMarkerY.load(std::memory_order_relaxed) &&
                current.z == g_pendingMarkerZ.load(std::memory_order_relaxed);
        }

        void ClearActiveMarker()
        {
            for (auto& slot : g_markerCandidates)
            {
                slot.valid.store(0, std::memory_order_relaxed);
                slot.xyBits.store(0, std::memory_order_relaxed);
                slot.zBits.store(0, std::memory_order_relaxed);
            }
        }

        // Calls a data-table resolver (game thread only - it lazy-loads the
        // row from the data table on first touch).
        uintptr_t CallTableResolver(TableResolve_t fn, uint32_t key)
        {
            if (!fn) return 0;
            __try { return fn(&key, key); }
            __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
        }

        uintptr_t Registry()
        {
            uintptr_t r = 0;
            if (g_registryGlobal && ReadPtr(g_registryGlobal, &r) && r >= kMinPointer) return r;
            return 0;
        }

        uintptr_t ResolveCatalogRow(TableResolve_t legacy, InfoTableGetter getter,
                                    uintptr_t table, const InfoTableView& view, uint32_t key)
        {
            if (!g_modernTravel) return CallTableResolver(legacy, key);
            if (!getter || key >= view.count) return 0;
            const uintptr_t resident = view.Row(key);
            if (resident) return resident;
            __try { return getter(table, key); }
            __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
        }


        bool ReadCatalogPosition(uintptr_t node, float pos[3])
        {
            if (!g_modernTravel)
                return ReadVec3(node + (g_wideLegacyNodes ? kOff_Node_Position : kOff_Node_Position_Legacy), pos);
            if (!g_nodeTransform) return false;
            // Native travel combines the world and teleport-offset transforms.
            float transform[10]{};
            __try
            {
                if (g_nodeTransform(node, transform) != reinterpret_cast<uintptr_t>(transform)) return false;
                constexpr size_t first = kOff_NodeTransform_Position_TU207 / sizeof(float);
                pos[0] = transform[first];
                pos[1] = transform[first + 1];
                pos[2] = transform[first + 2];
            }
            __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
            return std::isfinite(pos[0]) && std::isfinite(pos[1]) && std::isfinite(pos[2]);
        }

        bool FindModernScene(uintptr_t table, uint32_t hash, uint32_t sceneCount, uint32_t& scene)
        {
            uint32_t buckets = 0, size = 0;
            uintptr_t bucketArray = 0, entries = 0;
            if (!Read32(table + kOff_SceneTable_KeyBucketCount_TU207, &buckets) ||
                !Read32(table + kOff_SceneTable_KeySize_TU207, &size) ||
                buckets == 0 || buckets > 100000 || size == 0 || size > 1000000 ||
                !ReadPtr(table + kOff_SceneTable_KeyBuckets_TU207, &bucketArray) ||
                !ReadPtr(table + kOff_SceneTable_KeyEntries_TU207, &entries) ||
                !mem::IsValidUserPtr(bucketArray) || !mem::IsValidUserPtr(entries) ||
                buckets > (mem::kMaxPointer - bucketArray) / kLvlBucket_Stride ||
                size > (mem::kMaxPointer - entries) / sizeof(uintptr_t)) return false;
            const uintptr_t bucket = bucketArray + kLvlBucket_Stride * (hash % buckets);
            uint32_t count = 0;
            if (!Read32(bucket, &count) || count > 31) return false;
            for (uint32_t i = 0; i < count; ++i)
            {
                const uintptr_t pair = bucket + kOff_LvlBucket_Pairs + 8ull * i;
                uint32_t key = 0, index = 0, storedKey = 0;
                uintptr_t entry = 0;
                if (!Read32(pair, &key) || key != hash || !Read32(pair + 4, &index) || index >= size ||
                    !ReadPtr(entries + 8ull * index, &entry) || !mem::IsValidUserPtr(entry) ||
                    !Read32(entry + 4, &storedKey) || storedKey != hash ||
                    !Read32(entry + 8, &scene)) continue;
                return scene < sceneCount;
            }
            return false;
        }

        void DispatchQueuedTravel(int scene, int index)
        {
            if (!g_travelFn || scene < 0 || index < 0) return;
            if (g_modernTravel)
            {
                const uintptr_t reg = Registry();
                InfoTableView table;
                if (!ReadInfoTable(reg, table, true) || static_cast<uint32_t>(scene) >= table.count) return;
                const uintptr_t row = ResolveCatalogRow(nullptr, g_sceneGetter, reg, table, static_cast<uint32_t>(scene));
                uint32_t count = 0;
                uint8_t blocked = 0;
                if (!mem::IsValidUserPtr(row) || !Read32(row + kOff_SceneDesc_NodeCount_TU207, &count) ||
                    static_cast<uint32_t>(index) >= count ||
                    !Read8(row + kOff_SceneDesc_IsBlocked_TU207, &blocked) || blocked) return;
            }
            __try { g_travelFn(nullptr, scene, static_cast<unsigned int>(index), 0); }
            __except (EXCEPTION_EXECUTE_HANDLER) {}
        }

        // The gimmick object's first std::string (inline or heap) is the node's
        // sector key - the cheap per-node label for the POI browser.
        std::string ReadNodeLabel(uintptr_t gimmick)
        {
            if (gimmick < kMinPointer) return std::string();
            char buf[80];
            uintptr_t p = 0;
            if (ReadPtr(gimmick, &p) && ReadCString(p, buf, sizeof(buf))) return std::string(buf);
            if (ReadCString(gimmick, buf, sizeof(buf))) return std::string(buf);
            return std::string();
        }

        // --- Named area boxes (FieldLevelNameTableInfo) ---------------------

        // Level names that are streaming/technical chunks, not places.
        bool IsNoiseAreaName(const char* s)
        {
            static const char* kSkip[] = {
                "sector_", "fx_", "TerrainHeight_", "RoadLevel", "ExportRoadLevel",
                "TwoLaneTrafficLight", "GameRoadLevel",
            };
            for (const char* p : kSkip)
                if (strncmp(s, p, strlen(p)) == 0) return true;
            return false;
        }

        // Builds the global list of named area boxes. Game thread only.
        void BuildAreaBoxes()
        {
            if (g_areaBoxesBuilt) return;
            if (!(g_modernTravel ? g_lvlGetter != nullptr : g_lvlResolver != nullptr) || !g_lvlRegistryGlobal) return;

            uintptr_t reg = 0;
            if (!ReadPtr(g_lvlRegistryGlobal, &reg) || reg < kMinPointer) return;
            InfoTableView table;
            uint32_t fieldCount = 0;
            if (g_modernTravel)
            {
                if (!ReadInfoTable(reg, table, true)) return;
                fieldCount = table.count;
            }
            else if (!Read32(reg + kOff_Registry_SceneCount, &fieldCount)) return;
            if (fieldCount == 0 || fieldCount > 4096) return;
            g_areaBoxesBuilt = true;
            const uintptr_t nameOffset = g_modernTravel ? kOff_LvlEntry_Name_TU207 : kOff_LvlEntry_Name;
            const uintptr_t boxOffset = g_modernTravel ? kOff_LvlEntry_Box_TU207 : kOff_LvlEntry_Box;
            const uintptr_t sectorOffset = g_modernTravel ? kOff_LvlEntry_IsSector_TU207 : kOff_LvlEntry_IsSector;

            for (uint32_t f = 0; f < fieldCount; ++f)
            {
                const uintptr_t row = ResolveCatalogRow(g_lvlResolver, g_lvlGetter, reg, table, f);
                if (row < kMinPointer) continue;

                uint32_t buckets = 0, size = 0;
                if (!Read32(row + kOff_LvlRow_BucketCount, &buckets) ||
                    !Read32(row + kOff_LvlRow_Size, &size))
                    continue;
                if (buckets == 0 || buckets > 100000 || size == 0 || size > 1000000)
                    continue;
                uintptr_t bArr = 0, eArr = 0;
                if (!ReadPtr(row + kOff_LvlRow_Buckets, &bArr) || !mem::IsValidUserPtr(bArr) ||
                    buckets > (mem::kMaxPointer - bArr) / kLvlBucket_Stride) continue;
                if (!ReadPtr(row + kOff_LvlRow_Entries, &eArr) || !mem::IsValidUserPtr(eArr) ||
                    size > (mem::kMaxPointer - eArr) / sizeof(uintptr_t)) continue;

                for (uint32_t b = 0; b < buckets; ++b)
                {
                    const uintptr_t bucket = bArr + kLvlBucket_Stride * b;
                    uint32_t n = 0;
                    if (!Read32(bucket, &n) || n == 0 || n > 31) continue;
                    for (uint32_t k = 0; k < n; ++k)
                    {
                        uint32_t idx = 0;
                        if (!Read32(bucket + kOff_LvlBucket_Pairs + 8ull * k + 4, &idx) || idx >= size) continue;
                        uintptr_t e = 0;
                        if (!ReadPtr(eArr + 8ull * idx, &e) || e < kMinPointer) continue;

                        uint8_t isSector = 0;
                        if (!Read8(e + sectorOffset, &isSector) || isSector) continue;

                        char name[96];
                        if (!ReadEngineString(e + nameOffset, name, sizeof(name))) continue;
                        if (IsNoiseAreaName(name)) continue;

                        float box[6];
                        bool ok = ReadVec3(e + boxOffset, box) &&
                                  ReadVec3(e + boxOffset + 12, box + 3);
                        if (!ok) continue;
                        bool sane = true;
                        for (float v : box) if (!(v > -200000.0f && v < 200000.0f)) { sane = false; break; }
                        if (!sane || box[0] > box[3] || box[1] > box[4] || box[2] > box[5]) continue;

                        AreaBox ab;
                        ab.mn[0] = box[0]; ab.mn[1] = box[1]; ab.mn[2] = box[2];
                        ab.mx[0] = box[3]; ab.mx[1] = box[4]; ab.mx[2] = box[5];
                        ab.name  = name;
                        g_areaBoxes.push_back(std::move(ab));
                    }
                }
            }
        }

        // Smallest named box containing (x,z), with some vertical slack - the
        // game's own area name for a position.
        const AreaBox* AreaAt(float x, float y, float z)
        {
            const AreaBox* best = nullptr;
            float bestArea = 3.4e38f;
            for (const AreaBox& b : g_areaBoxes)
            {
                if (x < b.mn[0] || x > b.mx[0] || z < b.mn[2] || z > b.mx[2]) continue;
                if (y < b.mn[1] - 64.0f || y > b.mx[1] + 64.0f) continue;
                const float area = (b.mx[0] - b.mn[0]) * (b.mx[2] - b.mn[2]);
                if (area < bestArea) { bestArea = area; best = &b; }
            }
            return best;
        }

        // --- Curated fast-travel menu -----------------------------------------
        // The engine exposes ~150 gimmick scenes and 15k+ nodes (chests, ore
        // veins, quest bells, ...); most are noise. This table is a manual
        // allowlist built from a live raw-string dump: only a scene whose
        // _stringKey appears here is shown at all, and several raw scenes can
        // fold into one merged menu category. Every raw scene key must match
        // the engine's string EXACTLY - a game update that renames one
        // silently drops that scene from the menu until this table is
        // updated to match.
        enum class LabelMode
        {
            RegionMiddle,    // raw "<x>_<Tok>_<digits>" -> "{Region} #n" (per-region counter)
            RegionSuffix,    // raw "..._<Tok>" (last token) -> "{Region} {noun} #n" (per-region counter)
            RegionPrefix,    // raw "{prefix}<Tok>[_digits]" -> "{Region|token} {noun} #n" (per-token counter)
            LastToken,       // raw's last '_'-token, renamed via kBellRenames, no index
            Sequential,      // "{labelBase} #n", plain running counter, raw content ignored
            PerSceneName,    // fixed sceneName; "#n" appended only if the scene has >1 node
            RawPassthrough,  // keep whatever label the existing box/gimmick read already produced
        };

        struct SceneRule
        {
            const char* rawKey;     // exact scene _stringKey to match
            const char* category;   // destination (possibly merged) menu category
            LabelMode   mode;
            const char* noun;       // RegionSuffix / RegionPrefix: trailing word ("Artifact", "Boss")
            const char* prefix;     // RegionPrefix: literal prefix before the token ("BossRematch_")
            const char* sceneName;  // PerSceneName: this scene's fixed label ("Mine Fortress")
            const char* labelBase;  // Sequential: per-node prefix (defaults to `category` if null)
        };

        constexpr SceneRule kSceneRules[] = {
            { "AbyssRuins_Field",                        "Abyss Nexus (Land)",   LabelMode::RegionMiddle, nullptr,    nullptr,        nullptr,            nullptr },
            { "AbyssRuins_AbyssIsland",                  "Abyss Nexus (Abyss)",  LabelMode::Sequential,   nullptr,    nullptr,        nullptr,            "Abyss Nexus" },
            { "AbyssBridge_AbyssIsland",                 "Abyss Nexus (Abyss)",  LabelMode::Sequential,   nullptr,    nullptr,        nullptr,            "Abyss Nexus" },
            { "AbyssGate",                                "Abyss Gate",           LabelMode::Sequential,   nullptr,    nullptr,        nullptr,            "Abyss Gate" },
            { "Puzzle_StandStone",                        "Abyss Cresset",        LabelMode::Sequential,   nullptr,    nullptr,        nullptr,            "Abyss Cresset" },
            { "Adventure_StandStone",                     "Abyss Cresset",        LabelMode::Sequential,   nullptr,    nullptr,        nullptr,            "Abyss Cresset" },
            { "Challenge_Sealed_Artifact",                "Sealed Artifact",      LabelMode::RegionSuffix, "Artifact", nullptr,        nullptr,            nullptr },
            { "Quest_Bell",                               "Bells",                LabelMode::LastToken,    nullptr,    nullptr,        nullptr,            nullptr },
            { "Visione_Chip_Boss",                        "Boss Rematch",         LabelMode::RegionPrefix, "Boss",     "BossRematch_", nullptr,            nullptr },
            { "Vision_Chip",                              "Vision Memories",      LabelMode::Sequential,   nullptr,    nullptr,        nullptr,            "Memory" },
            { "Vision_Chip_Sector",                       "Vision Memories",      LabelMode::Sequential,   nullptr,    nullptr,        nullptr,            "Memory" },
            { "TreasureBox",                              "Treasure Box",         LabelMode::Sequential,   nullptr,    nullptr,        nullptr,            "Treasure Box" },
            { "TreasureBox_Sector",                       "Treasure Box",         LabelMode::Sequential,   nullptr,    nullptr,        nullptr,            "Treasure Box" },
            { "Neut_ATAG_Tunnel_Common",                  "A.T.A.G. Repair Shop", LabelMode::Sequential,   nullptr,    nullptr,        nullptr,            "Repair Shop" },
            { "Neut_ATAG_Tunnel_Defence",                 "A.T.A.G. Repair Shop", LabelMode::Sequential,   nullptr,    nullptr,        nullptr,            "Repair Shop" },
            { "Neut_ATAG_Tunnel_Tutorial",                "A.T.A.G. Repair Shop", LabelMode::Sequential,   nullptr,    nullptr,        nullptr,            "Repair Shop" },
            { "Marni_Teleportation_Gate_MineFortress",    "Teleportation Gate",   LabelMode::PerSceneName, nullptr,    nullptr,        "Mine Fortress",    nullptr },
            { "Marni_Teleportation_Gate_MarniLab",        "Teleportation Gate",   LabelMode::PerSceneName, nullptr,    nullptr,        "Marni Lab",        nullptr },
            { "Marni_Teleportation_Gate_BarrierFortress", "Teleportation Gate",   LabelMode::PerSceneName, nullptr,    nullptr,        "Barrier Fortress", nullptr },
            { "Marni_Teleportation_Gate_SecretBase",      "Teleportation Gate",   LabelMode::PerSceneName, nullptr,    nullptr,        "Secret Base",      nullptr },
            { "Marni_Teleportation_Gate_MarniMansion",    "Teleportation Gate",   LabelMode::PerSceneName, nullptr,    nullptr,        "Marni Mansion",    nullptr },
            { "Shop",                                     "Shop",                 LabelMode::RawPassthrough, nullptr, nullptr,        nullptr,            nullptr },

            // Resources - many level-index/variant scenes merge into one material.
            { "MineBlueStone_01", "Azurite Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Azurite Mine" },
            { "MineBlueStone_03", "Azurite Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Azurite Mine" },
            { "MineBlueStone_04", "Azurite Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Azurite Mine" },
            { "MineCopper_01", "Copper Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Copper Mine" },
            { "MineCopper_03", "Copper Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Copper Mine" },
            { "MineCopper_04", "Copper Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Copper Mine" },
            { "MineDiamond_01", "Diamond Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Diamond Mine" },
            { "MineDiamond_02", "Diamond Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Diamond Mine" },
            { "MineDiamond_04", "Diamond Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Diamond Mine" },
            { "MineGreenstone_01", "Epidote Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Epidote Mine" },
            { "MineGreenstone_02", "Epidote Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Epidote Mine" },
            { "MineGreenstone_04", "Epidote Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Epidote Mine" },
            { "MineIron_01", "Iron Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Iron Mine" },
            { "MineIron_02", "Iron Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Iron Mine" },
            { "MineIron_04", "Iron Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Iron Mine" },
            { "MineRedstone_01", "Bloodstone Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Bloodstone Mine" },
            { "MineRedstone_04", "Bloodstone Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Bloodstone Mine" },
            { "MineRuby_01", "Garnet Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Garnet Mine" },
            { "MineRuby_02", "Garnet Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Garnet Mine" },
            { "MineRuby_04", "Garnet Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Garnet Mine" },
            { "MineWhitestone_01", "Scolecite Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Scolecite Mine" },
            { "MineWhitestone_02", "Scolecite Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Scolecite Mine" },
            { "MineWhitestone_04", "Scolecite Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Scolecite Mine" },
            { "MineBismuth_01", "Bismuth Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Bismuth Mine" },
            { "MineBismuth_02", "Bismuth Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Bismuth Mine" },
            { "MineBismuth_04", "Bismuth Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Bismuth Mine" },
            { "SulfurStone_01", "Sulfur Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Sulfur Mine" },
            { "SulfurStone_02", "Sulfur Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Sulfur Mine" },
            { "SulfurStone_03", "Sulfur Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Sulfur Mine" },
            { "SulfurStone_04", "Sulfur Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Sulfur Mine" },
            { "Mercury",  "Mercury",      LabelMode::Sequential, nullptr, nullptr, nullptr, "Mercury" },
            { "Rubber",   "Rubber",       LabelMode::Sequential, nullptr, nullptr, nullptr, "Rubber" },
            { "Jijeongta_leaf", "Palmar Leaf",  LabelMode::Sequential, nullptr, nullptr, nullptr, "Palmar Leaf" },
            { "Opuntia",  "Prickly Pear", LabelMode::Sequential, nullptr, nullptr, nullptr, "Prickly Pear" },
            { "Chaya",    "Chaya",        LabelMode::Sequential, nullptr, nullptr, nullptr, "Chaya" },
            { "Ensete",   "Enset",        LabelMode::Sequential, nullptr, nullptr, nullptr, "Enset" },
            { "Chlorella","Green Algae",  LabelMode::Sequential, nullptr, nullptr, nullptr, "Green Algae" },
            { "Dulse",    "Red Seaweed",  LabelMode::Sequential, nullptr, nullptr, nullptr, "Red Seaweed" },
            { "Amaranth", "Amaranth",     LabelMode::Sequential, nullptr, nullptr, nullptr, "Amaranth" },
            { "Taro",     "Taro",         LabelMode::Sequential, nullptr, nullptr, nullptr, "Taro" },

            { "Vein_Minerals_South_Gold_Levelindex_01", "Gold Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Gold Mine" },
            { "Vein_Minerals_South_Gold_Levelindex_04", "Gold Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Gold Mine" },
            { "Vein_Minerals_South_Gold_Levelindex_05", "Gold Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Gold Mine" },
            { "Vein_Minerals_South_Gold_Levelindex_10", "Gold Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Gold Mine" },
            { "Vein_Minerals_North_Gold_Levelindex_02", "Gold Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Gold Mine" },
            { "Vein_Minerals_North_Gold_Levelindex_03", "Gold Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Gold Mine" },
            { "Vein_Minerals_Desert_Gold_Levelindex_06", "Gold Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Gold Mine" },
            { "Vein_Minerals_Desert_Gold_Levelindex_07", "Gold Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Gold Mine" },
            { "Vein_Minerals_Desert_Gold_Levelindex_08", "Gold Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Gold Mine" },
            { "Vein_Minerals_Desert_Gold_Levelindex_09", "Gold Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Gold Mine" },
            { "Vein_Minerals_Desert_Gold_Levelindex_11", "Gold Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Gold Mine" },
            { "Vein_Minerals_North_Silver_Levelindex_61", "Silver Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Silver Mine" },
            { "Vein_Minerals_South_Silver_Levelindex_62", "Silver Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Silver Mine" },
            { "Vein_Minerals_South_Silver_Levelindex_63", "Silver Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Silver Mine" },
            { "Vein_Minerals_South_Silver_Levelindex_64", "Silver Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Silver Mine" },
            { "Vein_Minerals_South_Silver_Levelindex_65", "Silver Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Silver Mine" },
            { "Vein_Minerals_South_Silver_Levelindex_66", "Silver Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Silver Mine" },
            { "Vein_Minerals_South_Silver_Levelindex_68", "Silver Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Silver Mine" },
            { "Vein_Minerals_South_Silver_Levelindex_69", "Silver Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Silver Mine" },
            { "Vein_Minerals_South_Silver_Levelindex_70", "Silver Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Silver Mine" },
            { "Vein_Minerals_Desert_Silver_Levelindex_67", "Silver Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Silver Mine" },
            { "Vein_Minerals_Desert_Silver_Levelindex_71", "Silver Mine", LabelMode::Sequential, nullptr, nullptr, nullptr, "Silver Mine" },
        };

        const SceneRule* FindSceneRule(const char* rawKey)
        {
            for (const SceneRule& r : kSceneRules)
                if (strcmp(r.rawKey, rawKey) == 0) return &r;
            return nullptr;
        }

        // A category's on-screen position follows the order its FIRST rule
        // appears in kSceneRules above, not raw engine scan order.
        int CategoryDeclRank(const std::string& name)
        {
            for (size_t i = 0; i < std::size(kSceneRules); ++i)
                if (name == kSceneRules[i].category) return static_cast<int>(i);
            return static_cast<int>(std::size(kSceneRules));
        }

        // Region codes used throughout the raw location strings
        // ("AbyssRuins_Her_0021", "Challenge_Sealed_Artifact_Del", ...).
        const char* PrettyRegionToken(const std::string& tok)
        {
            if (tok == "Her") return "Hernand";
            if (tok == "Dem") return "Demeniss";
            if (tok == "Del") return "Delesyia";
            if (tok == "Kwe") return "Kweiden";
            if (tok == "CD")  return "Crimson Desert";
            return nullptr;
        }

        // Manual per-value renames for LabelMode::LastToken (Bells).
        const char* RenameLastToken(const std::string& tok)
        {
            if (tok == "ScholastoneInstitute") return "Scholastone Institute";
            return nullptr;
        }

        // "AbyssRuins_CD_0001" -> "CD" (token between the 1st and 2nd '_').
        std::string MiddleToken(const std::string& raw)
        {
            const size_t a = raw.find('_');
            if (a == std::string::npos) return std::string();
            const size_t b = raw.find('_', a + 1);
            if (b == std::string::npos) return std::string();
            return raw.substr(a + 1, b - a - 1);
        }

        // "Challenge_Sealed_Artifact_Del" -> "Del" (token after the last '_').
        std::string LastToken(const std::string& raw)
        {
            const size_t p = raw.rfind('_');
            return p == std::string::npos ? raw : raw.substr(p + 1);
        }

        std::string NextIndexed(TpCategory& cat, const std::string& base)
        {
            char buf[16];
            snprintf(buf, sizeof(buf), " #%d", ++cat.counters[base]);
            return base + buf;
        }

        std::string ApplyLabelMode(TpCategory& cat, const SceneRule& rule,
                                   const std::string& raw, uint32_t sceneNodeCount)
        {
            switch (rule.mode)
            {
            case LabelMode::Sequential:
                return NextIndexed(cat, rule.labelBase ? rule.labelBase : cat.name);

            case LabelMode::RegionMiddle:
            {
                const std::string tok = MiddleToken(raw);
                const char* pretty = PrettyRegionToken(tok);
                return NextIndexed(cat, pretty ? pretty : (tok.empty() ? raw : tok));
            }

            case LabelMode::RegionSuffix:
            {
                const std::string tok = LastToken(raw);
                const char* pretty = PrettyRegionToken(tok);
                return NextIndexed(cat, std::string(pretty ? pretty : tok) + " " + rule.noun);
            }

            case LabelMode::RegionPrefix:
            {
                const size_t plen = strlen(rule.prefix);
                std::string tok;
                if (raw.compare(0, plen, rule.prefix) == 0)
                {
                    const std::string rest = raw.substr(plen);
                    const size_t us = rest.find('_');
                    tok = (us == std::string::npos) ? rest : rest.substr(0, us);
                }
                const char* pretty = PrettyRegionToken(tok);
                const std::string name = pretty ? pretty : (tok.empty() ? raw : tok);
                return NextIndexed(cat, name + " " + rule.noun);
            }

            case LabelMode::LastToken:
            {
                const std::string tok = LastToken(raw);
                const char* renamed = RenameLastToken(tok);
                return renamed ? renamed : tok;
            }

            case LabelMode::PerSceneName:
                return sceneNodeCount > 1 ? NextIndexed(cat, rule.sceneName) : std::string(rule.sceneName);

            case LabelMode::RawPassthrough:
            default:
                return raw;
            }
        }

        bool BuildCatalogGameThread()
        {
            const uintptr_t reg = Registry();
            if (!reg || !(g_modernTravel ? g_sceneGetter != nullptr : g_sceneResolver != nullptr)) return false;
            InfoTableView table;
            uint32_t sceneCount = 0;
            if (g_modernTravel)
            {
                if (!g_nodeTransform || !ReadInfoTable(reg, table, true)) return false;
                sceneCount = table.count;
            }
            else if (!Read32(reg + kOff_Registry_SceneCount, &sceneCount)) return false;
            if (sceneCount == 0 || sceneCount > 100000) return false;

            BuildAreaBoxes();

            std::vector<TpCategory> cats;

            const uint32_t candidates = g_modernTravel ? static_cast<uint32_t>(std::size(kSceneRules)) : sceneCount;
            for (uint32_t candidate = 0; candidate < candidates; ++candidate)
            {
                uint32_t s = candidate, sceneKey = 0;
                const SceneRule* rule = nullptr;
                if (g_modernTravel)
                {
                    rule = &kSceneRules[candidate];
                    if (!ResolveAuthoredInfoKeyInDescriptor(reg, rule->rawKey, sceneKey) ||
                        !FindModernScene(reg, sceneKey, sceneCount, s)) continue;
                }
                // All lazy loading stays inside the movement/game-thread hook.
                const uintptr_t d = ResolveCatalogRow(g_sceneResolver, g_sceneGetter, reg, table, s);
                if (!mem::IsValidUserPtr(d)) continue;
                if (g_modernTravel)
                {
                    uint32_t storedKey = 0;
                    if (!Read32(d, &storedKey) || storedKey != sceneKey) continue;
                }
                else
                {
                    char sceneKey[96]{};
                    if (!ReadEngineString(d + kOff_SceneDesc_StringKey, sceneKey, sizeof(sceneKey))) continue;
                    rule = FindSceneRule(sceneKey);
                    if (!rule) continue;
                }

                const uintptr_t countOffset = g_modernTravel ? kOff_SceneDesc_NodeCount_TU207 : kOff_SceneDesc_NodeCount;
                const uintptr_t arrayOffset = g_modernTravel ? kOff_SceneDesc_NodeArray_TU207 : kOff_SceneDesc_NodeArray;
                const uintptr_t blockedOffset = g_modernTravel ? kOff_SceneDesc_IsBlocked_TU207 : kOff_SceneDesc_IsBlocked;
                const uintptr_t teleportOffset = g_modernTravel ? kOff_SceneDesc_UseTeleport_TU207 : kOff_SceneDesc_UseTeleport;
                const uintptr_t nodeStride = g_modernTravel ? kNode_Stride_TU207 :
                    (g_wideLegacyNodes ? kNode_Stride : kNode_Stride_Legacy);
                uint32_t nc = 0;
                uintptr_t na = 0;
                uint8_t blocked = 0, useTeleport = 0;
                if (!Read32(d + countOffset, &nc) || nc == 0 || nc > 1000000 ||
                    !ReadPtr(d + arrayOffset, &na) || !mem::IsValidUserPtr(na) ||
                    nc > (mem::kMaxPointer - na) / nodeStride ||
                    !Read8(d + blockedOffset, &blocked) || blocked ||
                    !Read8(d + teleportOffset, &useTeleport)) continue;

                TpCategory* cat = nullptr;
                for (TpCategory& c : cats)
                    if (c.name == rule->category) { cat = &c; break; }
                if (!cat)
                {
                    cats.emplace_back();
                    cat = &cats.back();
                    cat->name = rule->category;
                }

                const uintptr_t aliasOffset = g_modernTravel ? kOff_Node_AliasName_TU207 : kOff_Node_AliasName;
                const uintptr_t levelOffset = g_modernTravel ? kOff_Node_LevelName_TU207 : kOff_Node_LevelName;
                for (uint32_t i = 0; i < nc; ++i)
                {
                    const uintptr_t node = na + nodeStride * i;
                    float pos[3] = { 0.0f, 0.0f, 0.0f };
                    if (!ReadCatalogPosition(node, pos)) continue;

                    // Raw per-node label, same source the manual mapping above
                    // was built from: the area-box name for a real fast-travel
                    // (_useTeleport) scene, or the gimmick's own string for a
                    // POI scene.
                    std::string raw;
                    if (useTeleport)
                    {
                        if (const AreaBox* box = AreaAt(pos[0], pos[1], pos[2]))
                            raw = box->name;
                    }
                    if (raw.empty())
                    {
                        char label[128]{};
                        if (ReadEngineString(node + aliasOffset, label, sizeof(label)) ||
                            ReadEngineString(node + levelOffset, label, sizeof(label)))
                            raw = label;
                    }
                    if (raw.empty())
                    {
                        char b[24];
                        snprintf(b, sizeof(b), "#%u", i);
                        raw = b;
                    }

                    TpNode n;
                    n.sceneId = static_cast<int>(s);
                    n.index   = static_cast<int>(i);
                    n.x = pos[0]; n.y = pos[1]; n.z = pos[2];
                    n.label   = ApplyLabelMode(*cat, *rule, raw, nc);
                    cat->nodes.push_back(std::move(n));
                }
            }

            cats.erase(std::remove_if(cats.begin(), cats.end(),
                [](const TpCategory& cat) { return cat.nodes.empty(); }), cats.end());
            if (cats.empty()) return false;

            std::stable_sort(cats.begin(), cats.end(),
                             [](const TpCategory& a, const TpCategory& b)
                             { return CategoryDeclRank(a.name) < CategoryDeclRank(b.name); });

            g_categories = std::move(cats);
            return true;
        }

        // Write a float to game memory by its bit pattern (Write32 takes the
        // raw dword; the proxy velocity fields are plain f32).
        void WriteFloat(uintptr_t addr, float f)
        {
            uint32_t bits = 0;
            memcpy(&bits, &f, sizeof(bits));
            Write32(addr, bits);
        }

        // Super Jump: scale the physics proxy's desired-velocity vector
        // (moveOwner+0xC0) BEFORE the integrator consumes it. Rising-only
        // (positive up-component above the threshold) so falling and walking
        // over steps are never amplified. A jump is a one-shot impulse, not
        // sustained per-frame scaling, so the fast/slow-path heuristic below
        // doesn't meaningfully apply to it.
        void ApplyJumpScaling(uintptr_t moveOwner)
        {
            const State& st = State::Get();
            if (!st.superJump || st.superJumpMult == 1.0f) return;

            const uintptr_t vel = moveOwner + kOff_MoveOwner_DesiredVel;
            float v[3];
            if (!ReadVec3(vel, v)) return;
            if (v[kIdx_MoveOwner_Up] <= kSuperJump_RiseThreshold) return;

            WriteFloat(vel + 4u * kIdx_MoveOwner_Up,
                       v[kIdx_MoveOwner_Up] * st.superJumpMult);
        }

        // Super Run: scale the locomotion servo's DRIVE VELOCITY at its
        // source, before the movement component feeds it to physics (see
        // offsets.h kSig_LocoStepper for why every downstream layer fails:
        // the servo measures the resulting displacement per tick and cancels
        // any velocity injected later). arg3 is the caller's stack vector,
        // rewritten fresh every sub-step - scaling it is stateless, nothing
        // to restore. Horizontal only: gravity rides in the vertical
        // component (~-55 while grounded) and must pass through unscaled.
        // Live-verified (Frida arg3 scaling): smooth at any multiplier,
        // uphill included.
        // Raw SEH-guarded float access for a pointer the game hands us
        // directly as an argument. This deliberately bypasses mem::Read32 /
        // Write32, whose kMinPointer (0x10000000) floor rejects the drive
        // vector outright: the engine passes a scratch buffer at a very low
        // address (~0x013FDD70) and the shared helpers would silently fail,
        // leaving the scale a no-op. That floor exists to reject garbage while
        // walking pointer CHAINS through engine objects; an argument the
        // callee is about to dereference needs crash safety, not a
        // plausibility heuristic.
        bool RawReadFloat(const float* p, float* out)
        {
            __try { *out = *reinterpret_cast<const volatile float*>(p); return true; }
            __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
        }
        bool RawWriteFloat(float* p, float v)
        {
            __try { *reinterpret_cast<volatile float*>(p) = v; return true; }
            __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
        }
        // True on frames where Free Flight is actively driving the player's
        // vertical velocity (a direction key/button is held).
        // There is no hover clamp: releasing simply stops writing and
        // hands control straight back to the game's physics, so jumps and aerial
        // attacks are never touched. Published so the HUD can light "FLY".
        std::atomic<bool> g_flightEngaged{false};

        struct FlyInputState
        {
            float moveX = 0.0f; // -1.0 (left) to +1.0 (right)
            float moveZ = 0.0f; // -1.0 (backward) to +1.0 (forward)
            bool  up    = false;
            bool  down  = false;
        };

        FlyInputState PollFlyInputs(const State& st)
        {
            FlyInputState in{};

            // Keyboard movement: WASD / Arrow keys
            if ((GetAsyncKeyState('W') & 0x8000) != 0 || (GetAsyncKeyState(VK_UP) & 0x8000) != 0)
                in.moveZ += 1.0f;
            if ((GetAsyncKeyState('S') & 0x8000) != 0 || (GetAsyncKeyState(VK_DOWN) & 0x8000) != 0)
                in.moveZ -= 1.0f;
            if ((GetAsyncKeyState('A') & 0x8000) != 0 || (GetAsyncKeyState(VK_LEFT) & 0x8000) != 0)
                in.moveX -= 1.0f;
            if ((GetAsyncKeyState('D') & 0x8000) != 0 || (GetAsyncKeyState(VK_RIGHT) & 0x8000) != 0)
                in.moveX += 1.0f;

            if (st.flyUpKeyVk != 0 && (GetAsyncKeyState(st.flyUpKeyVk) & 0x8000) != 0)
                in.up = true;
            if ((GetAsyncKeyState('E') & 0x8000) != 0)
                in.up = true;
            if (st.flyDownKeyVk != 0 && (GetAsyncKeyState(st.flyDownKeyVk) & 0x8000) != 0)
                in.down = true;
            if ((GetAsyncKeyState('Q') & 0x8000) != 0)
                in.down = true;

            // Controller polling (Iterate slots 0-3 for all gamepads)
            XINPUT_STATE xs{};
            for (DWORD i = 0; i < 4; ++i)
            {
                if (hooks::XInputReadReal(i, &xs) == ERROR_SUCCESS)
                {
                    unsigned mask = xs.Gamepad.wButtons;
                    if (xs.Gamepad.bLeftTrigger  > 64) mask |= kPadLTrigger;
                    if (xs.Gamepad.bRightTrigger > 64) mask |= kPadRTrigger;

                    if (st.flyUpPadMask && (mask & st.flyUpPadMask) == st.flyUpPadMask)
                        in.up = true;
                    if (st.flyDownPadMask && (mask & st.flyDownPadMask) == st.flyDownPadMask)
                        in.down = true;

                    // Left Stick analog movement
                    constexpr SHORT kDeadzone = 7849;
                    const SHORT sx = xs.Gamepad.sThumbLX;
                    const SHORT sy = xs.Gamepad.sThumbLY;
                    if (std::abs(sx) > kDeadzone)
                        in.moveX += static_cast<float>(sx) / 32767.0f;
                    if (std::abs(sy) > kDeadzone)
                        in.moveZ += static_cast<float>(sy) / 32767.0f;

                    break;
                }
            }

            if (in.moveX > 1.0f) in.moveX = 1.0f;
            if (in.moveX < -1.0f) in.moveX = -1.0f;
            if (in.moveZ > 1.0f) in.moveZ = 1.0f;
            if (in.moveZ < -1.0f) in.moveZ = -1.0f;

            return in;
        }

        void ApplyRunAndFlight(uintptr_t moveOwner)
        {
            const State& st = State::Get();
            const bool isProtected = Teleport::IsProtected();
            const uintptr_t vel = moveOwner + kOff_MoveOwner_DesiredVel;
            float v[3];
            if (!ReadVec3(vel, v)) return;

            // Safe Landing cushion after teleport
            if (isProtected && g_autoGround.phase == AutoGroundPhase::Idle)
            {
                if (v[kIdx_MoveOwner_Up] < -45.0f)
                {
                    WriteFloat(vel + 4u * kIdx_MoveOwner_Up, -45.0f);
                }
                if (std::abs(v[kIdx_MoveOwner_Up]) < 0.5f)
                {
                    static int s_landedTicks = 0;
                    if (++s_landedTicks > 20)
                    {
                        g_markerProtectDeadline.store(0, std::memory_order_relaxed);
                        g_markerProtectFlag.store(0, std::memory_order_release);
                        s_landedTicks = 0;
                    }
                }
            }

            // Free Flight
            static bool s_flightAscended = false;
            static float s_lastFlightY = 0.0f;
            static int s_groundedFrames = 0;
            static int s_forceLandFrames = 0;
            bool flyingNow = false;

            if (st.freeFlight)
            {
                const FlyInputState in = PollFlyInputs(st);
                const bool hasHoriz = (std::abs(in.moveX) > 0.05f || std::abs(in.moveZ) > 0.05f);

                if (in.up)
                {
                    s_flightAscended = true;
                    s_groundedFrames = 0;
                }

                if (s_flightAscended && in.down)
                {
                    const float curY = g_posY.load(std::memory_order_relaxed);
                    if (std::abs(curY - s_lastFlightY) < 0.05f)
                    {
                        if (++s_groundedFrames > 10)
                        {
                            s_flightAscended = false;
                            s_groundedFrames = 0;
                            s_forceLandFrames = 2;
                        }
                    }
                    else
                    {
                        s_groundedFrames = 0;
                    }
                    s_lastFlightY = curY;
                }

                static uint64_t s_hover = 0;
                const float hoverLift = ((++s_hover % 2) == 0) ? 0.004f : -0.004f;

                if (s_flightAscended)
                {
                    if (st.menuOpen || st.textCapture)
                    {
                        WriteFloat(vel, 0.0f);
                        WriteFloat(vel + 4, hoverLift);
                        WriteFloat(vel + 8, 0.0f);
                        flyingNow = true;
                    }
                    else
                    {
                        constexpr float kMaxSafeVerticalSpeed = 35.0f;
                        const float safeSpeed = (st.flightSpeed > kMaxSafeVerticalSpeed) ? kMaxSafeVerticalSpeed : st.flightSpeed;

                        if (in.up && !in.down)
                        {
                            WriteFloat(vel + 4, safeSpeed);
                            flyingNow = true;
                        }
                        else if (in.down && !in.up)
                        {
                            WriteFloat(vel + 4, -safeSpeed);
                            flyingNow = true;
                        }
                        else
                        {
                            WriteFloat(vel + 4, hoverLift);
                            flyingNow = true;
                        }

                        if (hasHoriz)
                        {
                            const float horizMult = (st.flightSpeed >= 1.0f) ? (st.flightSpeed * 0.75f + 1.0f) : 1.0f;
                            const float speedMult = (st.superRun && st.superRunMult > 1.0f) ? st.superRunMult : 1.0f;
                            float targetX = v[0] * horizMult * speedMult;
                            float targetZ = v[2] * horizMult * speedMult;
                            constexpr float kMaxSafeFlightSpeed = 35.0f;
                            const float targetSpeed = std::sqrt(targetX * targetX + targetZ * targetZ);
                            if (targetSpeed > kMaxSafeFlightSpeed)
                            {
                                const float scale = kMaxSafeFlightSpeed / targetSpeed;
                                targetX *= scale;
                                targetZ *= scale;
                            }
                            WriteFloat(vel, targetX);
                            WriteFloat(vel + 8, targetZ);
                            flyingNow = true;
                        }
                        else
                        {
                            WriteFloat(vel, 0.0f);
                            WriteFloat(vel + 8, 0.0f);
                        }
                    }
                }
            }
            else
            {
                if (s_flightAscended) s_forceLandFrames = 2;
                s_flightAscended = false;
                s_groundedFrames = 0;
            }

            g_flightEngaged.store(flyingNow, std::memory_order_relaxed);

            if (s_forceLandFrames > 0)
            {
                WriteFloat(vel, 0.0f);
                WriteFloat(vel + 4, -4.0f);
                WriteFloat(vel + 8, 0.0f);
                s_forceLandFrames--;
            }

            // Super Run is handled smoothly inside hkLocoStep directly on the drive velocity vector.
        }

        void __fastcall hkLocoStep(uintptr_t comp, float* pDt)
        {
            const State& st = State::Get();
            const bool isProtected = Teleport::IsProtected();

            if (!st.superRun && !st.freeFlight && !st.shipSpeed && !st.swimSpeed && !isProtected)
            {
                if (oLocoStep) oLocoStep(comp, pDt);
                return;
            }

            bool isPlayer = false;
            uintptr_t owner = 0;
            if (comp)
            {
                const uintptr_t player = g_playerMoveOwner.load(std::memory_order_relaxed);
                if (ReadPtr(comp + kOff_MoveComp_MoveOwner_TU207, &owner) && owner >= kMinPointer)
                {
                    if (player >= kMinPointer && owner == player)
                        isPlayer = true;
                }
                else if (ReadPtr(comp + kOff_MoveComp_MoveOwner_TU202, &owner) && owner >= kMinPointer)
                {
                    if (player >= kMinPointer && owner == player)
                        isPlayer = true;
                }
                else if (ReadPtr(comp + kOff_MoveComp_MoveOwner_TU201, &owner) && owner >= kMinPointer)
                {
                    if (player >= kMinPointer && owner == player)
                        isPlayer = true;
                }
                else if (ReadPtr(comp + kOff_MoveComp_MoveOwner, &owner) && owner >= kMinPointer)
                {
                    if (player >= kMinPointer && owner == player)
                        isPlayer = true;
                }

                if (!isPlayer && owner >= kMinPointer)
                {
                    for (int p = 0; p < 3; ++p)
                    {
                        const uintptr_t act = Player::GetActor(p);
                        if (act >= kMinPointer && owner == act)
                        {
                            isPlayer = true;
                            break;
                        }
                    }
                }
                if (!isPlayer && owner >= kMinPointer)
                {
                    float compPos[3];
                    if (ReadVec3(owner + kOff_MoveOwner_Position, compPos))
                    {
                        const float dx = compPos[0] - g_posX.load(std::memory_order_relaxed);
                        const float dy = compPos[1] - g_posY.load(std::memory_order_relaxed);
                        const float dz = compPos[2] - g_posZ.load(std::memory_order_relaxed);
                        if ((dx * dx + dy * dy + dz * dz) < 4.0f) // within 2m
                        {
                            isPlayer = true;
                        }
                    }
                }
            }

            // Ship / Vehicle Speed Boost: when steering/riding a tracked vehicle
            // (ship, boat, underwater scooter) scale its locomotion delta cleanly.
            const bool isShipBoost = (st.shipSpeed && st.shipSpeedMult > 1.0f &&
                                      owner >= kMinPointer && Player::IsTrackedVehicle(owner));
            // Fallback swim locomotion boost: if diving/swimming in a state that doesn't query
            // SwimSpeedRate (row 16), smoothly scale player locomotion dt without affecting land movement.
            const bool isSwimFallbackBoost = (isPlayer && !st.freeFlight && !st.superRun &&
                                              st.swimSpeed && st.swimSpeedMult > 1.0f &&
                                              Player::IsSwimmingActive() && !Player::WasSwimRateQueriedRecently());
            const float activeMult = isShipBoost
                ? st.shipSpeedMult
                : ((isPlayer && st.superRun && !st.freeFlight && st.superRunMult > 1.0f)
                       ? st.superRunMult
                       : (isSwimFallbackBoost ? st.swimSpeedMult : 1.0f));

            // Super Run / Ship Speed: scale sub-step delta time (dt) in-place during the call
            if (activeMult > 1.0f && pDt && !st.menuOpen && !st.textCapture)
            {
                float origDt0 = 0.0f, origDt1 = 0.0f;
                if (RawReadFloat(pDt, &origDt0) && origDt0 > 0.0001f && origDt0 < 0.5f)
                {
                    RawReadFloat(pDt + 1, &origDt1);
                    float scaledDt0 = origDt0 * activeMult;
                    if (scaledDt0 > 0.25f) scaledDt0 = 0.25f;
                    RawWriteFloat(pDt, scaledDt0);
                    if (origDt1 > 0.0001f && origDt1 < 0.5f)
                    {
                        float scaledDt1 = origDt1 * activeMult;
                        if (scaledDt1 > 0.25f) scaledDt1 = 0.25f;
                        RawWriteFloat(pDt + 1, scaledDt1);
                    }

                    __try
                    {
                        if (oLocoStep) oLocoStep(comp, pDt);
                    }
                    __except (EXCEPTION_EXECUTE_HANDLER) {}

                    RawWriteFloat(pDt, origDt0);
                    if (origDt1 > 0.0001f && origDt1 < 0.5f)
                        RawWriteFloat(pDt + 1, origDt1);
                    return;
                }
            }

            __try
            {
                if (oLocoStep) oLocoStep(comp, pDt);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {}
        }

        bool ReadLiveWorldOrigin(const float playerPhysPos[3], Vec3* outOrigin, const char** outTag)
        {
            if (!outOrigin) return false;

            // Source 1 (PRIMARY & AUTHORITATIVE on TU 2.07 / PE 4014+/4090):
            // Engine floating-origin sector globals resolved from kSig_OriginSector_TU207.
            // Live-verified on PE 4090: updates synchronously with Havok floating-origin
            // rebasing (unlike clientPawn's transform component which can hold a stale sector).
            if (g_originSectorXGlobal && g_originSectorZGlobal)
            {
                uint16_t rawSecX = 0, rawSecZ = 0;
                float off[3]{ 0.0f, 0.0f, 0.0f };
                if (mem::Read16(g_originSectorXGlobal, &rawSecX) &&
                    mem::Read16(g_originSectorZGlobal, &rawSecZ))
                {
                    const int16_t secX = static_cast<int16_t>(rawSecX);
                    const int16_t secZ = static_cast<int16_t>(rawSecZ);
                    if (g_originOffsetGlobal) ReadVec3(g_originOffsetGlobal, off);
                    if (secX >= -100 && secX <= 100 && secZ >= -100 && secZ <= 100 &&
                        std::isfinite(off[0]) && std::isfinite(off[2]) &&
                        std::abs(off[0]) < 10000.0f && std::abs(off[2]) < 10000.0f)
                    {
                        *outOrigin = {
                            static_cast<float>(secX) * 1000.0f + off[0],
                            0.0f,
                            static_cast<float>(secZ) * 1000.0f + off[2]
                        };
                        if (outTag) *outTag = "origin-sector";
                        return true;
                    }
                }
            }

            // Source 2 (SECONDARY): engine floating-origin Vec3 global (exact match on TU 2.07 & legacy).
            if (g_legacyMarkerOriginGlobal)
            {
                Vec3 legacy{};
                if (ReadVec3(g_legacyMarkerOriginGlobal, &legacy.x) && FiniteCoordinate(legacy))
                {
                    *outOrigin = { legacy.x, 0.0f, legacy.z };
                    if (outTag) *outTag = "legacy-origin";
                    return true;
                }
            }

            // Source 3 (FALLBACK ONLY): server-realm pawn transform component
            // (*(possessor + 0xD8)). Never read clientPawn (+0xD0), whose sector
            // cache can lag behind floating-origin rebasing by multiple sectors.
            if (playerPhysPos && core::GetGameVersion().revision >= 4014)
            {
                const uintptr_t clientOwner = Player::GetControlledOwner();
                uintptr_t possessor = 0, serverPawn = 0, actor = 0, transformComp = 0;
                float secLocal[3]{};
                uint16_t rawSecX = 0, rawSecZ = 0;
                if (clientOwner >= kMinPointer &&
                    ReadPtr(clientOwner + kOff_Owner_Possessor, &possessor) && possessor >= kMinPointer &&
                    ReadPtr(possessor + kOff_Possessor_ServerPawn, &serverPawn) && serverPawn >= kMinPointer &&
                    ReadPtr(serverPawn + kOff_Owner_Actor, &actor) && actor >= kMinPointer &&
                    ReadPtr(actor + 0x1A0, &transformComp) && transformComp >= kMinPointer &&
                    ReadVec3(transformComp + 0xB4, secLocal) &&
                    mem::Read16(transformComp + 0xC0, &rawSecX) &&
                    mem::Read16(transformComp + 0xC2, &rawSecZ))
                {
                    const int16_t secX = static_cast<int16_t>(rawSecX);
                    const int16_t secZ = static_cast<int16_t>(rawSecZ);
                    const Vec3 secVec{ secLocal[0], secLocal[1], secLocal[2] };
                    if (FiniteCoordinate(secVec) &&
                        secX >= -100 && secX <= 100 && secZ >= -100 && secZ <= 100 &&
                        std::abs(secLocal[1] - playerPhysPos[1]) < 150.0f)
                    {
                        const float playerGlobalX = static_cast<float>(secX) * 1000.0f + secLocal[0];
                        const float playerGlobalZ = static_cast<float>(secZ) * 1000.0f + secLocal[2];
                        const Vec3 cand{ playerGlobalX - playerPhysPos[0], 0.0f, playerGlobalZ - playerPhysPos[2] };
                        if (FiniteCoordinate(cand))
                        {
                            *outOrigin = cand;
                            if (outTag) *outTag = "server-transform";
                            return true;
                        }
                    }
                }
            }

            return false;
        }

        void UpdateResolvedWorldOrigin(const float playerPhysPos[3])
        {
            Vec3 nextOrigin = g_resolvedWorldOrigin;
            const char* sourceTag = nullptr;
            if (!ReadLiveWorldOrigin(playerPhysPos, &nextOrigin, &sourceTag))
                return;

            const bool shifted = (std::abs(nextOrigin.x - g_resolvedWorldOrigin.x) > 50.0f ||
                                  std::abs(nextOrigin.z - g_resolvedWorldOrigin.z) > 50.0f);
            g_resolvedWorldOrigin = nextOrigin;
            static bool s_loggedOnce = false;
            if (!s_loggedOnce || shifted)
            {
                s_loggedOnce = true;
                const float lx = playerPhysPos ? playerPhysPos[0] : g_posX.load(std::memory_order_relaxed);
                const float ly = playerPhysPos ? playerPhysPos[1] : g_posY.load(std::memory_order_relaxed);
                const float lz = playerPhysPos ? playerPhysPos[2] : g_posZ.load(std::memory_order_relaxed);
                LOG_OK("teleport: world origin synced to (%.2f, %.2f, %.2f) via %s (player local=%.2f, %.2f, %.2f).",
                       nextOrigin.x, nextOrigin.y, nextOrigin.z, sourceTag ? sourceTag : "unknown",
                       lx, ly, lz);
            }
        }

        // Layer 1 ground-elevation reader: checks WorldMap destination 3D route vector
        // ([destination + 0x10] = Vec3* data, [destination + 0x18] = uint32 count, verified @ 0x14079D477).
        bool TryReadDestinationRouteGroundY(float markerWorldX, float markerWorldZ, float* outGroundY)
        {
            if (!outGroundY || !g_markerDestinationGlobal) return false;
            uintptr_t uiState = 0, destination = 0, routeData = 0;
            uint32_t routeCount = 0;
            if (!ReadPtr(g_markerDestinationGlobal, &uiState) || uiState < kMinPointer ||
                !ReadPtr(uiState + 0xA8, &destination) || destination < kMinPointer ||
                !ReadPtr(destination + 0x10, &routeData) || routeData < kMinPointer ||
                !Read32(destination + 0x18, &routeCount) || routeCount < 2 || routeCount > 8192)
                return false;

            const uint32_t checkStart = (routeCount >= 3) ? (routeCount - 3) : 0;
            float bestDist = 80.0f;
            float bestY = 0.0f;
            bool found = false;
            for (uint32_t idx = routeCount; idx-- > checkStart;)
            {
                float pt[3]{};
                if (!ReadVec3(routeData + static_cast<uintptr_t>(idx) * 12, pt)) continue;
                if (!std::isfinite(pt[0]) || !std::isfinite(pt[1]) || !std::isfinite(pt[2])) continue;
                if (std::abs(pt[1]) < 1.0f || pt[1] < -500.0f || pt[1] > 10000.0f) continue;
                const float dx = pt[0] - markerWorldX;
                const float dz = pt[2] - markerWorldZ;
                const float dist = std::sqrt(dx * dx + dz * dz);
                if (dist < bestDist)
                {
                    bestDist = dist;
                    bestY = pt[1];
                    found = true;
                }
            }
            if (found)
            {
                *outGroundY = bestY;
                return true;
            }
            return false;
        }

        // Reads hkStepInfo::m_deltaTime from MoveUpdate's 2nd argument (verified @ 0x1447B4848).
        bool ReadMoveStepDt(uint64_t stepInfoPtr, float* outDt)
        {
            if (!stepInfoPtr || !outDt) return false;
            float dt = 0.0f;
            if (!RawReadFloat(reinterpret_cast<const float*>(stepInfoPtr), &dt) || !std::isfinite(dt))
                return false;
            *outDt = dt;
            return true;
        }

        // Clears hknpCharacterProxy::m_previousVelocity (+0xE0) so MoveUpdate's
        // unchanged-velocity fast-path (0x1447B48D6) never reuses a stale zero
        // displacement cached during a paused (dt == 0) World Map frame.
        void ZeroMoveProxyVelocities(uintptr_t moveOwner)
        {
            WriteFloat(moveOwner + kOff_MoveOwner_DesiredVel + 0, 0.0f);
            WriteFloat(moveOwner + kOff_MoveOwner_DesiredVel + 4, 0.0f);
            WriteFloat(moveOwner + kOff_MoveOwner_DesiredVel + 8, 0.0f);
            WriteFloat(moveOwner + kOff_MoveOwner_Velocity + 0, 0.0f);
            WriteFloat(moveOwner + kOff_MoveOwner_Velocity + 4, 0.0f);
            WriteFloat(moveOwner + kOff_MoveOwner_Velocity + 8, 0.0f);
            WriteFloat(moveOwner + kOff_MoveOwner_PrevVel + 0, 0.0f);
            WriteFloat(moveOwner + kOff_MoveOwner_PrevVel + 4, 0.0f);
            WriteFloat(moveOwner + kOff_MoveOwner_PrevVel + 8, 0.0f);
        }

        // Game-thread only: casts a vertical downward ray through Crimson Desert's native
        // Havok world query (0x143F05E90) using Query_TerrainWithWater (0x5F) / Query_Terrain (0x56).
        // Excludes invisible LoadingProxyLodBarrier layers, so hits are guaranteed real ground/water.
        bool QueryGroundHeightWorld(float worldX, float worldZ, float* outLocalY)
        {
            if (!outLocalY || !g_raycastWorldFn || !g_raycastPhysicsWorld)
                return false;

            uintptr_t physicsVtable = 0;
            if (!ReadPtr(g_raycastPhysicsWorld, &physicsVtable) || physicsVtable < kMinPointer)
                return false;

            // Ensure Havok's internal floating-origin global matches our resolved origin so
            // we never accept a raycast during a 1-frame mid-rebase skew.
            if (g_legacyMarkerOriginGlobal)
            {
                Vec3 physOrigin{};
                if (ReadVec3(g_legacyMarkerOriginGlobal, &physOrigin.x) && FiniteCoordinate(physOrigin))
                {
                    if (std::abs(physOrigin.x - g_resolvedWorldOrigin.x) > 5.0f ||
                        std::abs(physOrigin.z - g_resolvedWorldOrigin.z) > 5.0f)
                        return false;
                }
            }

            constexpr float kRayStartY = 3000.0f;
            constexpr float kRayMaxDist = 3600.0f;
            const float originWorld[3] = { worldX, kRayStartY, worldZ };
            const float dirDown[3]     = { 0.0f, -1.0f, 0.0f };

            const uint32_t layers[2] = { kQueryLayer_TerrainWithWater, kQueryLayer_Terrain };
            for (uint32_t layer : layers)
            {
                float hitDist = kRayMaxDist;
                bool hit = false;
                __try
                {
                    hit = g_raycastWorldFn(nullptr, layer, 0, originWorld, dirDown,
                                           kRayMaxDist, &hitDist, nullptr, nullptr);
                }
                __except (EXCEPTION_EXECUTE_HANDLER)
                {
                    hit = false;
                }

                if (hit && std::isfinite(hitDist) && hitDist > 1.0f && hitDist < kRayMaxDist - 1.0f)
                {
                    const float groundWorldY = kRayStartY - hitDist;
                    if (groundWorldY > -400.0f && groundWorldY < 2900.0f)
                    {
                        *outLocalY = groundWorldY - g_resolvedWorldOrigin.y;
                        return true;
                    }
                }
            }
            return false;
        }

        void StartAutoGroundLanding(uintptr_t moveOwner, float startX, float startY, float startZ)
        {
            UpdateResolvedWorldOrigin(nullptr);
            const Vec3 curOrigin = g_resolvedWorldOrigin;
            const float markerWorldX = g_pendingMarkerX.load(std::memory_order_relaxed);
            const float markerWorldY = g_pendingMarkerY.load(std::memory_order_relaxed);
            const float markerWorldZ = g_pendingMarkerZ.load(std::memory_order_relaxed);

            const float localDestX = markerWorldX - curOrigin.x;
            const float localDestZ = markerWorldZ - curOrigin.z;

            const float dx = localDestX - startX;
            const float dz = localDestZ - startZ;
            const float distXZ = std::sqrt(dx * dx + dz * dz);
            const ULONGLONG now = GetTickCount64();

            g_cancelAutoGround.store(false, std::memory_order_relaxed);
            g_autoGround = {};
            g_autoGround.destWorldX = markerWorldX;
            g_autoGround.destWorldZ = markerWorldZ;
            g_autoGround.wallStartMs = now;
            g_autoGround.lastOrigin = curOrigin;

            const uintptr_t markerPlayer = g_markerPlayer.load(std::memory_order_relaxed);

            // FAST PATH (Direct-to-Ground): Query Havok terrain/water right now!
            // If the destination's collision is already loaded, snap STRAIGHT onto the ground
            // in 1 frame without ever launching into the sky.
            float directHitY = 0.0f;
            if (QueryGroundHeightWorld(markerWorldX, markerWorldZ, &directHitY))
            {
                const float landY = directHitY + 0.5f;
                g_autoGround.phase = AutoGroundPhase::GroundSettle;
                g_autoGround.settledY = landY;
                g_autoGround.knownGroundY = directHitY;
                g_autoGround.hasKnownGroundY = true;
                g_autoGround.phaseBudgetMs = 200ULL;
                g_autoGround.lastCurPos[0] = localDestX;
                g_autoGround.lastCurPos[1] = landY;
                g_autoGround.lastCurPos[2] = localDestZ;
                g_autoGround.hasLastCurPos = true;

                const MapMarkerPosition snapPos{ localDestX, landY, localDestZ };
                ApplyMarkerTeleportDestination(moveOwner, markerPlayer >= kMinPointer ? markerPlayer : 0,
                                               snapPos, nullptr, &WriteTeleportPosition, &ReadTeleportPosition);
                ZeroMoveProxyVelocities(moveOwner);
                Teleport::ActivateProtection(15000);
                LOG_OK("teleport: direct ground raycast hit Y=%.2f -> snapped straight to ground local=(%.2f, %.2f, %.2f) world=(%.2f, %.2f) [dist=%.0fm].",
                       directHitY, localDestX, landY, localDestZ, markerWorldX, markerWorldZ, distXZ);
                return;
            }

            // STREAMING PATH (distant chunk not loaded yet):
            // Hold safely while polling QueryGroundHeightWorld every frame; the instant the
            // destination's real terrain collision streams in, snap directly onto exact hitY.
            bool hasGroundY = false;
            float groundY = 0.0f;
            if (std::abs(markerWorldY) >= 1.0f && markerWorldY > -500.0f && markerWorldY < 10000.0f)
            {
                hasGroundY = true;
                groundY = markerWorldY - curOrigin.y;
            }
            else if (TryReadDestinationRouteGroundY(markerWorldX, markerWorldZ, &groundY))
            {
                hasGroundY = true;
                groundY -= curOrigin.y;
                LOG_OK("teleport: ground elevation Y=%.2f extracted from world-map 3D route.", groundY);
            }

            float probeY = 0.0f;
            if (hasGroundY)
                probeY = groundY + 2.5f;
            else if (distXZ < 600.0f && startY > 100.0f)
                probeY = std::clamp(startY + 140.0f, 700.0f, 1300.0f);
            else
                probeY = std::clamp(std::max(startY + 150.0f, 1000.0f), 950.0f, 1350.0f);

            // When native raycast is available, wait up to 3.5s active time for real terrain to
            // stream in so we can snap directly to hitY instead of sky-falling.
            const ULONGLONG waitBudgetMs = g_raycastWorldFn
                ? 3500ULL
                : (hasGroundY ? ((distXZ < 150.0f) ? 100ULL : 450ULL) : ((distXZ < 400.0f) ? 200ULL : 550ULL));

            g_autoGround.phase = AutoGroundPhase::WaitingForTerrain;
            g_autoGround.probeY = probeY;
            g_autoGround.knownGroundY = groundY;
            g_autoGround.hasKnownGroundY = hasGroundY;
            g_autoGround.phaseBudgetMs = waitBudgetMs;
            g_autoGround.lastCurPos[0] = localDestX;
            g_autoGround.lastCurPos[1] = probeY;
            g_autoGround.lastCurPos[2] = localDestZ;
            g_autoGround.hasLastCurPos = true;
            g_autoGround.minObservedY = probeY;
            g_autoGround.prevY = probeY;

            const MapMarkerPosition snapPos{ localDestX, probeY, localDestZ };
            ApplyMarkerTeleportDestination(moveOwner, markerPlayer >= kMinPointer ? markerPlayer : 0,
                                           snapPos, nullptr, &WriteTeleportPosition, &ReadTeleportPosition);
            ZeroMoveProxyVelocities(moveOwner);
            Teleport::ActivateProtection(30000);
            LOG_OK("teleport: waiting for destination terrain collision -> local=(%.2f, %.2f, %.2f) world=(%.2f, %.2f) [raycast=%s, dist=%.0fm].",
                   localDestX, probeY, localDestZ, markerWorldX, markerWorldZ,
                   g_raycastWorldFn ? "yes" : "fallback", distXZ);
        }

        void AutoGroundPreUpdate(uintptr_t moveOwner, uint64_t stepInfoPtr)
        {
            if (g_cancelAutoGround.exchange(false, std::memory_order_acq_rel) ||
                g_pendValid.load(std::memory_order_acquire))
            {
                g_autoGround.phase = AutoGroundPhase::Idle;
                return;
            }
            if (g_autoGround.phase == AutoGroundPhase::Idle) return;

            const ULONGLONG now = GetTickCount64();
            if (State::Get().freeFlight || g_autoGround.activeTotalMs > 18000ULL ||
                (now - g_autoGround.wallStartMs) > 120000ULL)
            {
                g_autoGround.phase = AutoGroundPhase::Idle;
                return;
            }

            // Refresh live floating-origin FIRST so localDest tracks any sector rebase
            // automatically with zero runaway feedback loop.
            UpdateResolvedWorldOrigin(nullptr);
            const Vec3 curOrigin = g_resolvedWorldOrigin;
            const float localDestX = g_autoGround.destWorldX - curOrigin.x;
            const float localDestZ = g_autoGround.destWorldZ - curOrigin.z;

            float stepDt = 0.0f;
            const bool haveDt = ReadMoveStepDt(stepInfoPtr, &stepDt);
            const bool simActive = haveDt ? (stepDt > 0.0001f && stepDt < 0.5f) : true;

            Teleport::ActivateProtection(15000);

            if (simActive)
            {
                const float clampedMs = haveDt ? std::clamp(stepDt * 1000.0f, 1.0f, 200.0f) : 16.0f;
                const ULONGLONG dtMs = static_cast<ULONGLONG>(clampedMs);
                g_autoGround.activeTotalMs += dtMs;
                if (g_autoGround.phase == AutoGroundPhase::WaitingForTerrain ||
                    g_autoGround.phase == AutoGroundPhase::GroundSettle)
                {
                    g_autoGround.activePhaseMs += dtMs;
                }
                g_autoGround.pausedLogged = false;
            }
            else if (!g_autoGround.pausedLogged)
            {
                g_autoGround.pausedLogged = true;
                LOG("teleport: auto-ground waiting for gameplay resume (dt=0, World Map or pause menu open).");
            }

            float cur[3]{};
            const bool haveCur = ReadVec3(moveOwner + kOff_MoveOwner_Position, cur);
            const bool originChanged = (std::abs(curOrigin.x - g_autoGround.lastOrigin.x) > 1.0f ||
                                        std::abs(curOrigin.z - g_autoGround.lastOrigin.z) > 1.0f);
            bool rebasePending = false;
            if (!originChanged && haveCur && g_autoGround.hasLastCurPos)
            {
                if (std::abs(cur[0] - g_autoGround.lastCurPos[0]) > 400.0f ||
                    std::abs(cur[2] - g_autoGround.lastCurPos[2]) > 400.0f)
                {
                    rebasePending = true;
                }
            }

            if (g_autoGround.phase == AutoGroundPhase::WaitingForTerrain)
            {
                // Poll native ground raycast even while World Map is open! The exact instant
                // destination terrain streams in, snap straight onto the ground surface!
                float hitY = 0.0f;
                if (!rebasePending && QueryGroundHeightWorld(g_autoGround.destWorldX, g_autoGround.destWorldZ, &hitY))
                {
                    const float landY = hitY + 0.5f;
                    g_autoGround.phase = AutoGroundPhase::GroundSettle;
                    g_autoGround.settledY = landY;
                    g_autoGround.knownGroundY = hitY;
                    g_autoGround.hasKnownGroundY = true;
                    g_autoGround.activePhaseMs = 0;
                    g_autoGround.phaseBudgetMs = 220ULL;

                    const MapMarkerPosition snapPos{ localDestX, landY, localDestZ };
                    const uintptr_t markerPlayer = g_markerPlayer.load(std::memory_order_relaxed);
                    ApplyMarkerTeleportDestination(moveOwner, markerPlayer >= kMinPointer ? markerPlayer : 0,
                                                   snapPos, nullptr, &WriteTeleportPosition, &ReadTeleportPosition);
                    ZeroMoveProxyVelocities(moveOwner);
                    g_autoGround.lastOrigin = curOrigin;
                    g_autoGround.lastCurPos[0] = snapPos.x;
                    g_autoGround.lastCurPos[1] = snapPos.y;
                    g_autoGround.lastCurPos[2] = snapPos.z;
                    g_autoGround.hasLastCurPos = true;
                    LOG_OK("teleport: destination terrain streamed (Y=%.2f) -> snapped directly to ground [active=%llums].",
                           hitY, g_autoGround.activeTotalMs);
                    return;
                }

                const MapMarkerPosition holdPos{
                    (rebasePending && haveCur) ? cur[0] : localDestX,
                    g_autoGround.probeY,
                    (rebasePending && haveCur) ? cur[2] : localDestZ
                };
                const uintptr_t markerPlayer = g_markerPlayer.load(std::memory_order_relaxed);
                ApplyMarkerTeleportDestination(moveOwner, markerPlayer >= kMinPointer ? markerPlayer : 0,
                                               holdPos, nullptr, &WriteTeleportPosition, &ReadTeleportPosition);
                ZeroMoveProxyVelocities(moveOwner);
                g_autoGround.lastOrigin = curOrigin;
                g_autoGround.lastCurPos[0] = holdPos.x;
                g_autoGround.lastCurPos[1] = holdPos.y;
                g_autoGround.lastCurPos[2] = holdPos.z;
                g_autoGround.hasLastCurPos = true;

                if (simActive && g_autoGround.activePhaseMs >= g_autoGround.phaseBudgetMs)
                {
                    g_autoGround.phase = AutoGroundPhase::Descending;
                    g_autoGround.descendFrames = 0;
                    g_autoGround.groundedFrames = 0;
                    g_autoGround.hasPrevY = false;
                    g_autoGround.hasMovedDown = false;
                    g_autoGround.minObservedY = g_autoGround.probeY;
                }
                return;
            }

            if (g_autoGround.phase == AutoGroundPhase::GroundSettle)
            {
                // Re-query raycast during short settle window so if higher-LOD terrain/rocks
                // stream in above our feet, we smoothly lift onto the final surface.
                float freshY = 0.0f;
                if (!rebasePending && QueryGroundHeightWorld(g_autoGround.destWorldX, g_autoGround.destWorldZ, &freshY))
                {
                    const float targetY = freshY + 0.4f;
                    if (std::abs(targetY - g_autoGround.settledY) > 0.35f)
                    {
                        g_autoGround.settledY = targetY;
                        g_autoGround.knownGroundY = freshY;
                        if (g_autoGround.activePhaseMs > 80ULL)
                            g_autoGround.activePhaseMs = 80ULL;
                    }
                }

                const MapMarkerPosition settlePos{
                    (rebasePending && haveCur) ? cur[0] : localDestX,
                    g_autoGround.settledY,
                    (rebasePending && haveCur) ? cur[2] : localDestZ
                };
                const uintptr_t markerPlayer = g_markerPlayer.load(std::memory_order_relaxed);
                ApplyMarkerTeleportDestination(moveOwner, markerPlayer >= kMinPointer ? markerPlayer : 0,
                                               settlePos, nullptr, &WriteTeleportPosition, &ReadTeleportPosition);
                ZeroMoveProxyVelocities(moveOwner);
                g_autoGround.lastOrigin = curOrigin;
                g_autoGround.lastCurPos[0] = settlePos.x;
                g_autoGround.lastCurPos[1] = settlePos.y;
                g_autoGround.lastCurPos[2] = settlePos.z;
                g_autoGround.hasLastCurPos = true;

                if (simActive && g_autoGround.activePhaseMs >= g_autoGround.phaseBudgetMs)
                {
                    g_autoGround.phase = AutoGroundPhase::Idle;
                    g_markerProtectDeadline.store(now + 2000ULL, std::memory_order_release);
                    LOG_OK("teleport: auto-ground landing complete at local=(%.2f, %.2f, %.2f) world=(%.2f, %.2f) [raycast, active=%llums].",
                           settlePos.x, settlePos.y, settlePos.z,
                           settlePos.x + curOrigin.x, settlePos.z + curOrigin.z,
                           g_autoGround.activeTotalMs);
                }
                return;
            }

            // AutoGroundPhase::Descending (fallback only if raycast missed / unavailable)
            if (!simActive)
            {
                ZeroMoveProxyVelocities(moveOwner);
                g_autoGround.lastOrigin = curOrigin;
                return;
            }

            // If terrain streams in mid-descent, immediately snap to ground via raycast!
            float hitY = 0.0f;
            if (!rebasePending && QueryGroundHeightWorld(g_autoGround.destWorldX, g_autoGround.destWorldZ, &hitY))
            {
                const float landY = hitY + 0.5f;
                g_autoGround.phase = AutoGroundPhase::GroundSettle;
                g_autoGround.settledY = landY;
                g_autoGround.knownGroundY = hitY;
                g_autoGround.hasKnownGroundY = true;
                g_autoGround.activePhaseMs = 0;
                g_autoGround.phaseBudgetMs = 200ULL;
                const MapMarkerPosition snapPos{ localDestX, landY, localDestZ };
                const uintptr_t markerPlayer = g_markerPlayer.load(std::memory_order_relaxed);
                ApplyMarkerTeleportDestination(moveOwner, markerPlayer >= kMinPointer ? markerPlayer : 0,
                                               snapPos, nullptr, &WriteTeleportPosition, &ReadTeleportPosition);
                ZeroMoveProxyVelocities(moveOwner);
                g_autoGround.lastOrigin = curOrigin;
                return;
            }

            if (haveCur && !rebasePending)
            {
                const float driftX = cur[0] - localDestX;
                const float driftZ = cur[2] - localDestZ;
                if (driftX * driftX + driftZ * driftZ > 4.0f)
                {
                    const MapMarkerPosition recenter{ localDestX, cur[1], localDestZ };
                    WriteTeleportPosition(nullptr, moveOwner + kOff_Player_Dest0, recenter);
                    WriteTeleportPosition(nullptr, moveOwner + kOff_Player_Dest1, recenter);
                }
            }

            float sinkSpeed = g_autoGround.hasKnownGroundY ? -24.0f : -180.0f;
            if (!g_autoGround.hasKnownGroundY && haveDt && stepDt > 0.022f)
                sinkSpeed = -(4.0f / stepDt);

            WriteFloat(moveOwner + kOff_MoveOwner_DesiredVel + 0, 0.0f);
            WriteFloat(moveOwner + kOff_MoveOwner_DesiredVel + 4, sinkSpeed);
            WriteFloat(moveOwner + kOff_MoveOwner_DesiredVel + 8, 0.0f);
            WriteFloat(moveOwner + kOff_MoveOwner_PrevVel + 0, 0.0f);
            WriteFloat(moveOwner + kOff_MoveOwner_PrevVel + 4, 0.0f);
            WriteFloat(moveOwner + kOff_MoveOwner_PrevVel + 8, 0.0f);
            g_autoGround.lastOrigin = curOrigin;
        }

        void AutoGroundPostUpdate(uintptr_t moveOwner, uint64_t stepInfoPtr)
        {
            if (g_autoGround.phase == AutoGroundPhase::Idle) return;
            const ULONGLONG now = GetTickCount64();

            UpdateResolvedWorldOrigin(nullptr);
            const Vec3 curOrigin = g_resolvedWorldOrigin;
            const float localDestX = g_autoGround.destWorldX - curOrigin.x;
            const float localDestZ = g_autoGround.destWorldZ - curOrigin.z;

            float stepDt = 0.0f;
            const bool haveDt = ReadMoveStepDt(stepInfoPtr, &stepDt);
            const bool simActive = haveDt ? (stepDt > 0.0001f && stepDt < 0.5f) : true;

            float cur[3]{};
            const bool haveCur = ReadVec3(moveOwner + kOff_MoveOwner_Position, cur);
            const bool originChanged = (std::abs(curOrigin.x - g_autoGround.lastOrigin.x) > 1.0f ||
                                        std::abs(curOrigin.z - g_autoGround.lastOrigin.z) > 1.0f);
            bool rebasePending = false;
            if (!originChanged && haveCur && g_autoGround.hasLastCurPos)
            {
                if (std::abs(cur[0] - g_autoGround.lastCurPos[0]) > 400.0f ||
                    std::abs(cur[2] - g_autoGround.lastCurPos[2]) > 400.0f)
                {
                    rebasePending = true;
                }
            }

            if (g_autoGround.phase == AutoGroundPhase::WaitingForTerrain ||
                g_autoGround.phase == AutoGroundPhase::GroundSettle)
            {
                const float holdY = (g_autoGround.phase == AutoGroundPhase::GroundSettle)
                    ? g_autoGround.settledY
                    : g_autoGround.probeY;
                const MapMarkerPosition holdPos{
                    (rebasePending && haveCur) ? cur[0] : localDestX,
                    holdY,
                    (rebasePending && haveCur) ? cur[2] : localDestZ
                };
                const uintptr_t markerPlayer = g_markerPlayer.load(std::memory_order_relaxed);
                ApplyMarkerTeleportDestination(moveOwner, markerPlayer >= kMinPointer ? markerPlayer : 0,
                                               holdPos, nullptr, &WriteTeleportPosition, &ReadTeleportPosition);
                ZeroMoveProxyVelocities(moveOwner);
                g_autoGround.lastOrigin = curOrigin;
                g_autoGround.lastCurPos[0] = holdPos.x;
                g_autoGround.lastCurPos[1] = holdPos.y;
                g_autoGround.lastCurPos[2] = holdPos.z;
                g_autoGround.hasLastCurPos = true;
                return;
            }

            // Descending fallback: never count frames or declare landing while paused (dt == 0).
            if (!simActive || !haveCur) return;

            g_autoGround.lastOrigin = curOrigin;
            g_autoGround.lastCurPos[0] = cur[0];
            g_autoGround.lastCurPos[1] = cur[1];
            g_autoGround.lastCurPos[2] = cur[2];
            g_autoGround.hasLastCurPos = true;

            if (cur[1] < g_autoGround.minObservedY)
                g_autoGround.minObservedY = cur[1];
            if (cur[1] < g_autoGround.probeY - 0.5f)
                g_autoGround.hasMovedDown = true;

            if (g_autoGround.hasMovedDown && Player::IsSwimmingActive())
            {
                ZeroMoveProxyVelocities(moveOwner);
                g_autoGround.phase = AutoGroundPhase::Idle;
                g_markerProtectDeadline.store(now + 2000ULL, std::memory_order_release);
                LOG_OK("teleport: auto-ground water landing complete at local=(%.2f, %.2f, %.2f) world=(%.2f, %.2f) [active=%llums].",
                       cur[0], cur[1], cur[2], cur[0] + curOrigin.x, cur[2] + curOrigin.z,
                       g_autoGround.activeTotalMs);
                return;
            }

            const bool fellThrough = g_autoGround.hasKnownGroundY
                ? (cur[1] < g_autoGround.knownGroundY - 15.0f)
                : (cur[1] < -160.0f);
            if (fellThrough)
            {
                const MapMarkerPosition retryPos{ localDestX, g_autoGround.probeY, localDestZ };
                const uintptr_t markerPlayer = g_markerPlayer.load(std::memory_order_relaxed);
                ApplyMarkerTeleportDestination(moveOwner, markerPlayer >= kMinPointer ? markerPlayer : 0,
                                               retryPos, nullptr, &WriteTeleportPosition, &ReadTeleportPosition);
                ZeroMoveProxyVelocities(moveOwner);
                if (g_autoGround.retries < 10)
                {
                    ++g_autoGround.retries;
                    g_autoGround.phase = AutoGroundPhase::WaitingForTerrain;
                    g_autoGround.activePhaseMs = 0;
                    g_autoGround.phaseBudgetMs = g_raycastWorldFn ? 1500ULL : 600ULL;
                    g_autoGround.descendFrames = 0;
                    g_autoGround.groundedFrames = 0;
                    g_autoGround.hasPrevY = false;
                    g_autoGround.hasMovedDown = false;
                    g_autoGround.minObservedY = g_autoGround.probeY;
                    LOG("teleport: terrain still streaming at world=(%.0f, %.0f), retry %d/10.",
                        g_autoGround.destWorldX, g_autoGround.destWorldZ, g_autoGround.retries);
                }
                else
                {
                    g_autoGround.phase = AutoGroundPhase::Idle;
                    LOG_WARN("teleport: terrain did not finish streaming after 10 retries; holding safe altitude.");
                }
                return;
            }

            ++g_autoGround.descendFrames;
            const bool movedEnough = g_autoGround.hasMovedDown ||
                                     (g_autoGround.hasKnownGroundY && cur[1] <= g_autoGround.knownGroundY + 3.0f);
            if (movedEnough && g_autoGround.hasPrevY && g_autoGround.descendFrames >= 3)
            {
                const float dy = std::abs(cur[1] - g_autoGround.prevY);
                if (dy < 0.05f && cur[1] > -150.0f)
                {
                    // Check Havok character-proxy live contact manifold count (+0x20) so a
                    // chunk-streaming stall in mid-air (0 contacts) cannot falsely trigger landing.
                    uint32_t manifoldCount = 0;
                    const bool hasContact = Read32(moveOwner + kOff_MoveOwner_ManifoldCount, &manifoldCount) &&
                                            manifoldCount > 0 && manifoldCount < 128;
                    const int requiredFrames = hasContact ? 3 : 18;
                    if (++g_autoGround.groundedFrames >= requiredFrames)
                    {
                        ZeroMoveProxyVelocities(moveOwner);
                        g_autoGround.phase = AutoGroundPhase::Idle;
                        g_markerProtectDeadline.store(now + 2000ULL, std::memory_order_release);
                        LOG_OK("teleport: auto-ground landing complete at local=(%.2f, %.2f, %.2f) world=(%.2f, %.2f) [probe, contacts=%u, active=%llums].",
                               cur[0], cur[1], cur[2], cur[0] + curOrigin.x, cur[2] + curOrigin.z,
                               manifoldCount, g_autoGround.activeTotalMs);
                        return;
                    }
                }
                else
                {
                    g_autoGround.groundedFrames = 0;
                }
            }
            g_autoGround.prevY = cur[1];
            g_autoGround.hasPrevY = true;
        }

        uint64_t __fastcall hkMoveUpdate(uint64_t moveOwner, uint64_t a2, uint64_t a3, uint64_t a4,
                                          uint64_t a5, uint64_t a6, uint64_t a7)
        {
            const uintptr_t owner = static_cast<uintptr_t>(moveOwner);

            // Publish the local player's move-owner so the loco-stepper can tell
            // the player apart from the NPCs it also fires for (Free Flight gates
            // on this). This hook tracks the player's own position, so its
            // moveOwner is the player's proxy.
            g_playerMoveOwner.store(owner, std::memory_order_relaxed);

            // Super Jump scales the desired velocity before the integrator
            // reads it (+0xC0).
            ApplyJumpScaling(owner);

            // Super Run and Free Flight safely scale velocity at moveOwner+0xC0
            // without any risky sub-step detours.
            ApplyRunAndFlight(owner);

            // Keep floating-origin synced before any teleport or auto-ground logic runs.
            UpdateResolvedWorldOrigin(nullptr);

            // Staged auto-ground-landing pre-step (runs after ApplyRunAndFlight so probe descent isn't clamped).
            AutoGroundPreUpdate(owner, a2);

            const float preTpX = g_posX.load(std::memory_order_relaxed);
            const float preTpY = g_posY.load(std::memory_order_relaxed);
            const float preTpZ = g_posZ.load(std::memory_order_relaxed);
            const bool hadPendingMapMarker = g_pendingMarkerTp.load(std::memory_order_acquire) &&
                                             g_pendingFromMapMarker.load(std::memory_order_relaxed);

            const uint64_t result = oMoveUpdate(moveOwner, a2, a3, a4, a5, a6, a7);

            // The engine updates +0x90 inside oMoveUpdate. Apply a queued
            // teleport afterwards so the same frame cannot overwrite it.
            if (g_pendingMarkerTp.load(std::memory_order_acquire))
            {
                if (!PendingMapMarkerCurrent())
                {
                    g_pendingFromMapMarker.store(false, std::memory_order_relaxed);
                    g_pendingMarkerAttempts.store(0, std::memory_order_relaxed);
                    if (g_pendingMarkerNotify.exchange(false, std::memory_order_relaxed))
                    {
                        g_markerResult.store(Teleport::MarkerStatus::NoMarker, std::memory_order_relaxed);
                        g_markerResultReady.store(true, std::memory_order_release);
                    }
                    g_pendingMarkerTp.store(false, std::memory_order_release);
                }
                else
                {
                    const MapMarkerPosition destination{
                        g_pendingDestX.load(std::memory_order_relaxed),
                        g_pendingDestY.load(std::memory_order_relaxed),
                        g_pendingDestZ.load(std::memory_order_relaxed)
                    };
                    const uintptr_t markerPlayer = g_markerPlayer.load(std::memory_order_relaxed);
                    const bool applied = ApplyMarkerTeleportDestination(
                        owner, markerPlayer >= kMinPointer ? markerPlayer : 0, destination, nullptr,
                        &WriteTeleportPosition, &ReadTeleportPosition);

                    if (applied)
                    {
                        g_pendingMarkerAttempts.store(0, std::memory_order_relaxed);
                        Teleport::ActivateProtection(120000);
                        if (g_pendingFromMapMarker.exchange(false, std::memory_order_relaxed))
                            ClearActiveMarker();
                        if (g_pendingMarkerNotify.exchange(false, std::memory_order_relaxed))
                        {
                            LOG_OK("teleport: map marker applied and verified at (%.2f, %.2f, %.2f).",
                                   destination.x, destination.y, destination.z);
                            g_markerResult.store(Teleport::MarkerStatus::Success, std::memory_order_relaxed);
                            g_markerResultReady.store(true, std::memory_order_release);
                        }
                        // Publish availability last so a render-thread request
                        // cannot replace this transaction while it is finalized.
                        g_pendingMarkerTp.store(false, std::memory_order_release);
                    }
                    else if (g_pendingMarkerAttempts.fetch_add(1, std::memory_order_relaxed) + 1 >= 3)
                    {
                        g_pendingMarkerAttempts.store(0, std::memory_order_relaxed);
                        g_pendingFromMapMarker.store(false, std::memory_order_relaxed);
                        if (g_pendingMarkerNotify.exchange(false, std::memory_order_relaxed))
                        {
                            LOG_WARN("teleport: map marker write failed verification after 3 attempts.");
                            g_markerResult.store(Teleport::MarkerStatus::WriteFailed, std::memory_order_relaxed);
                            g_markerResultReady.store(true, std::memory_order_release);
                        }
                        g_pendingMarkerTp.store(false, std::memory_order_release);
                    }
                }
            }

            // Engage Automatic Ground Landing right after a map-marker teleport succeeds.
            if (hadPendingMapMarker && !g_pendingMarkerTp.load(std::memory_order_acquire) &&
                g_markerResult.load(std::memory_order_relaxed) == Teleport::MarkerStatus::Success &&
                State::Get().autoGroundLanding)
            {
                StartAutoGroundLanding(owner, preTpX, preTpY, preTpZ);
            }
            else
            {
                AutoGroundPostUpdate(owner, a2);
            }

            // Per-frame, game-thread driver for the churn-proof player resolve:
            // refresh the current-player stat entries from a fresh char-manager
            // walk so god mode / infinite stamina / spirit always target the
            // live player (this is the movement tick the mod already owns).
            LONGLONG tickStart = core::TickMetrics::Now();
            Player::Tick();
            core::TickMetrics::Record(core::TickPart::Player, tickStart);

            // Apply Game Speed here too: the fixed-timestep override must be
            // held on the game thread, once per frame, same as the resolve.
            tickStart = core::TickMetrics::Now();
            World::Tick();
            core::TickMetrics::Record(core::TickPart::World, tickStart);

            // Slot Size / Max Stack Size table overrides: same reasoning as
            // Game Speed - held/retried on the game thread, not the render one.
            tickStart = core::TickMetrics::Now();
            Inventory::Tick();
            core::TickMetrics::Record(core::TickPart::Inventory, tickStart);

            // Run a queued armor-dye apply (calls engine code, so it must be
            // here on the game thread, same as the inventory add path).
            tickStart = core::TickMetrics::Now();
            Dye::Tick();
            core::TickMetrics::Record(core::TickPart::Dye, tickStart);

            // Re-apply equipped effects after an abyss-gear socket edit (same
            // engine pass, same game-thread requirement as the dye apply).
            tickStart = core::TickMetrics::Now();
            Equipment::Tick();
            core::TickMetrics::Record(core::TickPart::Equipment, tickStart);

            // Upkeep Trust Multiplier hook state (only engaged when toggle is on)
            tickStart = core::TickMetrics::Now();
            Friendly::Tick();
            core::TickMetrics::Record(core::TickPart::Friendly, tickStart);

            // Expire marker teleport temporary fall protection
            ServiceProtectionExpiry();

            // Fire a queued fast-travel on the game thread (matching the game).
            if (g_pendValid.load(std::memory_order_acquire) && g_travelFn)
            {
                const int scene = g_pendScene.load(std::memory_order_relaxed);
                const int index = g_pendIndex.load(std::memory_order_relaxed);
                g_pendValid.store(false, std::memory_order_release);
                DispatchQueuedTravel(scene, index);
            }

            // Build the catalog here: the area-name table lazy-loads its rows,
            // so this must run where the game itself would run it.
            if (g_catalogRequested.load(std::memory_order_acquire) &&
                !g_catalogReady.load(std::memory_order_acquire))
            {
                if (BuildCatalogGameThread())
                {
                    g_catalogReady.store(true, std::memory_order_release);
                    g_catalogRequested.store(false, std::memory_order_release);
                }
                else
                {
                    // Registry not up yet (not in-world). Retry on a later tick;
                    // clear the request so the menu re-arms it while open.
                    g_catalogRequested.store(false, std::memory_order_release);
                }
            }

            float pos[3];
            if (ReadVec3(static_cast<uintptr_t>(moveOwner) + kOff_MoveOwner_Position, pos))
            {
                g_posX.store(pos[0], std::memory_order_relaxed);
                g_posY.store(pos[1], std::memory_order_relaxed);
                g_posZ.store(pos[2], std::memory_order_relaxed);
                g_posValid.store(true, std::memory_order_relaxed);
                UpdateResolvedWorldOrigin(pos);
            }
            return result;
        }

        // --- Data-table resolver discovery -----------------------------------
        // The resolver body is a template clone shared by ~25 data-table
        // resolvers, so we anchor on the unique table-name string instead:
        // find the `lea r8, "<TableName>"` (the lazy-load path passes the
        // table name), then walk back to the clone's prologue.
        //
        // Each string has SEVERAL `lea r8` references (the table-open helper
        // and sibling functions reference it too), so the prologue check is
        // part of the match test: only the lea that sits INSIDE the resolver
        // clone has the prologue within range above it.
        //
        // Two clone variants exist, differing only in the key load: 32-bit
        // keys (`mov edi,[rcx]`, most tables) and 16-bit keys
        // (`movzx edi, word ptr [rcx]`, e.g. iteminfo and buffinfo); the
        // trailing `mov rbx, cs:<registry>` we resolve shifts by the one-byte
        // difference. No current caller uses key16 (Super Run once did); it
        // stays for the u16-keyed tables the buff work will need.
        uintptr_t FindResolverPrologueAbove(uintptr_t lea, bool key16)
        {
            // Concrete prologue bytes of the resolver clone (kSig_TableResolverPrologue).
            static const uint8_t kPrologue32[] = {
                0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C, 0x24, 0x18,
                0x56, 0x57, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x50, 0x8B, 0x39,
                0x48, 0x8B, 0x1D,
            };
            static const uint8_t kPrologue16[] = {
                0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C, 0x24, 0x18,
                0x56, 0x57, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x50, 0x0F, 0xB7, 0x39,
                0x48, 0x8B, 0x1D,
            };
            static const uint8_t kPrologueShort[] = {
                0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C, 0x24, 0x18,
                0x56, 0x57, 0x41, 0x56
            };
            // TU 2.04 clone: `mov r11,rsp ... mov edi,edx; mov rbx,cs:<table>`.
            for (size_t back = 0x20; back <= kMax_LeaToPrologue; ++back)
            {
                __try
                {
                    const auto* p = reinterpret_cast<const uint8_t*>(lea - back);
                    if (p[0] != 0x8B || p[1] != 0xFA || p[2] != 0x48 || p[3] != 0x8B || p[4] != 0x1D)
                        continue;
                    for (ptrdiff_t up = 0; up <= 0x30; ++up)
                        if (p[-up] == 0x4C && p[1 - up] == 0x8B && p[2 - up] == 0xDC)
                            return reinterpret_cast<uintptr_t>(p - up);
                }
                __except (EXCEPTION_EXECUTE_HANDLER) {}
            }

            const uint8_t* pro = key16 ? kPrologue16 : kPrologue32;
            const size_t   len = key16 ? sizeof(kPrologue16) : sizeof(kPrologue32);
            for (size_t back = 0x20; back <= kMax_LeaToPrologue; ++back)
            {
                const uintptr_t cand = lea - back;
                bool hit = true;
                __try
                {
                    for (size_t i = 0; i < len; ++i)
                        if (*reinterpret_cast<const uint8_t*>(cand + i) != pro[i]) { hit = false; break; }
                    if (!hit)
                    {
                        hit = true;
                        for (size_t i = 0; i < sizeof(kPrologueShort); ++i)
                            if (*reinterpret_cast<const uint8_t*>(cand + i) != kPrologueShort[i]) { hit = false; break; }
                    }
                }
                __except (EXCEPTION_EXECUTE_HANDLER) { hit = false; }
                if (hit) return cand;
            }
            return 0;
        }

        struct TableScan { const char* tableName; bool key16; uintptr_t fn; };

        bool LeaIsResolverTableRef(uintptr_t match, void* ctx)
        {
            TableScan* scan = static_cast<TableScan*>(ctx);
            const uintptr_t target = mem::ResolveRipAt(match, 7);
            char buf[40];
            if (!ReadCString(target, buf, sizeof(buf))) return false;
            if (strcmp(buf, scan->tableName) != 0) return false;
            const uintptr_t fn = FindResolverPrologueAbove(match, scan->key16);
            if (!fn) return false; // right string, wrong function - keep scanning
            scan->fn = fn;
            return true;
        }

        bool ResolveTableResolver(const char* tableName, TableResolve_t* fnOut, uintptr_t* globalOut,
                                  bool key16 = false)
        {
            TableScan scan{ tableName, key16, 0 };
            mem::FindPatternIf(kSig_LeaR8Rip, &LeaIsResolverTableRef, &scan);
            if (!scan.fn) return false;
            *fnOut = reinterpret_cast<TableResolve_t>(scan.fn);
            *globalOut = 0;

            const uintptr_t movOff = key16 ? kOff_ItemResolver_MovGlobal : kOff_TableResolver_MovGlobal;
            const bool compactClone = *reinterpret_cast<const uint8_t*>(scan.fn) == 0x4C; // TU 2.04: mov r11,rsp
            if (compactClone)
            {
                // The table is still empty this early, so resolve the global from code alone.
                for (uintptr_t p = scan.fn; p + 5 <= scan.fn + 0x40; ++p)
                {
                    const uint8_t* b = reinterpret_cast<const uint8_t*>(p);
                    if (b[0] == 0x8B && b[1] == 0xFA && b[2] == 0x48 && b[3] == 0x8B && b[4] == 0x1D)
                    {
                        *globalOut = mem::ResolveRipAt(p + 2, kLen_MovGlobalInstr);
                        return *globalOut >= kMinPointer;
                    }
                }
                return false;
            }
            uintptr_t candGlobal = mem::ResolveRipAt(scan.fn + movOff, kLen_MovGlobalInstr);
            if (candGlobal >= kMinPointer)
            {
                *globalOut = candGlobal;
                return true;
            }

            // Dynamic scan forward from fn entry for any mov reg64, [rip+disp32]
            for (uintptr_t p = scan.fn; p + 7 <= scan.fn + 0x40; ++p)
            {
                const uint8_t* b = reinterpret_cast<const uint8_t*>(p);
                if ((b[0] == 0x48 || b[0] == 0x4C) && b[1] == 0x8B &&
                    (b[2] == 0x05 || b[2] == 0x0D || b[2] == 0x15 || b[2] == 0x1D ||
                     b[2] == 0x25 || b[2] == 0x2D || b[2] == 0x35 || b[2] == 0x3D))
                {
                    uintptr_t g = mem::ResolveRipAt(p, 7);
                    if (g >= kMinPointer)
                    {
                        uintptr_t tbl = 0;
                        if (ReadPtr(g, &tbl) && tbl >= kMinPointer)
                        {
                            *globalOut = g;
                            return true;
                        }
                    }
                }
            }
            return *globalOut != 0;
        }

        uintptr_t FindUniqueTravelPattern(const char* pattern)
        {
            const auto matches = mem::FindAllMatches(pattern, 2);
            if (matches.size() != 1) return 0;
            MEMORY_BASIC_INFORMATION info{};
            if (!VirtualQuery(reinterpret_cast<const void*>(matches.front()), &info, sizeof(info)) ||
                info.State != MEM_COMMIT || (info.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0 ||
                (info.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) == 0)
                return 0;
            return matches.front();
        }

        bool ResolveModernCatalogTable(const char* pattern, size_t movOffset,
                                       InfoTableGetter& getter, uintptr_t& global)
        {
            getter = nullptr;
            global = 0;
            const uintptr_t site = FindUniqueTravelPattern(pattern);
            if (!site) return false;
            const uintptr_t target = mem::ResolveCall(site + 9);
            const uintptr_t tableGlobal = mem::ResolveRipAt(site + movOffset, 7);
            const auto& module = mem::GameModule();
            if (!module || module.size < sizeof(uintptr_t) ||
                target < module.base || target - module.base >= module.size ||
                tableGlobal < module.base || tableGlobal - module.base > module.size - sizeof(uintptr_t)) return false;
            getter = reinterpret_cast<InfoTableGetter>(target);
            global = tableGlobal;
            return true;
        }
    }

    bool Teleport::Install()
    {
        if (!mem::InstallHook("teleport: movement-update", kSig_MoveUpdate, "position tracking disabled",
                              &hkMoveUpdate, &oMoveUpdate, &g_moveUpdateTarget))
            return false;

        // Resolve the fast-travel trigger + the destination registry global.
        // Non-fatal if missing: position tracking still works, the fast-travel
        // menu just stays empty (logged).
        uintptr_t travel = FindUniqueTravelPattern(kSig_TravelToNode_TU207);
        g_modernTravel = travel != 0;
        if (!g_modernTravel)
        {
            travel = mem::FindPattern(kSig_TravelToNode);
            g_wideLegacyNodes = travel != 0;
            if (!travel) travel = mem::FindPattern(kSig_TravelToNode_TU201);
            if (!travel) travel = mem::FindPattern(kSig_TravelToNode_TU200);
            if (!travel) travel = mem::FindPattern(kSig_TravelToNode_Legacy);
        }

        if (travel)
        {
            g_travelFn = reinterpret_cast<TravelFn>(travel);
        }
        else
        {
            LOG_ERR("teleport: fast-travel trigger signature NOT FOUND - fast-travel menu disabled.");
        }

        if (g_modernTravel)
        {
            if (!ResolveModernCatalogTable(kSig_SceneTableCall_TU207, 2, g_sceneGetter, g_registryGlobal))
                LOG_ERR("teleport: TU 2.07 scene getter/root not uniquely resolved - catalog disabled.");
            g_nodeTransform = reinterpret_cast<NodeTransform>(FindUniqueTravelPattern(kSig_NodeTransform_TU207));
            if (!g_nodeTransform)
                LOG_ERR("teleport: TU 2.07 node transform not uniquely resolved - catalog disabled.");
            if (!ResolveModernCatalogTable(kSig_LevelNameTableCall_TU207, 0, g_lvlGetter, g_lvlRegistryGlobal))
                LOG_WARN("teleport: TU 2.07 area getter/root unavailable - using authored node names.");
        }
        else
        {
            if (!ResolveTableResolver(kStr_GimmickSceneTable, &g_sceneResolver, &g_registryGlobal))
                LOG_ERR("teleport: scene-registry resolver NOT FOUND - fast-travel menu disabled.");
            if (!ResolveTableResolver(kStr_LevelNameTable, &g_lvlResolver, &g_lvlRegistryGlobal) &&
                !ResolveTableResolver("regioninfo", &g_lvlResolver, &g_lvlRegistryGlobal) &&
                !ResolveTableResolver("fieldinfo", &g_lvlResolver, &g_lvlRegistryGlobal))
                LOG_WARN("teleport: area-name resolver not found - using authored node names.");
        }

        // Locomotion sub-step driver (Super Run & horizontal drive velocity scaling).
        if (!mem::InstallHook("teleport: loco-stepper", kSig_LocoStepper, nullptr,
                              &hkLocoStep, &oLocoStep, &g_locoStepTarget))
        {
            mem::InstallHook("teleport: loco-stepper legacy", kSig_LocoStepper_Legacy, nullptr,
                             &hkLocoStep, &oLocoStep, &g_locoStepTarget);
        }


        // Map Marker Teleport subsystem (clean-room marker capture from crimsondesert-main).
        InitMarkerSubsystem();

        return true;
    }

    void Teleport::Remove()
    {
        RemoveMarkerHooks();
        g_markerReady = false;
        mem::RemoveHook(&g_locoStepTarget);
        mem::RemoveHook(&g_moveUpdateTarget);
        g_posValid.store(false, std::memory_order_relaxed);
    }

    bool Teleport::GetLastPosition(float* x, float* y, float* z)
    {
        if (!g_posValid.load(std::memory_order_relaxed)) return false;
        *x = g_posX.load(std::memory_order_relaxed);
        *y = g_posY.load(std::memory_order_relaxed);
        *z = g_posZ.load(std::memory_order_relaxed);
        return true;
    }

    bool Teleport::GetFlightEngaged()
    {
        return g_flightEngaged.load(std::memory_order_relaxed);
    }

    uintptr_t Teleport::GetMoveOwner()
    {
        return g_playerMoveOwner.load(std::memory_order_acquire);
    }

    bool Teleport::CopyPositionToClipboard()
    {
        float x = 0.0f, y = 0.0f, z = 0.0f;
        if (!GetLastPosition(&x, &y, &z)) return false;

        char text[96];
        const int len = snprintf(text, sizeof(text), "%.2f %.2f %.2f", x, y, z);
        if (len <= 0) return false;
        const size_t bytes = static_cast<size_t>(len) + 1; // include the terminator

        if (!OpenClipboard(nullptr)) return false;

        bool ok = false;
        HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
        if (mem)
        {
            if (void* dst = GlobalLock(mem))
            {
                memcpy(dst, text, bytes);
                GlobalUnlock(mem);
                EmptyClipboard();
                ok = SetClipboardData(CF_TEXT, mem) != nullptr;
            }
            if (!ok) GlobalFree(mem); // ownership only transfers to the clipboard on success
        }
        CloseClipboard();
        return ok;
    }

    // --- Fast travel / map-gimmick catalog ---------------------------------
    bool Teleport::LoadCatalog()
    {
        if (g_catalogReady.load(std::memory_order_acquire)) return true;
        if (!g_registryGlobal || !(g_modernTravel ?
            g_sceneGetter && g_nodeTransform : g_sceneResolver != nullptr)) return false;
        // Ask the game thread to build it; ready on a later frame.
        g_catalogRequested.store(true, std::memory_order_release);
        return false;
    }

    bool Teleport::CatalogReady()
    {
        return g_catalogReady.load(std::memory_order_acquire);
    }

    size_t Teleport::CategoryCount()
    {
        if (!CatalogReady()) return 0;
        return g_categories.size();
    }

    bool Teleport::GetCategory(size_t cat, const char** name, size_t* nodeCount)
    {
        if (!CatalogReady() || cat >= g_categories.size()) return false;
        *name = g_categories[cat].name.c_str();
        *nodeCount = g_categories[cat].nodes.size();
        return true;
    }

    // The catalog is built whole in one eager pass (BuildCatalogGameThread),
    // so by the time it's ready every category's nodes already exist.
    bool Teleport::EnsureCategoryNodes(size_t cat)
    {
        return CatalogReady() && cat < g_categories.size();
    }

    size_t Teleport::NodeCount(size_t cat)
    {
        if (!CatalogReady() || cat >= g_categories.size()) return 0;
        return g_categories[cat].nodes.size();
    }

    bool Teleport::GetNode(size_t cat, size_t node, const char** label, float* x, float* y, float* z)
    {
        if (!CatalogReady() || cat >= g_categories.size()) return false;
        const TpCategory& c = g_categories[cat];
        if (node >= c.nodes.size()) return false;
        *label = c.nodes[node].label.c_str();
        *x = c.nodes[node].x;
        *y = c.nodes[node].y;
        *z = c.nodes[node].z;
        return true;
    }

    bool Teleport::TravelToNode(size_t cat, size_t node)
    {
        if (!g_travelFn || !CatalogReady() || cat >= g_categories.size()) return false;
        const TpCategory& c = g_categories[cat];
        if (node >= c.nodes.size()) return false;

        g_pendScene.store(c.nodes[node].sceneId, std::memory_order_relaxed);
        g_pendIndex.store(c.nodes[node].index, std::memory_order_relaxed);
        g_pendValid.store(true, std::memory_order_release);
        return true;
    }

    // --- Map Marker Teleport ------------------------------------------------
    bool Teleport::MarkerReady()
    {
        return g_markerReady || g_authoritativeHooksInstalled || (g_setDestMarkerTarget != nullptr) || (g_destMarkerController.load(std::memory_order_relaxed) != 0);
    }

    bool Teleport::HasMarker()
    {
        float x = 0.0f, y = 0.0f, z = 0.0f;
        return GetMarkerPosition(&x, &y, &z);
    }

    bool Teleport::GetMarkerPosition(float* x, float* y, float* z)
    {
        Vec3 marker{};
        if (!FindActiveMarker(marker)) return false;

        // Apply the same origin offset that TeleportToMarker uses so the
        // coordinates shown in the menu exactly match the actual landing spot.
        Vec3 origin{};
        if (g_markerOriginAddress != 0 && mem::ReadVec3(g_markerOriginAddress, &origin.x) && FiniteCoordinate(origin))
        {
            marker.x -= origin.x;
            marker.z -= origin.z;
        }

        float my = marker.y;
        if (std::abs(my) < 1.0f)
            my = 0.0f;
        else
            my -= origin.y;

        if (x) *x = marker.x;
        if (y) *y = my;
        if (z) *z = marker.z;
        return true;
    }

    void Teleport::ClearMarker()
    {
        const uintptr_t ctrl = g_destMarkerController.load(std::memory_order_acquire);
        if (core::GetGameVersion().revision != 4014 && core::GetGameVersion().revision != 4090 && ctrl >= kMinPointer)
        {
            Write8(ctrl + kOff_DestMarker_Active, 0);
            Write16(ctrl + 0x1ED, 0x300);
        }
        g_destMarkerHasCoords.store(false, std::memory_order_release);
        g_destMarkerController.store(0, std::memory_order_release);
        g_destMarkerXY.store(0, std::memory_order_release);
        g_destMarkerZ.store(0, std::memory_order_release);
        ClearActiveMarker();
    }

    bool Teleport::IsProtected()
    {
        const uint64_t deadline = g_markerProtectDeadline.load(std::memory_order_relaxed);
        return (deadline != 0 && GetTickCount64() < deadline);
    }

    void Teleport::ActivateProtection(uint64_t initialDurationMs)
    {
        const uint64_t now = GetTickCount64();
        g_protectionStartTime.store(now, std::memory_order_relaxed);
        g_markerProtectDeadline.store(now + initialDurationMs, std::memory_order_release);
        g_markerProtectFlag.store(1, std::memory_order_release);
    }

    Teleport::MarkerStatus Teleport::TeleportToMarker(float fallbackHeight)
    {
        if (!MarkerReady())
            return MarkerStatus::NotReady;

        const uintptr_t moveOwner = g_playerMoveOwner.load(std::memory_order_acquire);
        const uintptr_t markerPlayer = g_markerPlayer.load(std::memory_order_acquire);
        if (moveOwner < kMinPointer && markerPlayer < kMinPointer)
            return MarkerStatus::NoPlayer;
        if (g_pendingMarkerTp.load(std::memory_order_acquire))
            return MarkerStatus::UnsafeContext;

        Vec3 marker{};
        if (!FindActiveMarker(marker))
            return MarkerStatus::NoMarker;

        LOG_OK("teleport: TeleportToMarker -> dest world=(%.2f, %.2f, %.2f)", marker.x, marker.y, marker.z);

        Vec3 origin{};
        if (g_markerOriginAddress != 0 && mem::ReadVec3(g_markerOriginAddress, &origin.x) && FiniteCoordinate(origin))
        {
            // Valid origin resolved
        }
        else
        {
            origin = { 0.0f, 0.0f, 0.0f };
        }

        const bool autoGround = (fallbackHeight < 0.0f);
        const bool usesFallbackHeight = (marker.y == 0.0f || std::abs(marker.y) < 1.0f);
        float height = marker.y;
        const auto& st = State::Get();
        if (!autoGround && fallbackHeight > 0.0f)
        {
            height = fallbackHeight;
        }
        else if (!autoGround && usesFallbackHeight && st.markerFallbackHeight > 0.0f)
        {
            height = st.markerFallbackHeight;
        }
        else if (usesFallbackHeight)
        {
            const float curY = g_posY.load(std::memory_order_relaxed);
            if (curY > 200.0f && curY < 3000.0f)
                height = curY + 25.0f;
            else
                height = 850.0f;
        }
        else
        {
            height = marker.y - origin.y;
        }

        const Vec3 destination{
            marker.x - origin.x,
            height + kMarker_DestLift,
            marker.z - origin.z,
        };
        if (!FiniteCoordinate(destination))
            return MarkerStatus::InvalidCoordinates;

        LOG_OK("teleport: TeleportToMarker -> final destination (%.2f, %.2f, %.2f) [origin=(%.2f, %.2f, %.2f) height=%.2f lift=%.2f]",
            destination.x, destination.y, destination.z, origin.x, origin.y, origin.z, height, kMarker_DestLift);

        g_pendingDestX.store(destination.x, std::memory_order_relaxed);
        g_pendingDestY.store(destination.y, std::memory_order_relaxed);
        g_pendingDestZ.store(destination.z, std::memory_order_relaxed);
        g_pendingMarkerX.store(marker.x, std::memory_order_relaxed);
        g_pendingMarkerY.store(marker.y, std::memory_order_relaxed);
        g_pendingMarkerZ.store(marker.z, std::memory_order_relaxed);
        g_pendingMarkerAttempts.store(0, std::memory_order_relaxed);
        g_pendingFromMapMarker.store(true, std::memory_order_relaxed);
        g_pendingMarkerNotify.store(true, std::memory_order_relaxed);
        g_markerResultReady.store(false, std::memory_order_relaxed);
        g_pendingMarkerTp.store(true, std::memory_order_release);
        LOG("teleport: map marker queued for (%.2f, %.2f, %.2f).",
            destination.x, destination.y, destination.z);
        return MarkerStatus::Queued;
    }

    bool Teleport::ConsumeMarkerResult(MarkerStatus* status)
    {
        if (!status || !g_markerResultReady.exchange(false, std::memory_order_acq_rel))
            return false;
        *status = g_markerResult.load(std::memory_order_relaxed);
        return true;
    }

    bool Teleport::TeleportToCoordinates(float x, float y, float z)
    {
        const uintptr_t moveOwner = g_playerMoveOwner.load(std::memory_order_acquire);
        const uintptr_t markerPlayer = g_markerPlayer.load(std::memory_order_acquire);
        if (moveOwner < kMinPointer && markerPlayer < kMinPointer)
            return false;
        if (g_pendingMarkerTp.load(std::memory_order_acquire))
            return false;

        const Vec3 destination{ x, y, z };
        if (!FiniteCoordinate(destination))
            return false;

        g_cancelAutoGround.store(true, std::memory_order_release);
        g_pendingDestX.store(destination.x, std::memory_order_relaxed);
        g_pendingDestY.store(destination.y, std::memory_order_relaxed);
        g_pendingDestZ.store(destination.z, std::memory_order_relaxed);
        g_pendingMarkerAttempts.store(0, std::memory_order_relaxed);
        g_pendingFromMapMarker.store(false, std::memory_order_relaxed);
        g_pendingMarkerNotify.store(false, std::memory_order_relaxed);
        g_pendingMarkerTp.store(true, std::memory_order_release);

        return true;
    }
}

