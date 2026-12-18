#include "settings.h"
#include "tick_metrics.h"

#include <Windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <cerrno>
#include <type_traits>

#include "logger.h"
#include "state.h"
#include "localization.h"

namespace trinity
{
    // Set once by ClaimOwnership() in the process that presents the game. See
    // settings.h - only that process may write Trinity.ini.
    static bool g_owner = false;

    namespace fs = std::filesystem;
    // Empty until Load has read the whole file or established a first run.
    // Save must use that same path, even when the ASI moved on update.
    static fs::path g_iniPath;
    static fs::path g_backupIniPath;
    static bool g_replaceExisting = false;
    static bool g_restoredFromBackup = false;

    static bool IsInsideTempDir(const fs::path& p)
    {
        std::error_code ec;
        const auto tmp = fs::temp_directory_path(ec);
        if (ec || tmp.empty()) return false;
        const auto normP = p.lexically_normal().native();
        const auto normT = tmp.lexically_normal().native();
        if (normP.size() < normT.size()) return false;
        return _wcsnicmp(normP.c_str(), normT.c_str(), normT.size()) == 0;
    }

    // Per-Windows-user backup outside the game/mod-manager folder so updating or
    // reinstalling a new build never wipes this user's custom keybinds, while
    // leaving global defaults and release packages untouched for other users.
    static fs::path LocalUserBackupPath(const fs::path& modulePath)
    {
        if (IsInsideTempDir(modulePath))
            return {};
        wchar_t buf[MAX_PATH]{};
        const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
        if (!n || n >= MAX_PATH)
            return {};
        return fs::path(buf) / L"Trinity" / L"Trinity.ini";
    }

