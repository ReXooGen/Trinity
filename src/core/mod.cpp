#include "mod.h"
#include <MinHook.h>
#include "logger.h"
#include "settings.h"
#include "state.h"
#include "version.h"
#include "build_timestamp.h"
#include "localization.h"
#include "version_detect.h"
#include "../gui/menu.h"
#include "../hooks/dx12_hook.h"
#include "../game/player.h"
#include "../game/teleport.h"
#include "../game/inventory.h"
#include "../game/world.h"
#include "../game/dye.h"
#include "../game/equipment.h"
#include "../game/friendly.h"
#if defined(TRINITY_EXTENDED)
#include "../game/dlc.h"
#endif

namespace trinity
{
    void Mod::Initialize(HMODULE module)
    {
        if (m_initialized)
            return;

        m_module = module;
        Logger::InitFileLogging(module);
        LOG("Trinity v%s initializing (built %s).", TRINITY_VERSION, TRINITY_BUILD_TIME);

        // Detect and log game version on startup
        core::GetGameVersion();

        // Initialize localization subsystem (scans Trinity_*.ini beside Trinity.asi)
        loc::Init();

        // Restore last session's feature settings (Trinity.ini) before the
        // feature hooks install, so restored toggles apply from frame one.
        wchar_t modulePath[MAX_PATH];
        const DWORD length = GetModuleFileNameW(module, modulePath, MAX_PATH);
        Settings::Load(length && length < MAX_PATH ? modulePath : nullptr);

        if (MH_Initialize() != MH_OK)
        {
            LOG("MinHook initialization failed.");
            return;
        }

        if (!hooks::InstallDX12Hooks())
        {
            LOG("Failed to install DX12 hooks.");
            MH_Uninitialize();
            return;
        }

        // Gameplay features. Non-fatal: if a signature ever fails to resolve
        // the overlay still runs, the feature is just disabled and logged.
        if (core::GetGameVersion().isSupported)
        {
            game::Player::Install();    // God Mode / Infinite Stamina
            game::Teleport::Install();  // Live position tracking / Fast Travel
            game::Inventory::Install(); // Item browser / quantity editor
            game::World::Install();     // Game Speed / Time of Day (Freeze, Advance)
            game::Dye::Install();       // Armor dye / material / repair look
            game::Equipment::Install(); // Abyss-gear socket editor
            game::Friendly::Install();  // Trust Multiplier (gift/feed/tame)
#if defined(TRINITY_EXTENDED)
            game::DLC::Install();
#endif
        }
        else
        {
            LOG_WARN("Gameplay hooks disabled for an unverified PE revision; overlay remains available.");
        }

        m_initialized = true;
        const auto& st = State::Get();
        LOG_OK("Ready - menu keyboard: %s (VK %d); controller: %s (mask %u).",
               gui::KeyName(st.openKeyVk), st.openKeyVk, gui::PadMaskName(st.openPadMask), st.openPadMask);
    }

    void Mod::Shutdown()
    {
        if (!m_initialized)
            return;

        // Menu changes already save as they happen; this catches anything
        // mutated outside the menu since the last write. In the launcher this
        // is inert - Save() only writes for the process that owns the file.
        if (State::Get().autoSave)
            Settings::Save();

        game::Player::Remove();
        game::Teleport::Remove();
        game::Inventory::Remove();
        game::World::Remove();
        game::Dye::Remove();
        game::Equipment::Remove();
        game::Friendly::Remove();
#if defined(TRINITY_EXTENDED)
        game::DLC::Remove();
#endif
        hooks::RemoveDX12Hooks();
        MH_Uninitialize();
        Logger::Shutdown();
        m_initialized = false;
    }
}