    static void MirrorFileToBackup(const fs::path& src, const fs::path& dst)
    {
        if (src.empty() || dst.empty()) return;
        std::error_code ec;
        fs::create_directories(dst.parent_path(), ec);
        if (ec) return;
        const auto tmp = dst.native() + L".tmp";
        if (!CopyFileW(src.c_str(), tmp.c_str(), FALSE))
            return;
        if (!MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_WRITE_THROUGH | MOVEFILE_REPLACE_EXISTING))
            DeleteFileW(tmp.c_str());
    }

    static fs::path IniPath(const fs::path& module, bool& exists)
    {
        const auto dir = module.parent_path();
        const auto local = dir / L"Trinity.ini";
        std::error_code ec;
        exists = fs::exists(local, ec);
        if (ec) return {};
        if (exists) return local;

        // The two install locations used by Build_Trinity.ps1 are siblings.
        const auto folder = dir.filename();
        const bool inBin = !_wcsicmp(folder.c_str(), L"bin64");
        if (!inBin && _wcsicmp(folder.c_str(), L"mods")) return local;
        const auto other = dir.parent_path() / (inBin ? L"mods" : L"bin64") / L"Trinity.ini";
        exists = fs::exists(other, ec);
        if (ec) return {};
        return exists ? other : local;
    }

    // A malformed value must not be interpreted as an intentional unbind (0).
    template<typename T>
    static bool ReadBind(const char* value, T& field)
    {
        value += strspn(value, " \t");
        if (*value == '-') return false;
        char* end = nullptr;
        errno = 0;
        // Virtual keys were decimal; pad masks also accept the legacy base prefixes.
        const unsigned long parsed = strtoul(value, &end, std::is_same_v<T, int> ? 10 : 0);
        constexpr unsigned int limit = std::is_same_v<T, int> ? 0xFFu : (0xFFFFu | kPadLTrigger | kPadRTrigger);
        if (end == value || errno == ERANGE || parsed > limit) return false;
        end += strspn(end, " \t\r\n");
        if (*end && *end != ';' && *end != '#') return false;
        field = static_cast<T>(parsed);
        return true;
    }

    static float ClampF(float v, float lo, float hi)
    {
        return v < lo ? lo : v > hi ? hi : v;
    }

    static int ClampI(int v, int lo, int hi)
    {
        return v < lo ? lo : v > hi ? hi : v;
    }

    void Settings::Load(const wchar_t* modulePath)
    {
        g_iniPath.clear();
        g_backupIniPath.clear();
        g_replaceExisting = false;
        g_restoredFromBackup = false;
        if (!modulePath) return;
        const auto path = IniPath(modulePath, g_replaceExisting);
        if (path.empty())
        {
            LOG_WARN("Could not locate Trinity.ini - saving disabled for this session.");
            return;
        }
        g_backupIniPath = LocalUserBackupPath(modulePath);

        fs::path loadPath = path;
        if (!g_replaceExisting)
        {
            std::error_code ec;
            if (!g_backupIniPath.empty() && fs::exists(g_backupIniPath, ec) && !ec)
            {
                loadPath = g_backupIniPath;
                g_restoredFromBackup = true;
            }
            else
            {
                g_iniPath = path;
                return;
            }
        }
        FILE* f = _wfopen(loadPath.c_str(), L"r");
        if (!f)
        {
            LOG_WARN("Could not read %ls - saving disabled for this session.", loadPath.c_str());
            return;
        }

        // Parse onto a default-constructed State so missing/garbled keys keep
        // their defaults, then apply in one step below.
        State vals;
        char  line[128];
        bool validBinds = true;
        bool hasSettings = false;
        while (fgets(line, sizeof(line), f))
        {
            const char* key = line;
            if (!strncmp(key, "\xEF\xBB\xBF", 3)) key += 3;
            key += strspn(key, " \t");
            if (*key == ';' || *key == '#') continue;
            char* eq = strchr(line, '=');
            if (!eq) continue;
            const char* val = eq + 1;
            while (eq > key && (eq[-1] == ' ' || eq[-1] == '\t')) --eq;
            *eq = 0;
            hasSettings = true;

            if      (!strcmp(key, "openKeyVk"))           validBinds &= ReadBind(val, vals.openKeyVk);
            else if (!strcmp(key, "openPadMask"))         validBinds &= ReadBind(val, vals.openPadMask);
            else if (!strcmp(key, "flyUpKeyVk"))          validBinds &= ReadBind(val, vals.flyUpKeyVk);
            else if (!strcmp(key, "flyDownKeyVk"))        validBinds &= ReadBind(val, vals.flyDownKeyVk);
            else if (!strcmp(key, "flyUpPadMask"))        validBinds &= ReadBind(val, vals.flyUpPadMask);
            else if (!strcmp(key, "flyDownPadMask"))      validBinds &= ReadBind(val, vals.flyDownPadMask);
            else if (!strcmp(key, "markerTeleportKeyVk")) validBinds &= ReadBind(val, vals.markerTeleportKeyVk);
            else if (!strcmp(key, "markerTeleportPadMask")) validBinds &= ReadBind(val, vals.markerTeleportPadMask);
            else if (!strcmp(key, "autoGroundLanding"))   vals.autoGroundLanding = atoi(val) != 0;
            else if (!strcmp(key, "markerFallbackHeight")) vals.markerFallbackHeight = strtof(val, nullptr);
            else if (!strcmp(key, "navSelectPadMask"))    validBinds &= ReadBind(val, vals.navSelectPadMask);
            else if (!strcmp(key, "navBackPadMask"))      validBinds &= ReadBind(val, vals.navBackPadMask);
            else if (!strcmp(key, "navClearPadMask"))     validBinds &= ReadBind(val, vals.navClearPadMask);
            else if (!strcmp(key, "navPrevTabPadMask"))   validBinds &= ReadBind(val, vals.navPrevTabPadMask);
            else if (!strcmp(key, "navNextTabPadMask"))   validBinds &= ReadBind(val, vals.navNextTabPadMask);
            else if (!strcmp(key, "navUpPadMask"))        validBinds &= ReadBind(val, vals.navUpPadMask);
            else if (!strcmp(key, "navDownPadMask"))      validBinds &= ReadBind(val, vals.navDownPadMask);
            else if (!strcmp(key, "navLeftPadMask"))      validBinds &= ReadBind(val, vals.navLeftPadMask);
            else if (!strcmp(key, "navRightPadMask"))     validBinds &= ReadBind(val, vals.navRightPadMask);
            else if (!strcmp(key, "navSelectKeyVk"))      validBinds &= ReadBind(val, vals.navSelectKeyVk);
            else if (!strcmp(key, "navBackKeyVk"))        validBinds &= ReadBind(val, vals.navBackKeyVk);
            else if (!strcmp(key, "navClearKeyVk"))       validBinds &= ReadBind(val, vals.navClearKeyVk);
            else if (!strcmp(key, "navPrevTabKeyVk"))     validBinds &= ReadBind(val, vals.navPrevTabKeyVk);
            else if (!strcmp(key, "navNextTabKeyVk"))     validBinds &= ReadBind(val, vals.navNextTabKeyVk);
            else if (!strcmp(key, "navUpKeyVk"))          validBinds &= ReadBind(val, vals.navUpKeyVk);
            else if (!strcmp(key, "navDownKeyVk"))        validBinds &= ReadBind(val, vals.navDownKeyVk);
            else if (!strcmp(key, "navLeftKeyVk"))        validBinds &= ReadBind(val, vals.navLeftKeyVk);
            else if (!strcmp(key, "navRightKeyVk"))       validBinds &= ReadBind(val, vals.navRightKeyVk);
            else if (!strcmp(key, "autoSave"))            vals.autoSave            = atoi(val) != 0;
            else if (!strcmp(key, "godMode"))             vals.godMode             = atoi(val) != 0;
            else if (!strcmp(key, "oneHitKill"))           vals.oneHitKill           = atoi(val) != 0;
            else if (!strcmp(key, "infDurability"))        vals.infDurability        = atoi(val) != 0;
            else if (!strcmp(key, "noFallDamage"))        vals.noFallDamage        = atoi(val) != 0;
            else if (!strcmp(key, "infStamina"))          vals.infStamina          = atoi(val) != 0;
            else if (!strcmp(key, "infMountStamina"))     vals.infMountStamina     = atoi(val) != 0;
            else if (!strcmp(key, "infSpirit"))           vals.infSpirit           = atoi(val) != 0;
            else if (!strcmp(key, "easyParry"))           vals.easyParry           = atoi(val) != 0;
            else if (!strcmp(key, "easyEvade"))           vals.easyEvade           = atoi(val) != 0;
            else if (!strcmp(key, "noBounty"))            vals.noBounty            = atoi(val) != 0;
            else if (!strcmp(key, "infBreath"))           vals.infBreath           = atoi(val) != 0;
            else if (!strcmp(key, "swimSpeed"))           vals.swimSpeed           = atoi(val) != 0;
            else if (!strcmp(key, "swimSpeedMult"))       vals.swimSpeedMult       = strtof(val, nullptr);
            else if (!strcmp(key, "shipGodMode"))         vals.shipGodMode         = atoi(val) != 0;
            else if (!strcmp(key, "shipSpeed"))           vals.shipSpeed           = atoi(val) != 0;
            else if (!strcmp(key, "shipSpeedMult"))       vals.shipSpeedMult       = strtof(val, nullptr);
            else if (!strcmp(key, "superGlideCompat"))    vals.superGlideCompat    = atoi(val) != 0;
            else if (!strcmp(key, "bypassStatCommit"))    vals.bypassStatCommit    = atoi(val) != 0;
            else if (!strcmp(key, "dmgOutMult"))          vals.dmgOutMult          = strtof(val, nullptr);
            else if (!strcmp(key, "dmgInMult"))           vals.dmgInMult           = strtof(val, nullptr);
            else if (!strcmp(key, "gameSpeed"))           vals.gameSpeed           = atoi(val) != 0;
            else if (!strcmp(key, "gameSpeedMult"))       vals.gameSpeedMult       = strtof(val, nullptr);
            else if (!strcmp(key, "timeFrozen"))          vals.timeFrozen          = atoi(val) != 0;
            else if (!strcmp(key, "superRun"))            vals.superRun            = atoi(val) != 0;
            else if (!strcmp(key, "superRunMult"))        vals.superRunMult        = strtof(val, nullptr);
            else if (!strcmp(key, "superJump"))           vals.superJump           = atoi(val) != 0;
            else if (!strcmp(key, "superJumpMult"))       vals.superJumpMult       = strtof(val, nullptr);
            else if (!strcmp(key, "freeFlight"))          vals.freeFlight          = atoi(val) != 0;
            else if (!strcmp(key, "flightSpeed"))         vals.flightSpeed         = strtof(val, nullptr);
            else if (!strcmp(key, "trustMult"))           vals.trustMult           = atoi(val) != 0;
            else if (!strcmp(key, "trustMultVal"))        vals.trustMultVal        = strtof(val, nullptr);
            else if (!strcmp(key, "petSlotLimit"))        vals.petSlotLimit        = atoi(val) != 0;
            else if (!strcmp(key, "petSlotLimitVal"))     vals.petSlotLimitVal     = atoi(val);
            else if (!strcmp(key, "invSlotSize"))         vals.invSlotSize         = atoi(val) != 0;
            else if (!strcmp(key, "invSlotSizeVal"))      vals.invSlotSizeVal      = atoi(val);
            else if (!strcmp(key, "invStackSize"))        vals.invStackSize        = atoi(val) != 0;
            else if (!strcmp(key, "invStackSizeVal"))     vals.invStackSizeVal     = atoi(val);
            else if (!strcmp(key, "forceClearSky"))       vals.forceClearSky       = atoi(val) != 0;
            else if (!strcmp(key, "rainIntensity"))       vals.rainIntensity       = strtof(val, nullptr);
            else if (!strcmp(key, "snowIntensity"))       vals.snowIntensity       = strtof(val, nullptr);
            else if (!strcmp(key, "dustIntensity"))       vals.dustIntensity       = strtof(val, nullptr);
            else if (!strcmp(key, "windMultiplier"))      vals.windMultiplier      = strtof(val, nullptr);
            else if (!strcmp(key, "windGust"))            vals.windGust            = strtof(val, nullptr);
            else if (!strcmp(key, "windTurbLift"))        vals.windTurbLift        = strtof(val, nullptr);
            else if (!strcmp(key, "noWind"))              vals.noWind              = atoi(val) != 0;
            else if (!strcmp(key, "cloudThick"))          vals.cloudThick          = strtof(val, nullptr);
            else if (!strcmp(key, "cloudTop"))            vals.cloudTop            = strtof(val, nullptr);
            else if (!strcmp(key, "cloudBase"))           vals.cloudBase           = strtof(val, nullptr);
            else if (!strcmp(key, "cloudScrollSpeed"))    vals.cloudScrollSpeed    = strtof(val, nullptr);
            else if (!strcmp(key, "fogA"))                vals.fogA                = strtof(val, nullptr);
            else if (!strcmp(key, "fogB"))                vals.fogB                = strtof(val, nullptr);
            else if (!strcmp(key, "clearDistantFog"))     vals.clearDistantFog     = atoi(val) != 0;
            else if (!strcmp(key, "weatherPreset"))       vals.weatherPreset       = atoi(val);
            else if (!strcmp(key, "showFps"))             vals.showFps             = atoi(val) != 0;
            else if (!strcmp(key, "showConsole"))         vals.showConsole         = atoi(val) != 0;
            else if (!strcmp(key, "menuScale"))           vals.menuScale           = strtof(val, nullptr);
            else if (!strcmp(key, "tooltipImageScale"))    vals.tooltipImageScale   = strtof(val, nullptr);
            else if (!strcmp(key, "showItemTooltip"))     vals.showItemTooltip     = atoi(val) != 0;
            else if (!strcmp(key, "fileLogging"))         vals.fileLogging         = atoi(val) != 0;
            else if (!strcmp(key, "perfLogging"))         vals.perfLogging         = atoi(val) != 0;
            else if (!strcmp(key, "themeIndex"))          vals.themeIndex          = atoi(val);
            else if (!strcmp(key, "playstationIcons"))    vals.playstationIcons    = atoi(val) != 0;
            else if (!strcmp(key, "language"))
            {
                snprintf(vals.languageCode, sizeof(vals.languageCode), "%s", val);
                size_t len = strlen(vals.languageCode);
                while (len > 0 && (vals.languageCode[len - 1] == '\r' || vals.languageCode[len - 1] == '\n' || vals.languageCode[len - 1] == ' '))
                    vals.languageCode[--len] = '\0';
            }

            else if (!strcmp(key, "useCustomFont"))       vals.useCustomFont       = atoi(val) != 0;
            else if (!strcmp(key, "builtInFontIndex"))    vals.builtInFontIndex    = atoi(val);
            else if (!strcmp(key, "customFont"))
            {
                snprintf(vals.customFont, sizeof(vals.customFont), "%s", val);
                size_t len = strlen(vals.customFont);
                while (len > 0 && (vals.customFont[len - 1] == '\r' || vals.customFont[len - 1] == '\n' || vals.customFont[len - 1] == ' '))
                    vals.customFont[--len] = '\0';
            }
            else if (!strncmp(key, "loc_", 4))
            {
                int idx = -1;
                char field[32] = "";
                if (sscanf(key, "loc_%31[a-z]_%d", field, &idx) == 2 && idx >= 0 && idx < 500)
                {
                    if (idx >= static_cast<int>(vals.savedLocations.size()))
                        vals.savedLocations.resize(idx + 1);
                    if (!strcmp(field, "name"))
                    {
                        snprintf(vals.savedLocations[idx].name, sizeof(vals.savedLocations[idx].name), "%s", val);
                        size_t len = strlen(vals.savedLocations[idx].name);
                        while (len > 0 && (vals.savedLocations[idx].name[len - 1] == '\r' || vals.savedLocations[idx].name[len - 1] == '\n'))
                            vals.savedLocations[idx].name[--len] = '\0';
                    }
                    else if (!strcmp(field, "x")) vals.savedLocations[idx].x = strtof(val, nullptr);
                    else if (!strcmp(field, "y")) vals.savedLocations[idx].y = strtof(val, nullptr);
                    else if (!strcmp(field, "z")) vals.savedLocations[idx].z = strtof(val, nullptr);
                }
            }
            else if (!strncmp(key, "loc", 3) && key[3] >= '0' && key[3] <= '9')
            {
                int idx = key[3] - '0';
                if (idx >= 0 && idx < 500)
                {
                    if (idx >= static_cast<int>(vals.savedLocations.size()))
                        vals.savedLocations.resize(idx + 1);
                    if (!strcmp(key + 4, "_name"))
                    {
                        snprintf(vals.savedLocations[idx].name, sizeof(vals.savedLocations[idx].name), "%s", val);
                        size_t len = strlen(vals.savedLocations[idx].name);
                        while (len > 0 && (vals.savedLocations[idx].name[len - 1] == '\r' || vals.savedLocations[idx].name[len - 1] == '\n'))
                            vals.savedLocations[idx].name[--len] = '\0';
                    }
                    else if (!strcmp(key + 4, "_x")) vals.savedLocations[idx].x = strtof(val, nullptr);
                    else if (!strcmp(key + 4, "_y")) vals.savedLocations[idx].y = strtof(val, nullptr);
                    else if (!strcmp(key + 4, "_z")) vals.savedLocations[idx].z = strtof(val, nullptr);
                }
            }
        }
        const bool readOk = !ferror(f) && feof(f);
        if (fclose(f) != 0 || !readOk || !hasSettings)
        {
            LOG_WARN("Could not fully read %ls - saving disabled for this session.", path.c_str());
            return;
        }
        if (validBinds)
            g_iniPath = path;
        else
            LOG_WARN("Invalid keybind in %ls - saving disabled for this session.", path.c_str());

        State& st  = State::Get();
        st.autoSave      = vals.autoSave;
        st.fileLogging   = vals.fileLogging;
        st.perfLogging   = vals.perfLogging || GetEnvironmentVariableW(L"TRINITY_PERF", nullptr, 0) > 0;
        core::TickMetrics::SetEnabled(st.perfLogging);
        st.themeIndex    = vals.themeIndex;
        st.playstationIcons = vals.playstationIcons;
        st.useCustomFont = vals.useCustomFont;
        st.builtInFontIndex = vals.builtInFontIndex;
        st.superGlideCompat = vals.superGlideCompat;
        st.bypassStatCommit = vals.bypassStatCommit;
        snprintf(st.customFont, sizeof(st.customFont), "%s", vals.customFont);

        st.savedLocations.clear();
        for (const auto& loc : vals.savedLocations)
        {
            if (loc.name[0] != '\0' || loc.x != 0.0f || loc.y != 0.0f || loc.z != 0.0f)
                st.savedLocations.push_back(loc);
        }

        // Binds survive independently of feature Auto Save. Zero disables
        // that device; the trigger bits are part of the stored combo.
        st.openKeyVk = vals.openKeyVk;
        st.openPadMask = vals.openPadMask;
        st.flyUpKeyVk = vals.flyUpKeyVk;
        st.flyDownKeyVk = vals.flyDownKeyVk;
        st.flyUpPadMask = vals.flyUpPadMask;
        st.flyDownPadMask = vals.flyDownPadMask;
        st.markerTeleportKeyVk = vals.markerTeleportKeyVk;
        st.markerTeleportPadMask = vals.markerTeleportPadMask;
        st.autoGroundLanding = vals.autoGroundLanding;
        if (vals.markerFallbackHeight >= 50.0f && vals.markerFallbackHeight <= 5000.0f)
            st.markerFallbackHeight = vals.markerFallbackHeight;

        st.navSelectPadMask   = vals.navSelectPadMask;
        st.navBackPadMask     = vals.navBackPadMask;
        st.navClearPadMask    = vals.navClearPadMask;
        st.navPrevTabPadMask  = vals.navPrevTabPadMask;
        st.navNextTabPadMask  = vals.navNextTabPadMask;
        st.navUpPadMask       = vals.navUpPadMask;
        st.navDownPadMask     = vals.navDownPadMask;
        st.navLeftPadMask     = vals.navLeftPadMask;
        st.navRightPadMask    = vals.navRightPadMask;
        st.navSelectKeyVk     = vals.navSelectKeyVk;
        st.navBackKeyVk       = vals.navBackKeyVk;
        st.navClearKeyVk      = vals.navClearKeyVk;
        st.navPrevTabKeyVk    = vals.navPrevTabKeyVk;
        st.navNextTabKeyVk    = vals.navNextTabKeyVk;
        st.navUpKeyVk         = vals.navUpKeyVk;
        st.navDownKeyVk       = vals.navDownKeyVk;
        st.navLeftKeyVk       = vals.navLeftKeyVk;
        st.navRightKeyVk      = vals.navRightKeyVk;

        if (!st.autoSave)
        {
            if (g_restoredFromBackup)
                LOG_OK("Trinity.ini keybinds restored from local user backup (Auto Save off).");
            else
                LOG_OK("Trinity.ini loaded - restored keybinds (Auto Save off).");
            return; // remembered the preference, but features start clean
        }

        // Clamp the floats to the same ranges the menu rows enforce, in case
        // the file was hand-edited.
        st.godMode         = vals.godMode;
        st.oneHitKill      = vals.oneHitKill;
        st.infDurability   = vals.infDurability;
        st.noFallDamage    = vals.noFallDamage;
        st.infStamina      = vals.infStamina;
        st.infMountStamina = vals.infMountStamina || vals.infStamina;
        st.infSpirit       = vals.infSpirit;
        st.easyParry       = vals.easyParry;
        st.easyEvade       = vals.easyEvade;
        st.noBounty        = vals.noBounty;
        st.infBreath       = vals.infBreath;
        st.swimSpeed       = vals.swimSpeed;
        st.swimSpeedMult   = ClampF(vals.swimSpeedMult, 1.0f, 5.0f);
        st.shipGodMode     = vals.shipGodMode;
        st.shipSpeed       = vals.shipSpeed;
        st.shipSpeedMult   = ClampF(vals.shipSpeedMult, 1.0f, 5.0f);
        st.dmgOutMult    = ClampF(vals.dmgOutMult, 0.0f, 20.0f);
        st.dmgInMult     = ClampF(vals.dmgInMult, 0.0f, 10.0f);
        st.gameSpeed     = vals.gameSpeed;
        st.gameSpeedMult = ClampF(vals.gameSpeedMult, 0.1f, 5.0f);
        st.timeFrozen    = vals.timeFrozen;
        st.superRun      = vals.superRun;
        st.superRunMult  = ClampF(vals.superRunMult, 1.0f, 10.0f);
        st.superJump     = vals.superJump;
        st.superJumpMult = ClampF(vals.superJumpMult, 1.0f, 10.0f);
        st.freeFlight    = vals.freeFlight;
        st.flightSpeed   = ClampF(vals.flightSpeed, 1.0f, 40.0f);
        st.trustMult     = vals.trustMult;
        st.trustMultVal  = ClampF(vals.trustMultVal, 1.0f, 100.0f);
        st.petSlotLimit    = vals.petSlotLimit;
        st.petSlotLimitVal = ClampI(vals.petSlotLimitVal, 30, 999);
        st.invSlotSize     = vals.invSlotSize;
        st.invSlotSizeVal  = ClampI(vals.invSlotSizeVal, 1, 1460); // 1460 (0x5B4) verified engine hard cap
        st.invStackSize    = vals.invStackSize;
        st.invStackSizeVal = ClampI(vals.invStackSizeVal, 1, 999999999);
        st.showFps       = vals.showFps;
        st.showConsole   = vals.showConsole;
        st.menuScale     = ClampF(vals.menuScale, 0.5f, 2.5f);
        st.tooltipImageScale = vals.tooltipImageScale > 0.1f ? vals.tooltipImageScale : 1.0f;
        st.showItemTooltip = vals.showItemTooltip;

        // Apply language setting
        snprintf(st.languageCode, sizeof(st.languageCode), "%s", vals.languageCode);
        loc::SetLanguageByCode(st.languageCode);
        st.languageIndex = loc::GetCurrentLanguageIndex();

        if (g_restoredFromBackup)
            LOG_OK("Trinity.ini restored from local user backup (%ls).", loadPath.c_str());
        else
            LOG_OK("Trinity.ini loaded - restored feature settings from last session.");
    }

    void Settings::ClaimOwnership()
    {
        g_owner = true;
        if (g_iniPath.empty() || g_backupIniPath.empty())
            return;
        if (g_replaceExisting)
        {
            // Keep local user backup synced with the live game-folder Trinity.ini
            // (including manual edits) so mod updates can never wipe keybinds.
            MirrorFileToBackup(g_iniPath, g_backupIniPath);
        }
        else if (g_restoredFromBackup)
        {
            // Restore Trinity.ini back into the game folder when a mod update removed it.
            MirrorFileToBackup(g_backupIniPath, g_iniPath);
            std::error_code ec;
            if (fs::exists(g_iniPath, ec) && !ec)
                g_replaceExisting = true;
        }
    }

    void Settings::Save()
    {
        // Never let a process without a menu write its startup snapshot back.
        if (!g_owner || g_iniPath.empty())
            return;

        const auto tmp = g_iniPath.native() + L".tmp";

        // Write through a temp file and swap it in, so an interrupted save (the
        // shutdown one runs while the process is already tearing down) can never
        // leave a truncated Trinity.ini behind - the old file survives instead.
        const State& st = State::Get();
        FILE* f = _wfopen(tmp.c_str(), L"wc"); // commit buffered data on flush
        if (!f)
        {
            LOG_WARN("Could not write %ls - settings not saved.", tmp.c_str());
            return;
        }

        int written = fprintf(f,
                "; Trinity feature settings - managed from the in-game SYSTEM tab.\n"
                "; *KeyVk = Win32 virtual-key code; *PadMask = XInput button mask.\n"
                "openKeyVk=%d\n"
                "openPadMask=%u\n"
                "flyUpKeyVk=%d\n"
                "flyDownKeyVk=%d\n"
                "flyUpPadMask=%u\n"
                "flyDownPadMask=%u\n"
                "markerTeleportKeyVk=%d\n"
                "markerTeleportPadMask=%u\n"
                "autoGroundLanding=%d\n"
                "markerFallbackHeight=%.3f\n"
                "navSelectPadMask=%u\n"
                "navBackPadMask=%u\n"
                "navClearPadMask=%u\n"
                "navPrevTabPadMask=%u\n"
                "navNextTabPadMask=%u\n"
                "navUpPadMask=%u\n"
                "navDownPadMask=%u\n"
                "navLeftPadMask=%u\n"
                "navRightPadMask=%u\n"
                "navSelectKeyVk=%d\n"
                "navBackKeyVk=%d\n"
                "navClearKeyVk=%d\n"
                "navPrevTabKeyVk=%d\n"
                "navNextTabKeyVk=%d\n"
                "navUpKeyVk=%d\n"
                "navDownKeyVk=%d\n"
                "navLeftKeyVk=%d\n"
                "navRightKeyVk=%d\n"
                "autoSave=%d\n"
                "godMode=%d\n"
                "oneHitKill=%d\n"
                "infDurability=%d\n"
                "noFallDamage=%d\n"
                "infStamina=%d\n"
                "infMountStamina=%d\n"
                "infSpirit=%d\n"
                "easyParry=%d\n"
                "easyEvade=%d\n"
                "noBounty=%d\n"
                "infBreath=%d\n"
                "swimSpeed=%d\n"
                "swimSpeedMult=%.3f\n"
                "shipGodMode=%d\n"
                "shipSpeed=%d\n"
                "shipSpeedMult=%.3f\n"
                "superGlideCompat=%d\n"
                "bypassStatCommit=%d\n"
                "dmgOutMult=%.3f\n"
                "dmgInMult=%.3f\n"
                "gameSpeed=%d\n"
                "gameSpeedMult=%.3f\n"
                "timeFrozen=%d\n"
                "superRun=%d\n"
                "superRunMult=%.3f\n"
                "superJump=%d\n"
                "superJumpMult=%.3f\n"
                "freeFlight=%d\n"
                "flightSpeed=%.3f\n"
                "trustMult=%d\n"
                "trustMultVal=%.3f\n"
                "petSlotLimit=%d\n"
                "petSlotLimitVal=%d\n"
                "invSlotSize=%d\n"
                "invSlotSizeVal=%d\n"
                "invStackSize=%d\n"
                "invStackSizeVal=%d\n"
                "forceClearSky=%d\n"
                "rainIntensity=%.3f\n"
                "snowIntensity=%.3f\n"
                "dustIntensity=%.3f\n"
                "windMultiplier=%.3f\n"
                "windGust=%.3f\n"
                "windTurbLift=%.3f\n"
                "noWind=%d\n"
                "cloudThick=%.3f\n"
                "cloudTop=%.3f\n"
                "cloudBase=%.3f\n"
                "cloudScrollSpeed=%.3f\n"
                "fogA=%.3f\n"
                "fogB=%.3f\n"
                "clearDistantFog=%d\n"
                "weatherPreset=%d\n"
                "showFps=%d\n"
                "showConsole=%d\n"
                "menuScale=%.3f\n"
                "tooltipImageScale=%.3f\n"
                "showItemTooltip=%d\n"
                "fileLogging=%d\n"
                "perfLogging=%d\n"
                "themeIndex=%d\n"
                "playstationIcons=%d\n"
                "language=%s\n"
                "useCustomFont=%d\n"
                "builtInFontIndex=%d\n"
                "customFont=%s\n",
                st.openKeyVk,
                st.openPadMask,
                st.flyUpKeyVk,
                st.flyDownKeyVk,
                st.flyUpPadMask,
                st.flyDownPadMask,
                st.markerTeleportKeyVk,
                st.markerTeleportPadMask,
                st.autoGroundLanding ? 1 : 0,
                st.markerFallbackHeight,
                st.navSelectPadMask,
                st.navBackPadMask,
                st.navClearPadMask,
                st.navPrevTabPadMask,
                st.navNextTabPadMask,
                st.navUpPadMask,
                st.navDownPadMask,
                st.navLeftPadMask,
                st.navRightPadMask,
                st.navSelectKeyVk,
                st.navBackKeyVk,
                st.navClearKeyVk,
                st.navPrevTabKeyVk,
                st.navNextTabKeyVk,
                st.navUpKeyVk,
                st.navDownKeyVk,
                st.navLeftKeyVk,
                st.navRightKeyVk,
                st.autoSave ? 1 : 0,
                st.godMode ? 1 : 0,
                st.oneHitKill ? 1 : 0,
                st.infDurability ? 1 : 0,
                st.noFallDamage ? 1 : 0,
                st.infStamina ? 1 : 0,
                st.infMountStamina ? 1 : 0,
                st.infSpirit ? 1 : 0,
                st.easyParry ? 1 : 0,
                st.easyEvade ? 1 : 0,
                st.noBounty ? 1 : 0,
                st.infBreath ? 1 : 0,
                st.swimSpeed ? 1 : 0,
                st.swimSpeedMult,
                st.shipGodMode ? 1 : 0,
                st.shipSpeed ? 1 : 0,
                st.shipSpeedMult,
                st.superGlideCompat ? 1 : 0,
                st.bypassStatCommit ? 1 : 0,
                st.dmgOutMult,
                st.dmgInMult,
                st.gameSpeed ? 1 : 0,
                st.gameSpeedMult,
                st.timeFrozen ? 1 : 0,
                st.superRun ? 1 : 0,
                st.superRunMult,
                st.superJump ? 1 : 0,
                st.superJumpMult,
                st.freeFlight ? 1 : 0,
                st.flightSpeed,
                st.trustMult ? 1 : 0,
                st.trustMultVal,
                st.petSlotLimit ? 1 : 0,
                st.petSlotLimitVal,
                st.invSlotSize ? 1 : 0,
                st.invSlotSizeVal,
                st.invStackSize ? 1 : 0,
                st.invStackSizeVal,
                st.forceClearSky ? 1 : 0,
                st.rainIntensity,
                st.snowIntensity,
                st.dustIntensity,
                st.windMultiplier,
                st.windGust,
                st.windTurbLift,
                st.noWind ? 1 : 0,
                st.cloudThick,
                st.cloudTop,
                st.cloudBase,
                st.cloudScrollSpeed,
                st.fogA,
                st.fogB,
                st.clearDistantFog ? 1 : 0,
                st.weatherPreset,
                st.showFps ? 1 : 0,
                st.showConsole ? 1 : 0,
                st.menuScale,
                st.tooltipImageScale,
                st.showItemTooltip ? 1 : 0,
                st.fileLogging ? 1 : 0,
                st.perfLogging ? 1 : 0,
                st.themeIndex,
                st.playstationIcons ? 1 : 0,
                loc::GetLanguageCode(st.languageIndex),
                st.useCustomFont ? 1 : 0,
                st.builtInFontIndex,
                st.customFont);

        for (size_t i = 0; written >= 0 && i < st.savedLocations.size(); ++i)
        {
            const auto& loc = st.savedLocations[i];
            if (loc.name[0] != '\0' || loc.x != 0.0f || loc.y != 0.0f || loc.z != 0.0f)
            {
                written = fprintf(f, "loc_name_%zu=%s\nloc_x_%zu=%.3f\nloc_y_%zu=%.3f\nloc_z_%zu=%.3f\n",
                                  i, loc.name[0] ? loc.name : "Saved Spot", i, loc.x, i, loc.y, i, loc.z);
            }
        }
        const bool ok = written >= 0 && !ferror(f) && fflush(f) == 0;
        // A first-run snapshot must not replace a file that appeared after Load.
        const DWORD flags = MOVEFILE_WRITE_THROUGH | (g_replaceExisting ? MOVEFILE_REPLACE_EXISTING : 0);
        if (fclose(f) != 0 || !ok || !MoveFileExW(tmp.c_str(), g_iniPath.c_str(), flags))
        {
            LOG_WARN("Could not update %ls - settings not saved.", g_iniPath.c_str());
            DeleteFileW(tmp.c_str());
            return;
        }
        g_replaceExisting = true;
        if (!g_backupIniPath.empty())
            MirrorFileToBackup(g_iniPath, g_backupIniPath);
    }

    void Settings::ResetFeatures()
    {
        // Copy the defaults straight off a fresh State so this can never
        // drift from the initializers in state.h. Menu/session state
        // (menuOpen, textCapture, autoSave) is deliberately left alone.
        const State def;
        State&      st = State::Get();
        st.godMode              = def.godMode;
        st.oneHitKill           = def.oneHitKill;
        st.infDurability        = def.infDurability;
        st.noFallDamage         = def.noFallDamage;
        st.infStamina           = def.infStamina;
        st.infMountStamina      = def.infMountStamina;
        st.infSpirit            = def.infSpirit;
        st.easyParry            = def.easyParry;
        st.easyEvade            = def.easyEvade;
        st.noBounty             = def.noBounty;
        st.infBreath            = def.infBreath;
        st.swimSpeed            = def.swimSpeed;
        st.swimSpeedMult        = def.swimSpeedMult;
        st.shipGodMode          = def.shipGodMode;
        st.shipSpeed            = def.shipSpeed;
        st.shipSpeedMult        = def.shipSpeedMult;
        st.dmgOutMult           = def.dmgOutMult;
        st.dmgInMult            = def.dmgInMult;
        st.gameSpeed            = def.gameSpeed;
        st.gameSpeedMult        = def.gameSpeedMult;
        st.timeFrozen           = def.timeFrozen;
        st.superRun             = def.superRun;
        st.superRunMult         = def.superRunMult;
        st.superJump            = def.superJump;
        st.superJumpMult        = def.superJumpMult;
        st.freeFlight           = def.freeFlight;
        st.flightSpeed          = def.flightSpeed;
        st.markerFallbackHeight = def.markerFallbackHeight;
        st.trustMult            = def.trustMult;
        st.trustMultVal         = def.trustMultVal;
        st.petSlotLimit         = def.petSlotLimit;
        st.petSlotLimitVal      = def.petSlotLimitVal;
        st.invSlotSize          = def.invSlotSize;
        st.invSlotSizeVal       = def.invSlotSizeVal;
        st.invStackSize         = def.invStackSize;
        st.invStackSizeVal      = def.invStackSizeVal;
        st.showFps              = def.showFps;
        st.perfLogging          = def.perfLogging;
        core::TickMetrics::SetEnabled(st.perfLogging);
    }

    void Settings::ResetBinds()
    {
        const State def;
        State&      st = State::Get();
        st.openKeyVk              = def.openKeyVk;
        st.openPadMask            = def.openPadMask;
        st.flyUpKeyVk             = def.flyUpKeyVk;
        st.flyDownKeyVk           = def.flyDownKeyVk;
        st.flyUpPadMask           = def.flyUpPadMask;
        st.flyDownPadMask         = def.flyDownPadMask;
        st.markerTeleportKeyVk    = def.markerTeleportKeyVk;
        st.markerTeleportPadMask  = def.markerTeleportPadMask;
        st.navSelectPadMask       = def.navSelectPadMask;
        st.navBackPadMask         = def.navBackPadMask;
        st.navClearPadMask        = def.navClearPadMask;
        st.navPrevTabPadMask      = def.navPrevTabPadMask;
        st.navNextTabPadMask      = def.navNextTabPadMask;
        st.navUpPadMask           = def.navUpPadMask;
        st.navDownPadMask         = def.navDownPadMask;
        st.navLeftPadMask         = def.navLeftPadMask;
        st.navRightPadMask        = def.navRightPadMask;
        st.navSelectKeyVk         = def.navSelectKeyVk;
        st.navBackKeyVk           = def.navBackKeyVk;
        st.navClearKeyVk          = def.navClearKeyVk;
        st.navPrevTabKeyVk        = def.navPrevTabKeyVk;
        st.navNextTabKeyVk        = def.navNextTabKeyVk;
        st.navUpKeyVk             = def.navUpKeyVk;
        st.navDownKeyVk           = def.navDownKeyVk;
        st.navLeftKeyVk           = def.navLeftKeyVk;
        st.navRightKeyVk          = def.navRightKeyVk;
    }
}
