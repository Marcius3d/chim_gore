// CHIM Gore - SKSE plugin, CHIM build (the CHIM (Legacy) build is ../../SkyrimPlugin/src/main.cpp)
//
// Watches deaths caused by the player or followers, asks Next-Gen Decapitations and
// Dismembering Framework what was severed, records each gory kill in CHIM as a
// plugin.chim-gore.gore context event and, after combat has ended and a short delay has
// passed, asks one follower for a turn (CHIM_API requestTurn).
//
// No ESP/ESL is required. All integrations are optional: if a supported mod is missing,
// that part is skipped. Everything goes through CHIM_API (chim.dll); this plugin opens no
// HTTP connection of its own. Settings are the chim-gore plugin settings in CHIM; while
// CHIM has not sent them, Data/SKSE/Plugins/CHIMGore.ini gives the defaults.

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include "CHIM_API.h"

#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/sinks/dist_sink.h>
#include <spdlog/sinks/ringbuffer_sink.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cctype>
#include <condition_variable>
#include <cstddef>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#    define NOMINMAX
#endif
#include <windows.h>

namespace logger = SKSE::log;
using namespace std::chrono_literals;

namespace
{
    constexpr const char* kPluginVersion = "0.3.4";
    constexpr const char* kNotifyPrefix = "CHIM-gore: ";
    constexpr const char* kNgdPlugin = "Next-Gen Decapitations.esp";
    constexpr const char* kDfPlugin = "Dismembering Framework.esm";
    constexpr const char* kPluginId = "chim-gore";               // CHIM/Plugins/chim-gore/plugin.json
    constexpr const char* kGoreEvent = "plugin.chim-gore.gore";  // its event type, also used for the reaction turn
    constexpr float kUnitsPerMeter = 70.0f;  // Skyrim: ~1.43 cm per unit

    // The table chim.dll sends once at kPostPostLoad; null when CHIM is not installed.
    const ChimApi::ChimApiV1* g_chim = nullptr;

    // ------------------------------------------------------------------------------------
    // Settings: INI defaults, overridden by the chim-gore plugin settings in CHIM.
    // Only read and written on the game thread.
    // ------------------------------------------------------------------------------------
    struct Settings
    {
        bool enabled{true};
        bool debug{false};
        bool useNgd{true};
        bool useDf{true};
        bool logEachEvent{true};
        bool reflectAfterCombat{true};
        bool includePlayerKills{true};
        float checkDelaySeconds{2.5f};
        float reflectDelayMinSeconds{8.0f};
        float reflectDelayMaxSeconds{20.0f};
        float followerRangeUnits{3000.0f};
        float headSearchRadiusUnits{2500.0f};
        int maxSummaryLines{3};
        int logLevel{2};  // 0 error, 1 warn, 2 info, 3 debug
    };

    Settings g_settings;
    Settings g_iniSettings;  // CHIMGore.ini values: the defaults while CHIM has not sent a setting
    std::atomic<bool> g_serverReachable{false};

    const char* kGoreIni = "Data\\SKSE\\Plugins\\CHIMGore.ini";

    std::string Trim(std::string s)
    {
        const auto notSpace = [](unsigned char c) { return !std::isspace(c); };
        s.erase(s.begin(), std::find_if(s.begin(), s.end(), notSpace));
        s.erase(std::find_if(s.rbegin(), s.rend(), notSpace).base(), s.end());
        return s;
    }

    std::string ToLower(std::string s)
    {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return s;
    }

    bool ReadBool(const char* section, const char* key, bool def)
    {
        return GetPrivateProfileIntA(section, key, def ? 1 : 0, kGoreIni) != 0;
    }

    int ReadInt(const char* section, const char* key, int def)
    {
        return static_cast<int>(GetPrivateProfileIntA(section, key, def, kGoreIni));
    }

    float ReadFloat(const char* section, const char* key, float def)
    {
        char buffer[64]{};
        GetPrivateProfileStringA(section, key, "", buffer, sizeof(buffer), kGoreIni);
        try {
            return buffer[0] ? std::stof(buffer) : def;
        } catch (...) {
            return def;
        }
    }

    void ClampSettings(Settings& s)
    {
        s.logLevel = std::clamp(s.logLevel, 0, 3);
        s.checkDelaySeconds = std::clamp(s.checkDelaySeconds, 0.5f, 10.0f);
        s.reflectDelayMinSeconds = std::clamp(s.reflectDelayMinSeconds, 0.0f, 600.0f);
        s.reflectDelayMaxSeconds = std::clamp(s.reflectDelayMaxSeconds, s.reflectDelayMinSeconds, 600.0f);
        s.followerRangeUnits = std::clamp(s.followerRangeUnits, 200.0f, 20000.0f);
        s.headSearchRadiusUnits = std::clamp(s.headSearchRadiusUnits, 200.0f, 8000.0f);
        s.maxSummaryLines = std::clamp(s.maxSummaryLines, 1, 6);
    }

    void LoadIniSettings()
    {
        auto& s = g_settings;
        s.enabled = ReadBool("General", "bEnabled", s.enabled);
        s.debug = ReadBool("General", "bDebug", ReadBool("General", "bDebugNotifications", s.debug));
        s.logEachEvent = ReadBool("General", "bLogEachEvent", s.logEachEvent);
        s.reflectAfterCombat = ReadBool("General", "bReflectAfterCombat", s.reflectAfterCombat);
        s.includePlayerKills = ReadBool("General", "bIncludePlayerKills", s.includePlayerKills);
        s.logLevel = ReadInt("General", "iLogLevel", s.logLevel);
        s.useNgd = ReadBool("Mods", "bUseNextGenDecapitations", s.useNgd);
        s.useDf = ReadBool("Mods", "bUseDismemberingFramework", s.useDf);
        s.checkDelaySeconds = ReadFloat("Timing", "fCheckDelaySeconds", s.checkDelaySeconds);
        s.reflectDelayMinSeconds = ReadFloat("Timing", "fReflectDelayMinSeconds", s.reflectDelayMinSeconds);
        s.reflectDelayMaxSeconds = ReadFloat("Timing", "fReflectDelayMaxSeconds", s.reflectDelayMaxSeconds);
        s.followerRangeUnits = ReadFloat("Range", "fFollowerRangeUnits", s.followerRangeUnits);
        s.headSearchRadiusUnits = ReadFloat("Range", "fHeadSearchRadiusUnits", s.headSearchRadiusUnits);
        s.maxSummaryLines = ReadInt("Text", "iMaxSummaryLines", s.maxSummaryLines);
        ClampSettings(s);
        g_iniSettings = s;
    }

    // ------------------------------------------------------------------------------------
    // Logging: Documents/My Games/Skyrim Special Edition/SKSE/chim-gore.log, plus an in-memory
    // tail that is sent to the server for the diagnostics page.
    // ------------------------------------------------------------------------------------
    std::shared_ptr<spdlog::sinks::ringbuffer_sink_mt> g_logTail;
    std::mutex g_logSentMutex;
    std::set<std::string> g_logSent;  // lines already delivered (bounded below)

    void SetupLog()
    {
        auto dist = std::make_shared<spdlog::sinks::dist_sink_mt>();
        if (auto dir = logger::log_directory()) {
            dist->add_sink(std::make_shared<spdlog::sinks::basic_file_sink_mt>((*dir / "chim-gore.log").string(), true));
        }
        g_logTail = std::make_shared<spdlog::sinks::ringbuffer_sink_mt>(300);
        dist->add_sink(g_logTail);
        auto log = std::make_shared<spdlog::logger>("global log", std::move(dist));
        log->set_level(spdlog::level::info);
        log->flush_on(spdlog::level::info);
        spdlog::set_default_logger(std::move(log));
        spdlog::set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%l] %v");
    }

    void ApplyLogLevel()
    {
        static constexpr spdlog::level::level_enum levels[] = {
            spdlog::level::err, spdlog::level::warn, spdlog::level::info, spdlog::level::debug
        };
        const auto level = g_settings.debug ? spdlog::level::debug : levels[g_settings.logLevel];
        spdlog::set_level(level);
        spdlog::flush_on(level);
    }

    // ------------------------------------------------------------------------------------
    // On-screen notifications (shown where the HUD puts them; with SkyHUD top right).
    // ------------------------------------------------------------------------------------
    void Notify(const std::string& text, bool always = false)
    {
        auto show = [text, always]() {
            if (always || g_settings.debug) {
                RE::DebugNotification((std::string(kNotifyPrefix) + text).c_str());
            }
        };
        if (auto tasks = SKSE::GetTaskInterface()) {
            tasks->AddTask(show);
        }
    }

    // ------------------------------------------------------------------------------------
    // Tiny scheduler: runs callbacks on the game thread after a delay.
    // ------------------------------------------------------------------------------------
    class Scheduler
    {
    public:
        static Scheduler& Get()
        {
            static Scheduler instance;
            return instance;
        }

        void After(std::chrono::milliseconds delay, std::function<void()> fn)
        {
            {
                std::lock_guard lock(_mutex);
                _jobs.push_back({ std::chrono::steady_clock::now() + delay, std::move(fn) });
            }
            _cv.notify_one();
        }

        void Start()
        {
            if (_running.exchange(true)) {
                return;
            }
            std::thread([this]() { Loop(); }).detach();
        }

    private:
        struct Job
        {
            std::chrono::steady_clock::time_point due;
            std::function<void()> fn;
        };

        void Loop()
        {
            std::unique_lock lock(_mutex);
            while (_running) {
                _cv.wait_for(lock, 250ms);
                const auto now = std::chrono::steady_clock::now();
                std::vector<std::function<void()>> ready;
                for (auto it = _jobs.begin(); it != _jobs.end();) {
                    if (it->due <= now) {
                        ready.push_back(std::move(it->fn));
                        it = _jobs.erase(it);
                    } else {
                        ++it;
                    }
                }
                if (ready.empty()) {
                    continue;
                }
                lock.unlock();
                if (auto tasks = SKSE::GetTaskInterface()) {
                    for (auto& fn : ready) {
                        tasks->AddTask([fn = std::move(fn)]() {
                            try {
                                fn();
                            } catch (const std::exception& e) {
                                logger::error("Scheduled task failed: {}", e.what());
                            }
                        });
                    }
                }
                lock.lock();
            }
        }

        std::mutex _mutex;
        std::condition_variable _cv;
        std::vector<Job> _jobs;
        std::atomic<bool> _running{false};
    };

    // ------------------------------------------------------------------------------------
    // Papyrus static calls with a result callback.
    // ------------------------------------------------------------------------------------
    class ResultCallback : public RE::BSScript::IStackCallbackFunctor
    {
    public:
        explicit ResultCallback(std::function<void(const RE::BSScript::Variable&)> fn) :
            _fn(std::move(fn))
        {}

        void operator()(RE::BSScript::Variable a_result) override
        {
            if (_fn) {
                _fn(a_result);
            }
        }

        bool CanSave() const override { return false; }
        void SetObject(const RE::BSTSmartPointer<RE::BSScript::Object>&) override {}

    private:
        std::function<void(const RE::BSScript::Variable&)> _fn;
    };

    template <class... Args>
    bool CallStatic(const char* scriptName, const char* functionName,
        std::function<void(const RE::BSScript::Variable&)> onResult, Args&&... args)
    {
        auto vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
        if (!vm) {
            return false;
        }
        RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> callback;
        if (onResult) {
            callback.reset(new ResultCallback(std::move(onResult)));
        }
        auto arguments = RE::MakeFunctionArguments(std::forward<Args>(args)...);
        const bool ok = vm->DispatchStaticCall(scriptName, functionName, arguments, callback);
        if (!ok) {
            logger::warn("Papyrus call {}.{} could not be dispatched", scriptName, functionName);
        }
        return ok;
    }

    // ------------------------------------------------------------------------------------
    // Optional mod integration
    // ------------------------------------------------------------------------------------
    struct LimbNode
    {
        std::string node;
        std::string label;
        bool isHead{false};
    };

    struct Integrations
    {
        bool ngdLoaded{false};
        bool dfLoaded{false};
        std::string ngdVersion;
        std::string dfVersion;
        RE::TESObjectACTI* ngdRefActivator{nullptr};
        RE::BGSKeyword* ngdActorKeyword{nullptr};
        RE::BGSKeyword* ngdHeadKeyword{nullptr};
        std::vector<LimbNode> dfNodes;
    };

    Integrations g_mods;

    bool UseNgd() { return g_mods.ngdLoaded && g_settings.useNgd; }
    bool UseDf() { return g_mods.dfLoaded && g_settings.useDf; }

    std::string FileVersion(const char* path)
    {
        DWORD handle = 0;
        const DWORD size = GetFileVersionInfoSizeA(path, &handle);
        if (size == 0) {
            return {};
        }
        std::vector<char> data(size);
        if (!GetFileVersionInfoA(path, 0, size, data.data())) {
            return {};
        }
        VS_FIXEDFILEINFO* info = nullptr;
        UINT len = 0;
        if (!VerQueryValueA(data.data(), "\\", reinterpret_cast<void**>(&info), &len) || !info) {
            return {};
        }
        return std::format("{}.{}.{}", HIWORD(info->dwFileVersionMS), LOWORD(info->dwFileVersionMS), HIWORD(info->dwFileVersionLS));
    }

    std::string HumanizeNode(const std::string& node)
    {
        static const std::map<std::string, std::string> known = {
            { "NPC L Forearm [LLar]", "left forearm" },
            { "NPC R Forearm [RLar]", "right forearm" },
            { "NPC L Calf [LClf]", "left leg" },
            { "NPC R Calf [RClf]", "right leg" },
            { "NPC L UpperArm [LUar]", "left arm" },
            { "NPC R UpperArm [RUar]", "right arm" },
            { "NPC L Thigh [LThg]", "left thigh" },
            { "NPC R Thigh [RThg]", "right thigh" },
            { "NPC L Hand [LHnd]", "left hand" },
            { "NPC R Hand [RHnd]", "right hand" },
            { "NPC L Foot [Lft ]", "left foot" },
            { "NPC R Foot [Rft ]", "right foot" },
            { "TailBone02", "tail" },
        };
        if (auto it = known.find(node); it != known.end()) {
            return it->second;
        }
        std::string label = node;
        if (label.rfind("NPC ", 0) == 0) {
            label = label.substr(4);
        }
        if (auto bracket = label.find(" ["); bracket != std::string::npos) {
            label = label.substr(0, bracket);
        }
        if (label.rfind("L ", 0) == 0) {
            label = "left " + label.substr(2);
        } else if (label.rfind("R ", 0) == 0) {
            label = "right " + label.substr(2);
        }
        label = std::regex_replace(label, std::regex("([a-z])([A-Z0-9])"), "$1 $2");
        return ToLower(Trim(label));
    }

    // Collect the limb nodes used by installed Dismembering Framework packs (humanoid, creature, ...).
    void LoadDfNodes()
    {
        std::set<std::string> nodes = { "NPC L Forearm [LLar]", "NPC R Forearm [RLar]", "NPC L Calf [LClf]",
            "NPC R Calf [RClf]", "NPC Neck [Neck]", "TailBone02" };
        const std::filesystem::path dir = "Data/SKSE/DismemberingFramework";
        std::error_code ec;
        if (std::filesystem::is_directory(dir, ec)) {
            static const std::regex keyBeforeArray("\"([^\"]{2,64})\"\\s*:\\s*\\[");
            static const std::set<std::string> ignored = { "Conditions", "Translation", "Rotation", "Keywords" };
            for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
                const auto name = entry.path().filename().string();
                if (entry.path().extension() != ".json" || name.find("_DATA") == std::string::npos ||
                    name.find("TEMPLATES") != std::string::npos) {
                    continue;
                }
                std::ifstream file(entry.path(), std::ios::binary);
                std::stringstream buffer;
                buffer << file.rdbuf();
                const std::string text = buffer.str();
                for (std::sregex_iterator it(text.begin(), text.end(), keyBeforeArray), end; it != end; ++it) {
                    const std::string key = (*it)[1].str();
                    if (!ignored.contains(key) && nodes.size() < 48) {
                        nodes.insert(key);
                    }
                }
            }
        }
        g_mods.dfNodes.clear();
        for (const auto& node : nodes) {
            const auto lower = ToLower(node);
            const bool head = lower.find("neck") != std::string::npos || lower.find("head") != std::string::npos;
            g_mods.dfNodes.push_back({ node, head ? "head" : HumanizeNode(node), head });
        }
        logger::info("Dismembering Framework: {} limb node(s) to check", g_mods.dfNodes.size());
    }

    // Regular and light (ESL-flagged) plugins live in separate lists; check both.
    bool IsPluginLoaded(RE::TESDataHandler* data, const char* name)
    {
        return data->LookupLoadedModByName(name) != nullptr || data->LookupLoadedLightModByName(name) != nullptr;
    }

    void DetectIntegrations()
    {
        auto data = RE::TESDataHandler::GetSingleton();
        if (!data) {
            return;
        }
        // The Papyrus API comes from the SKSE DLLs, so a loaded DLL also counts.
        const bool ngdPlugin = IsPluginLoaded(data, kNgdPlugin);
        const bool ngdDll = GetModuleHandleA("NextGenDecapitations.dll") != nullptr;
        const bool dfPlugin = IsPluginLoaded(data, kDfPlugin);
        const bool dfDll = GetModuleHandleA("DismemberingFramework.dll") != nullptr;
        logger::info("Detection: {} plugin={} dll={}; {} plugin={} dll={}", kNgdPlugin, ngdPlugin, ngdDll, kDfPlugin, dfPlugin, dfDll);
        g_mods.ngdLoaded = ngdPlugin || ngdDll;
        g_mods.dfLoaded = dfPlugin || dfDll;
        if (g_mods.ngdLoaded) {
            g_mods.ngdActorKeyword = data->LookupForm<RE::BGSKeyword>(0x800, kNgdPlugin);
            g_mods.ngdHeadKeyword = data->LookupForm<RE::BGSKeyword>(0x801, kNgdPlugin);
            g_mods.ngdRefActivator = data->LookupForm<RE::TESObjectACTI>(0x802, kNgdPlugin);
            g_mods.ngdVersion = FileVersion("Data\\SKSE\\Plugins\\NextGenDecapitations.dll");
        }
        if (g_mods.dfLoaded) {
            g_mods.dfVersion = FileVersion("Data\\SKSE\\Plugins\\DismemberingFramework.dll");
            LoadDfNodes();
        }
        logger::info("Next-Gen Decapitations: {} {} (head forms {})", g_mods.ngdLoaded ? "found" : "not found", g_mods.ngdVersion,
            g_mods.ngdActorKeyword && g_mods.ngdHeadKeyword && g_mods.ngdRefActivator ? "ok" : "missing");
        logger::info("Dismembering Framework: {} {}", g_mods.dfLoaded ? "found" : "not found", g_mods.dfVersion);
    }

    std::string ActiveModsText()
    {
        std::vector<std::string> names;
        if (UseNgd()) {
            names.emplace_back("Next-Gen Decapitations");
        }
        if (UseDf()) {
            names.emplace_back("Dismembering Framework");
        }
        if (names.empty()) {
            return {};
        }
        return names.size() == 1 ? names[0] : names[0] + " + " + names[1];
    }

    // ------------------------------------------------------------------------------------
    // CHIM_API: plugin state and settings in, status and log tail out (route POST status).
    // ------------------------------------------------------------------------------------
    std::string JsonEscape(const std::string& in)
    {
        std::string out;
        out.reserve(in.size() + 8);
        for (unsigned char c : in) {
            switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    out += std::format("\\u{:04x}", c);
                } else {
                    out += static_cast<char>(c);
                }
            }
        }
        return out;
    }

    // Cuts UTF-8 text to at most maxBytes without splitting a character.
    std::string CutUtf8(std::string text, size_t maxBytes)
    {
        if (text.size() <= maxBytes) {
            return text;
        }
        size_t end = maxBytes;
        while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80) {
            --end;
        }
        text.resize(end);
        return text;
    }

    // CHIM_API.GetPluginStatus codes: 2 = enabled.
    int PluginState()
    {
        return g_chim ? g_chim->pluginStatus(kPluginId) : 0;
    }

    // Whether CHIM's settings were read since chim-gore last turned enabled; cleared on a load and when it is not enabled.
    std::atomic<bool> g_chimSettingsApplied{false};

    bool ChimReady()
    {
        const bool ready = PluginState() == 2;
        if (!ready) {
            g_chimSettingsApplied = false;
        }
        return ready;
    }

    void ApplyChimSettings();

    // ChimReady for the game event sinks: the first time chim-gore is enabled after a load, CHIM's settings replace
    // the INI defaults before the event is read, instead of with the next 30 s status tick. Game thread.
    bool ChimReadyWithSettings()
    {
        if (!ChimReady()) {
            return false;
        }
        if (!g_chimSettingsApplied) {
            ApplyChimSettings();
        }
        return true;
    }

    std::string PluginStateText(int state)
    {
        switch (state) {
        case 0: return "not enabled";
        case 1: return "waiting for CHIM";
        case 2: return "enabled";
        case 3: return "turned off in CHIM";
        case 4: return "incompatible";
        case 5: return "failed";
        case 6: return "missing a required game file";
        default: return std::format("in state {}", state);
        }
    }

    // pluginSettingBool/Int/Float were added after level 1's first fields: check size first.
    bool HasTypedSettings()
    {
        return g_chim && g_chim->size >= offsetof(ChimApi::ChimApiV1, pluginSettingBool) + sizeof(g_chim->pluginSettingBool);
    }

    std::optional<std::string> SettingText(const char* key)
    {
        char buffer[64]{};
        const auto length = g_chim->pluginSetting(kPluginId, key, buffer, sizeof(buffer));
        if (length == 0 || length >= sizeof(buffer)) {
            return std::nullopt;
        }
        return std::string(buffer);
    }

    bool SettingBool(const char* key, bool def)
    {
        if (HasTypedSettings()) {
            return g_chim->pluginSettingBool(kPluginId, key, def);
        }
        const auto text = SettingText(key);
        return text == "true" ? true : text == "false" ? false : def;
    }

    float SettingFloat(const char* key, float def)
    {
        if (HasTypedSettings()) {
            return g_chim->pluginSettingFloat(kPluginId, key, def);
        }
        try {
            const auto text = SettingText(key);
            return text ? std::stof(*text) : def;
        } catch (...) {
            return def;
        }
    }

    int SettingInt(const char* key, int def)
    {
        if (HasTypedSettings()) {
            return g_chim->pluginSettingInt(kPluginId, key, def);
        }
        try {
            const auto text = SettingText(key);
            return text ? std::stoi(*text) : def;
        } catch (...) {
            return def;
        }
    }

    // Counters reported to the server (atomic: touched from several threads).
    std::atomic<int> g_statKills{0};
    std::atomic<int> g_statGore{0};
    std::atomic<int> g_statLogged{0};
    std::atomic<int> g_statFailures{0};
    std::atomic<int> g_statReactions{0};
    std::mutex g_lastErrorMutex;
    std::string g_lastError;

    void SetLastError(const std::string& error)
    {
        std::lock_guard lock(g_lastErrorMutex);
        g_lastError = error;
        ++g_statFailures;
    }

    // Reads the chim-gore settings CHIM sent; the INI values are the defaults. Game thread.
    void ApplyChimSettings()
    {
        if (!ChimReady()) {
            return;
        }
        g_chimSettingsApplied = true;
        Settings s = g_iniSettings;
        s.enabled = SettingBool("enabled", s.enabled);
        s.debug = SettingBool("debug", s.debug);
        s.useNgd = SettingBool("use_ngd", s.useNgd);
        s.useDf = SettingBool("use_df", s.useDf);
        s.logEachEvent = SettingBool("log_each_event", s.logEachEvent);
        s.reflectAfterCombat = SettingBool("reflect_after_combat", s.reflectAfterCombat);
        s.includePlayerKills = SettingBool("include_player_kills", s.includePlayerKills);
        s.checkDelaySeconds = SettingFloat("check_delay_seconds", s.checkDelaySeconds);
        s.reflectDelayMinSeconds = SettingFloat("reflect_delay_min_seconds", s.reflectDelayMinSeconds);
        s.reflectDelayMaxSeconds = SettingFloat("reflect_delay_max_seconds", s.reflectDelayMaxSeconds);
        s.followerRangeUnits = SettingFloat("follower_range_units", s.followerRangeUnits);
        s.maxSummaryLines = SettingInt("max_summary_lines", s.maxSummaryLines);
        ClampSettings(s);
        const bool debugChanged = s.debug != g_settings.debug;
        g_settings = s;
        if (debugChanged) {
            ApplyLogLevel();
            logger::info("Debug mode {}", s.debug ? "on" : "off");
        }
    }

    // The status route takes at most 64 KiB, so the log tail is cut well below that.
    constexpr size_t kMaxStatusLogBytes = 48 * 1024;

    std::string BuildStatusJson()
    {
        std::vector<std::string> fresh;
        if (g_logTail) {
            std::lock_guard lock(g_logSentMutex);
            for (auto& line : g_logTail->last_formatted()) {
                auto trimmed = Trim(line);
                if (!trimmed.empty() && !g_logSent.contains(trimmed)) {
                    fresh.push_back(trimmed);
                }
            }
        }
        std::string lines;
        for (auto& line : fresh) {
            auto entry = "\"" + JsonEscape(CutUtf8(line, 500)) + "\"";
            if (lines.size() + entry.size() + 1 > kMaxStatusLogBytes) {
                break;  // the rest goes with the next report
            }
            if (!lines.empty()) {
                lines += ",";
            }
            lines += entry;
        }
        std::string lastError;
        {
            std::lock_guard lock(g_lastErrorMutex);
            lastError = g_lastError;
        }
        const auto runtime = REL::Module::get().version().string(".");
        return std::format(
            "{{\"plugin\":\"chim-gore\",\"version\":\"{}\",\"game_version\":\"{}\",\"chim_api_level\":{},"
            "\"ngd_loaded\":{},\"ngd_version\":\"{}\",\"ngd_forms_ok\":{},\"df_loaded\":{},\"df_version\":\"{}\",\"df_nodes\":{},"
            "\"enabled\":{},\"debug\":{},\"kills_seen\":{},\"gore_events\":{},\"logged_to_chim\":{},\"failures\":{},"
            "\"reactions_spoken\":{},\"last_error\":\"{}\",\"log_lines\":[{}]}}",
            kPluginVersion, JsonEscape(runtime), g_chim ? g_chim->level : 0u,
            g_mods.ngdLoaded, JsonEscape(g_mods.ngdVersion),
            g_mods.ngdActorKeyword && g_mods.ngdHeadKeyword && g_mods.ngdRefActivator, g_mods.dfLoaded,
            JsonEscape(g_mods.dfVersion), g_mods.dfNodes.size(), g_settings.enabled, g_settings.debug,
            g_statKills.load(), g_statGore.load(), g_statLogged.load(), g_statFailures.load(), g_statReactions.load(),
            JsonEscape(lastError), lines);
    }

    void MarkLinesSent(const std::string& json)
    {
        if (!g_logTail) {
            return;
        }
        std::lock_guard lock(g_logSentMutex);
        for (auto& line : g_logTail->last_formatted()) {
            auto trimmed = Trim(line);
            if (json.find(JsonEscape(CutUtf8(trimmed, 500))) != std::string::npos) {
                g_logSent.insert(trimmed);
            }
        }
        if (g_logSent.size() > 2000) {
            g_logSent.clear();  // ring buffer is only 300 lines; old entries can be forgotten
            for (auto& line : g_logTail->last_formatted()) {
                g_logSent.insert(Trim(line));
            }
        }
    }

    // Answer of the status route, on the game thread. context is the JSON that was sent.
    void OnStatusAnswer(int httpStatus, int routeStatus, const char*, void* context)
    {
        std::unique_ptr<std::string> json(static_cast<std::string*>(context));
        const bool ok = httpStatus == 200 && routeStatus == 200;
        if (ok) {
            MarkLinesSent(*json);
        }
        if (ok != g_serverReachable.exchange(ok)) {
            if (ok) {
                logger::info("chim-gore server plugin reachable through CHIM");
            } else {
                logger::info("chim-gore server plugin did not answer the status report (HTTP {}, route {})", httpStatus, routeStatus);
            }
        }
    }

    // Sends the status and new log lines to the server half. Game thread.
    void SendStatus()
    {
        if (!ChimReady()) {
            return;
        }
        auto json = std::make_unique<std::string>(BuildStatusJson());
        if (g_chim->callRoute(kPluginId, "POST", "status", "", json->c_str(), OnStatusAnswer, json.get())) {
            json.release();  // OnStatusAnswer owns it now
        }
    }

    // Every 30 s: pick up settings that came with a later sync, then report. Game thread.
    void StatusLoop()
    {
        ApplyChimSettings();
        SendStatus();
        Scheduler::Get().After(30s, []() { StatusLoop(); });
    }

    // Some NPCs return an empty display name; fall back to the reference and base names.
    std::string ActorName(RE::Actor* actor)
    {
        if (!actor) {
            return "someone";
        }
        if (const char* n = actor->GetDisplayFullName(); n && n[0] != '\0') {
            return n;
        }
        if (const char* n = actor->GetName(); n && n[0] != '\0') {
            return n;
        }
        if (auto base = actor->GetActorBase()) {
            if (const char* n = base->GetName(); n && n[0] != '\0') {
                return n;
            }
        }
        return actor->IsPlayerRef() ? "the player" : "someone";
    }

    // ------------------------------------------------------------------------------------
    // Gore events
    // ------------------------------------------------------------------------------------
    struct GoreEvent
    {
        RE::ActorHandle killer;
        std::string killerName;
        bool killerIsPlayer{false};
        std::string victimName;
        RE::FormID victimId{0};
        bool victimUnique{false};
        std::string weaponName;
        bool killMove{false};
        bool powerAttack{false};
        bool killerFromHit{false};
        bool decapitated{false};
        float headDistanceMeters{-1.0f};
        std::vector<std::string> limbs;
        int score{0};
        std::string sentence;
    };

    std::string VictimPhrase(const GoreEvent& e)
    {
        return e.victimUnique ? e.victimName : "the " + e.victimName;
    }

    std::string Possessive(const std::string& name)
    {
        if (!name.empty() && (name.back() == 's' || name.back() == 'S')) {
            return name + "'";
        }
        return name + "'s";
    }

    std::string JoinList(const std::vector<std::string>& items)
    {
        std::string out;
        for (size_t i = 0; i < items.size(); ++i) {
            if (i > 0) {
                out += (i + 1 == items.size()) ? " and " : ", ";
            }
            out += items[i];
        }
        return out;
    }

    void BuildSentence(GoreEvent& e)
    {
        const std::string victim = VictimPhrase(e);
        std::string how;
        if (!e.weaponName.empty()) {
            how += " with " + e.weaponName;
        }
        if (e.killMove) {
            how += " in a finishing move";
        } else if (e.powerAttack) {
            how += " in a power attack";
        }

        std::vector<std::string> parts;
        if (e.decapitated) {
            std::string s = std::format("{} cut off {} head{}", e.killerName, Possessive(victim), how);
            if (e.headDistanceMeters >= 1.0f) {
                s += std::format("; the severed head landed about {} meters away", static_cast<int>(std::lround(e.headDistanceMeters)));
            } else if (e.headDistanceMeters >= 0.0f) {
                s += "; the severed head dropped right beside the body";
            }
            parts.push_back(s);
        }
        if (!e.limbs.empty()) {
            if (e.decapitated) {
                parts.push_back(std::format("the body also lost its {}", JoinList(e.limbs)));
            } else {
                parts.push_back(std::format("{} severed {} {}{}", e.killerName, Possessive(victim), JoinList(e.limbs), how));
            }
        }
        e.sentence.clear();
        for (size_t i = 0; i < parts.size(); ++i) {
            e.sentence += (i == 0 ? "" : ", and ") + parts[i];
        }
        if (!e.sentence.empty()) {
            e.sentence += ".";
        }
    }

    void ScoreEvent(GoreEvent& e)
    {
        int score = 0;
        if (e.decapitated) {
            score += 6;
            if (e.headDistanceMeters > 0.0f) {
                score += static_cast<int>(std::min(e.headDistanceMeters, 10.0f) / 2.0f);
            }
        }
        score += 2 * static_cast<int>(e.limbs.size());
        if (e.killMove) {
            score += 1;
        }
        e.score = score;
    }

    // Collected during one fight, consumed after combat.
    struct FightState
    {
        std::vector<GoreEvent> events;
        bool watching{false};
        bool quietScheduled{false};
        std::uint64_t generation{0};
    };

    std::mutex g_fightMutex;
    FightState g_fight;
    std::atomic<std::uint64_t> g_sessionGeneration{0};

    std::mutex g_seenMutex;
    std::unordered_map<RE::FormID, std::chrono::steady_clock::time_point> g_seenVictims;

    std::mt19937& Rng()
    {
        static std::mt19937 rng{ std::random_device{}() };
        return rng;
    }

    // ------------------------------------------------------------------------------------
    // Sending to CHIM
    // ------------------------------------------------------------------------------------
    void LogToChim(const GoreEvent& event)
    {
        if (!g_settings.logEachEvent) {
            Notify("request successful (event memory disabled)");
            return;
        }
        // A plugin.chim-gore.gore context event: shown to nearby NPCs; the server half adds it to CHIM's kill line.
        auto killer = event.killer.get();
        if (!g_chim || !killer) {
            SetLastError(g_chim ? "the killer is no longer loaded" : "CHIM not loaded");
            Notify(g_chim ? "request failed (the killer is no longer loaded)" : "request failed (CHIM not loaded)");
            return;
        }
        RE::Actor* actors[] = { killer.get() };
        const char* roles[] = { "killer" };
        // victim_rid is written like CHIM's own rids (8 hex digits), so the server finds this victim's kill line.
        const auto payload = std::format(R"({{"text":"{}","victim":"{}","victim_rid":"{:08X}","killer":"{}","src":"{}"}})",
            JsonEscape(event.sentence), JsonEscape(event.victimName), event.victimId, JsonEscape(event.killerName),
            event.killerFromHit ? "hit" : "death");
        if (g_chim->sendContextEvent(kGoreEvent, actors, roles, 1, payload.c_str())) {
            ++g_statLogged;
            logger::info("Sent the event for {} to CHIM", event.victimName);
            Notify("request successful");
        } else {
            SetLastError("CHIM did not accept the event (CHIM_API sendContextEvent)");
            logger::warn("CHIM did not accept the event for {}; chim.log says why", event.victimName);
            Notify("request failed (CHIM did not accept the event)");
        }
    }

    float DistanceToPlayer(RE::Actor* actor)
    {
        auto player = RE::PlayerCharacter::GetSingleton();
        if (!player || !actor) {
            return 1e9f;
        }
        return player->GetPosition().GetDistance(actor->GetPosition());
    }

    // Summoned or raised creatures (atronachs, spectral helpers, thralls) are never tracked.
    bool IsSummon(RE::Actor* actor)
    {
        if (!actor || actor->IsPlayerRef()) {
            return false;
        }
        if (actor->GetCommandingActor().get()) {
            return true;
        }
        auto base = actor->GetActorBase();
        return base && base->actorData.actorBaseFlags.all(RE::ACTOR_BASE_DATA::Flag::kSummonable);
    }

    bool IsUsableFollower(RE::Actor* actor)
    {
        return actor && !actor->IsPlayerRef() && actor->IsPlayerTeammate() && !IsSummon(actor) && !actor->IsDead() &&
               !actor->IsDisabled() && actor->Is3DLoaded() &&
               DistanceToPlayer(actor) <= g_settings.followerRangeUnits;
    }

    std::vector<RE::ActorHandle> PickCandidates(const std::vector<GoreEvent>& events)
    {
        std::vector<RE::ActorHandle> picked;
        std::unordered_set<RE::FormID> used;

        // 1) Followers who did the cutting, best moment first.
        std::vector<const GoreEvent*> sorted;
        for (auto& e : events) {
            sorted.push_back(&e);
        }
        std::sort(sorted.begin(), sorted.end(), [](auto a, auto b) { return a->score > b->score; });
        for (auto* e : sorted) {
            auto killer = e->killer.get();
            if (killer && IsUsableFollower(killer.get()) && used.insert(killer->GetFormID()).second) {
                picked.push_back(killer->GetHandle());
            }
        }

        // 2) Any other nearby follower, nearest first.
        std::vector<std::pair<float, RE::Actor*>> others;
        if (auto lists = RE::ProcessLists::GetSingleton()) {
            for (auto& handle : lists->highActorHandles) {
                auto actor = handle.get();
                if (actor && IsUsableFollower(actor.get()) && !used.contains(actor->GetFormID())) {
                    others.emplace_back(DistanceToPlayer(actor.get()), actor.get());
                }
            }
        }
        std::sort(others.begin(), others.end(), [](auto& a, auto& b) { return a.first < b.first; });
        for (auto& [distance, actor] : others) {
            if (used.insert(actor->GetFormID()).second) {
                picked.push_back(actor->GetHandle());
            }
        }

        if (picked.size() > 3) {
            picked.resize(3);
        }
        return picked;
    }

    // The details of the reaction turn: the server half applies its chance/cooldown policy to
    // "score" and writes the configured instruction around "details". At most 2 KiB.
    std::string BuildReflectDetails(std::vector<GoreEvent> events)
    {
        std::sort(events.begin(), events.end(), [](auto& a, auto& b) { return a.score > b.score; });
        int heads = 0;
        int limbs = 0;
        int best = 0;
        for (auto& e : events) {
            heads += e.decapitated ? 1 : 0;
            limbs += static_cast<int>(e.limbs.size());
            best = std::max(best, e.score);
        }
        std::string lines;
        const int count = std::min<int>(g_settings.maxSummaryLines, static_cast<int>(events.size()));
        for (int i = 0; i < count; ++i) {
            if (!lines.empty()) {
                lines += " ";
            }
            lines += events[i].sentence;
        }
        return std::format(R"({{"score":{},"heads":{},"limbs":{},"events":{},"details":"{}"}})", best, heads, limbs,
            static_cast<int>(events.size()), JsonEscape(CutUtf8(lines, 1400)));
    }

    // One reaction request: the followers to ask, in order, and the turn details.
    struct ReflectRequest
    {
        std::vector<RE::ActorHandle> candidates;
        size_t index{0};
        std::string details;
        std::uint64_t generation{0};
        int floorRetries{0};
    };

    // CHIM skips a requested turn with these when the floor is taken for everyone (another line, push-to-talk, CHIM's
    // own comment, a scene). The same follower is asked again a little later instead of every follower in a row.
    constexpr std::array kFloorBusyReasons{ "busy", "push_to_talk", "comment_owned", "director_scene", "not_game_thread" };
    constexpr int kMaxFloorRetries = 4;
    constexpr auto kFloorRetryDelay = 5s;

    // Skip reasons of the server half's policy (ChimGoreState::decide): no other follower is asked then.
    std::optional<std::string> PolicySkipText(const std::string& reason)
    {
        static const std::map<std::string, std::string> texts = {
            { "disabled", "reactions are turned off" },
            { "score_below_minimum", "not gory enough" },
            { "chim_already_commented", "CHIM already commented on this fight" },
            { "cooldown", "cooldown" },
            { "chance", "chance roll" },
        };
        if (auto it = texts.find(reason); it != texts.end()) {
            return it->second;
        }
        return std::nullopt;
    }

    void TryReflect(std::unique_ptr<ReflectRequest> request);

    // How the requested turn ended, on the game thread: 1 spoken, 0 skipped, -1 failed.
    void OnTurnResult(int result, const char* reason, void* context)
    {
        std::unique_ptr<ReflectRequest> request(static_cast<ReflectRequest*>(context));
        const std::string why = reason ? reason : "";
        auto actor = request->candidates[request->index].get();
        const std::string name = actor ? ActorName(actor.get()) : "the follower";
        if (result == 1) {
            ++g_statReactions;
            logger::info("{} reacted to the fight", name);
            Notify(std::format("reaction request successful ({})", name));
            return;
        }
        if (result == 0) {
            if (const auto text = PolicySkipText(why)) {
                logger::info("Server skipped the reaction: {}", *text);
                Notify(std::format("reaction skipped ({})", *text));
                return;
            }
        } else {
            logger::info("The reaction of {} failed ({})", name, why);
            Notify(std::format("reaction request failed ({})", why));
            return;
        }
        if (request->generation != g_sessionGeneration.load()) {
            return;
        }
        if (std::ranges::find(kFloorBusyReasons, std::string_view(why)) != kFloorBusyReasons.end() && request->floorRetries < kMaxFloorRetries) {
            ++request->floorRetries;
            logger::info("CHIM is busy ({}), asking {} again in {} s", why, name, kFloorRetryDelay.count());
            Scheduler::Get().After(kFloorRetryDelay, [raw = request.release()]() {
                std::unique_ptr<ReflectRequest> retry(raw);
                if (retry->generation == g_sessionGeneration.load()) {
                    TryReflect(std::move(retry));
                }
            });
            return;
        }
        logger::info("CHIM skipped the reaction for {} ({}), trying next", name, why);
        ++request->index;
        TryReflect(std::move(request));
    }

    void TryReflect(std::unique_ptr<ReflectRequest> request)
    {
        for (; request->index < request->candidates.size(); ++request->index) {
            auto actor = request->candidates[request->index].get();
            if (!actor || !IsUsableFollower(actor.get())) {
                continue;
            }
            const std::string name = ActorName(actor.get());
            logger::info("Asking {} to react to the fight", name);
            Notify(std::format("reaction request sent ({})", name));
            if (g_chim && g_chim->requestTurn(actor.get(), kGoreEvent, request->details.c_str(), false, OnTurnResult, request.get())) {
                request.release();  // OnTurnResult owns it now
                return;
            }
            logger::info("CHIM refused the reaction request for {}; chim.log says why", name);
        }
        logger::info("No follower accepted the reaction request");
        Notify("reaction request failed (no eligible follower)");
    }

    void FinishFight(std::uint64_t generation)
    {
        std::vector<GoreEvent> events;
        {
            std::lock_guard lock(g_fightMutex);
            if (generation != g_fight.generation || g_fight.events.empty()) {
                return;
            }
            events = std::move(g_fight.events);
            g_fight.events.clear();
            g_fight.watching = false;
            g_fight.quietScheduled = false;
            ++g_fight.generation;
        }
        if (!g_settings.enabled || !g_settings.reflectAfterCombat) {
            return;
        }
        if (!ChimReady()) {
            logger::info("Fight ended, but the CHIM plugin {} is {}", kPluginId, PluginStateText(PluginState()));
            Notify("reaction request failed (CHIM plugin not enabled)");
            return;
        }
        auto request = std::make_unique<ReflectRequest>();
        request->candidates = PickCandidates(events);
        if (request->candidates.empty()) {
            logger::info("Fight ended with {} gore event(s) but no follower is nearby", events.size());
            Notify("fight over, no follower nearby to react");
            return;
        }
        request->details = BuildReflectDetails(std::move(events));
        request->generation = g_sessionGeneration.load();
        // The server half decides (chance, cooldown, ...) when CHIM asks it for the turn, so debug
        // mode shows the real outcome in OnTurnResult.
        TryReflect(std::move(request));
    }

    void WatchCombat(std::uint64_t generation);

    void ScheduleWatch(std::uint64_t generation, std::chrono::milliseconds delay)
    {
        Scheduler::Get().After(delay, [generation]() { WatchCombat(generation); });
    }

    // Poll the player's combat state once per second while a fight has gore events.
    void WatchCombat(std::uint64_t generation)
    {
        if (generation != g_sessionGeneration.load()) {
            return;
        }
        auto player = RE::PlayerCharacter::GetSingleton();
        if (!player) {
            return;
        }
        std::uint64_t fightGeneration = 0;
        bool scheduleQuiet = false;
        {
            std::lock_guard lock(g_fightMutex);
            if (g_fight.events.empty()) {
                g_fight.watching = false;
                return;
            }
            if (player->IsInCombat()) {
                if (g_fight.quietScheduled) {
                    ++g_fight.generation;  // combat resumed: the pending timer becomes stale
                    g_fight.quietScheduled = false;
                }
            } else if (!g_fight.quietScheduled) {
                g_fight.quietScheduled = true;
                fightGeneration = g_fight.generation;
                scheduleQuiet = true;
            }
        }
        if (scheduleQuiet) {
            std::uniform_real_distribution<float> dist(g_settings.reflectDelayMinSeconds, g_settings.reflectDelayMaxSeconds);
            const auto delay = std::chrono::milliseconds(static_cast<int>(dist(Rng()) * 1000.0f));
            logger::info("Combat ended; reaction in {} ms unless combat resumes", delay.count());
            Scheduler::Get().After(delay, [generation, fightGeneration]() {
                if (generation != g_sessionGeneration.load()) {
                    return;
                }
                auto player = RE::PlayerCharacter::GetSingleton();
                if (player && player->IsInCombat()) {
                    return;  // the watcher resets and reschedules
                }
                FinishFight(fightGeneration);
            });
        }
        ScheduleWatch(generation, 1000ms);
    }

    void AddEventToFight(GoreEvent event)
    {
        bool startWatch = false;
        {
            std::lock_guard lock(g_fightMutex);
            g_fight.events.push_back(std::move(event));
            if (g_fight.events.size() > 30) {
                g_fight.events.erase(g_fight.events.begin());
            }
            if (!g_fight.watching) {
                g_fight.watching = true;
                startWatch = true;
            }
        }
        if (startWatch) {
            ScheduleWatch(g_sessionGeneration.load(), 1000ms);
        }
    }

    // ------------------------------------------------------------------------------------
    // Inspecting a fresh corpse
    // ------------------------------------------------------------------------------------
    float FindHeadDistanceMeters(RE::Actor* victim)
    {
        if (!g_mods.ngdRefActivator || !g_mods.ngdActorKeyword || !g_mods.ngdHeadKeyword) {
            return -1.0f;
        }
        auto tes = RE::TES::GetSingleton();
        if (!tes) {
            return -1.0f;
        }
        float meters = -1.0f;
        tes->ForEachReferenceInRange(victim, g_settings.headSearchRadiusUnits, [&](RE::TESObjectREFR& candidate) {
            RE::TESObjectREFR* ref = &candidate;
            if (ref->GetBaseObject() != g_mods.ngdRefActivator) {
                return RE::BSContainer::ForEachResult::kContinue;
            }
            if (ref->GetLinkedRef(g_mods.ngdActorKeyword) != victim) {
                return RE::BSContainer::ForEachResult::kContinue;
            }
            if (auto head = ref->GetLinkedRef(g_mods.ngdHeadKeyword)) {
                meters = head->GetPosition().GetDistance(victim->GetPosition()) / kUnitsPerMeter;
            }
            return RE::BSContainer::ForEachResult::kStop;
        });
        return meters;
    }

    struct PendingInspection
    {
        std::mutex mutex;
        GoreEvent event;
        int outstanding{0};
        bool finalized{false};
        bool papyrusDecapitated{false};
        std::vector<std::string> failures;
        std::uint64_t generation{0};
        RE::ActorHandle victim;
    };

    void PublishEvent(GoreEvent event)
    {
        ScoreEvent(event);
        BuildSentence(event);
        ++g_statGore;
        logger::info("Gore event (score {}): {}", event.score, event.sentence);
        LogToChim(event);
        AddEventToFight(std::move(event));
    }

    // The head may still be rolling: sample its distance a few times and keep the largest.
    void SampleHead(RE::ActorHandle victimHandle, GoreEvent event, int samplesLeft, std::uint64_t generation)
    {
        if (generation != g_sessionGeneration.load()) {
            return;
        }
        if (auto victim = victimHandle.get()) {
            event.headDistanceMeters = std::max(event.headDistanceMeters, FindHeadDistanceMeters(victim.get()));
        }
        if (samplesLeft > 0) {
            Scheduler::Get().After(1200ms, [victimHandle, event, samplesLeft, generation]() {
                SampleHead(victimHandle, event, samplesLeft - 1, generation);
            });
            return;
        }
        if (event.headDistanceMeters >= 0.0f) {
            event.decapitated = true;
        }
        if (!event.decapitated && event.limbs.empty()) {
            logger::debug("{} died without dismemberment", event.victimName);
            Notify("nothing severed");
            return;
        }
        PublishEvent(std::move(event));
    }

    void FinalizeInspection(const std::shared_ptr<PendingInspection>& pending, bool timedOut)
    {
        GoreEvent event;
        std::vector<std::string> failures;
        {
            std::lock_guard lock(pending->mutex);
            if (pending->finalized) {
                return;
            }
            pending->finalized = true;
            event = pending->event;
            event.decapitated = event.decapitated || pending->papyrusDecapitated;
            failures = pending->failures;
        }
        if (pending->generation != g_sessionGeneration.load()) {
            return;
        }
        if (timedOut) {
            failures.emplace_back("no answer from Papyrus");
        }
        if (!failures.empty()) {
            const auto reason = JoinList(failures);
            SetLastError(reason);
            logger::warn("Request for {} partly failed: {}", event.victimName, reason);
            Notify(std::format("request failed ({})", reason));
        }

        const bool headPossible = UseNgd() && (event.decapitated || g_mods.ngdRefActivator);
        if (headPossible) {
            SampleHead(pending->victim, std::move(event), 2, pending->generation);
            return;
        }
        if (!event.decapitated && event.limbs.empty()) {
            logger::debug("{} died without dismemberment", event.victimName);
            Notify("nothing severed");
            return;
        }
        PublishEvent(std::move(event));
    }

    void CompleteOne(const std::shared_ptr<PendingInspection>& pending)
    {
        bool done = false;
        {
            std::lock_guard lock(pending->mutex);
            done = --pending->outstanding == 0;
        }
        if (done) {
            if (auto tasks = SKSE::GetTaskInterface()) {
                tasks->AddTask([pending]() { FinalizeInspection(pending, false); });
            }
        }
    }

    void InspectVictim(RE::ActorHandle victimHandle, GoreEvent base, std::uint64_t generation)
    {
        if (generation != g_sessionGeneration.load()) {
            return;
        }
        auto victim = victimHandle.get();
        if (!victim) {
            return;
        }
        auto pending = std::make_shared<PendingInspection>();
        pending->event = std::move(base);
        pending->generation = generation;
        pending->victim = victimHandle;
        pending->outstanding = 1;  // dispatch slot, released at the end

        auto add = [&](const std::string& what, auto&& dispatch) {
            {
                std::lock_guard lock(pending->mutex);
                ++pending->outstanding;
            }
            if (!dispatch()) {
                {
                    std::lock_guard lock(pending->mutex);
                    pending->failures.push_back(what + " not reachable");
                }
                CompleteOne(pending);
            }
        };

        std::vector<std::string> asked;
        if (UseNgd()) {
            asked.emplace_back("Next-Gen Decapitations");
            RE::Actor* target = victim.get();
            add("Next-Gen Decapitations", [&]() {
                return CallStatic("NGDecapitations", "IsDecapitated",
                    [pending](const RE::BSScript::Variable& r) {
                        if (r.IsBool() && r.GetBool()) {
                            std::lock_guard lock(pending->mutex);
                            pending->papyrusDecapitated = true;
                        }
                        CompleteOne(pending);
                    },
                    std::move(target));
            });
        }
        if (UseDf()) {
            asked.emplace_back("Dismembering Framework");
            for (const auto& limb : g_mods.dfNodes) {
                RE::Actor* target = victim.get();
                const LimbNode node = limb;
                add("Dismembering Framework", [&]() {
                    return CallStatic("DismemberingFramework", "IsDismemberedNode",
                        [pending, node](const RE::BSScript::Variable& r) {
                            if (r.IsBool() && r.GetBool()) {
                                std::lock_guard lock(pending->mutex);
                                if (node.isHead) {
                                    pending->event.decapitated = true;
                                } else if (std::find(pending->event.limbs.begin(), pending->event.limbs.end(), node.label) == pending->event.limbs.end()) {
                                    pending->event.limbs.push_back(node.label);
                                }
                            }
                            CompleteOne(pending);
                        },
                        std::move(target), std::string(node.node));
                });
            }
        }
        logger::debug("Checking {} with {}", pending->event.victimName, JoinList(asked));
        Notify(std::format("request sent ({})", JoinList(asked)));

        // Watchdog: if Papyrus never answers, report it instead of waiting forever.
        Scheduler::Get().After(5000ms, [pending]() { FinalizeInspection(pending, true); });
        CompleteOne(pending);  // release the dispatch slot
    }

    bool AlreadySeen(RE::FormID id)
    {
        std::lock_guard lock(g_seenMutex);
        const auto now = std::chrono::steady_clock::now();
        for (auto it = g_seenVictims.begin(); it != g_seenVictims.end();) {
            it = (now - it->second > 5min) ? g_seenVictims.erase(it) : std::next(it);
        }
        return !g_seenVictims.emplace(id, now).second;
    }

    // The death event often names the player as the killer even when a follower struck the blow.
    // Like CHIM, we trust the last hit instead.
    struct LastHit
    {
        RE::ActorHandle aggressor;
        RE::FormID weapon{0};
        bool powerAttack{false};
        std::chrono::steady_clock::time_point when;
    };

    std::mutex g_hitMutex;
    std::unordered_map<RE::FormID, LastHit> g_lastHits;

    class HitSink : public RE::BSTEventSink<RE::TESHitEvent>
    {
    public:
        static HitSink* Get()
        {
            static HitSink instance;
            return &instance;
        }

        RE::BSEventNotifyControl ProcessEvent(const RE::TESHitEvent* a_event, RE::BSTEventSource<RE::TESHitEvent>*) override
        {
            if (!a_event || !g_settings.enabled || !a_event->target || !a_event->cause) {
                return RE::BSEventNotifyControl::kContinue;
            }
            auto aggressor = a_event->cause->As<RE::Actor>();
            auto target = a_event->target->As<RE::Actor>();
            if (!aggressor || !target || aggressor == target) {
                return RE::BSEventNotifyControl::kContinue;
            }
            auto weapon = RE::TESForm::LookupByID<RE::TESObjectWEAP>(a_event->source);
            if (!weapon) {
                return RE::BSEventNotifyControl::kContinue;  // spells, effects: not a cutting blow
            }
            std::lock_guard lock(g_hitMutex);
            if (g_lastHits.size() > 512) {
                g_lastHits.clear();
            }
            g_lastHits[target->GetFormID()] = { aggressor->GetHandle(), weapon->GetFormID(),
                a_event->flags.any(RE::TESHitEvent::Flag::kPowerAttack), std::chrono::steady_clock::now() };
            return RE::BSEventNotifyControl::kContinue;
        }
    };

    std::optional<LastHit> RecentHit(RE::FormID target)
    {
        std::lock_guard lock(g_hitMutex);
        auto it = g_lastHits.find(target);
        if (it == g_lastHits.end() || std::chrono::steady_clock::now() - it->second.when > 4s) {
            return std::nullopt;
        }
        return it->second;
    }

    class DeathSink : public RE::BSTEventSink<RE::TESDeathEvent>
    {
    public:
        static DeathSink* Get()
        {
            static DeathSink instance;
            return &instance;
        }

        RE::BSEventNotifyControl ProcessEvent(const RE::TESDeathEvent* a_event, RE::BSTEventSource<RE::TESDeathEvent>*) override
        {
            if (!a_event || !ChimReadyWithSettings() || !g_settings.enabled || (!UseNgd() && !UseDf())) {
                return RE::BSEventNotifyControl::kContinue;
            }
            auto victim = a_event->actorDying ? a_event->actorDying->As<RE::Actor>() : nullptr;
            auto killer = a_event->actorKiller ? a_event->actorKiller->As<RE::Actor>() : nullptr;
            if (!victim || victim->IsPlayerRef()) {
                return RE::BSEventNotifyControl::kContinue;
            }
            RE::TESObjectWEAP* hitWeapon = nullptr;
            bool powerAttack = false;
            bool killerFromHit = false;
            if (IsSummon(victim)) {
                return RE::BSEventNotifyControl::kContinue;
            }
            RE::NiPointer<RE::Actor> strikerHold;
            if (auto hit = RecentHit(victim->GetFormID())) {
                strikerHold = hit->aggressor.get();
                RE::Actor* striker = strikerHold.get();
                if (striker && IsSummon(striker)) {
                    // Finished off by a summon: not tracked at all.
                    return RE::BSEventNotifyControl::kContinue;
                }
                if (striker && !striker->IsPlayerRef() && !striker->IsPlayerTeammate()) {
                    striker = nullptr;  // someone outside the party: keep the death event's killer
                }
                if (striker) {
                    if (striker != killer) {
                        logger::debug("Death event names {}, last hit was by {}", killer ? ActorName(killer) : "nobody", ActorName(striker));
                    }
                    killer = striker;
                    killerFromHit = true;
                    hitWeapon = RE::TESForm::LookupByID<RE::TESObjectWEAP>(hit->weapon);
                    powerAttack = hit->powerAttack;
                }
            }
            if (!killer || victim == killer || IsSummon(killer)) {
                return RE::BSEventNotifyControl::kContinue;
            }
            const bool killerIsPlayer = killer->IsPlayerRef();
            if (killerIsPlayer ? !g_settings.includePlayerKills : !killer->IsPlayerTeammate()) {
                return RE::BSEventNotifyControl::kContinue;
            }
            if (AlreadySeen(victim->GetFormID())) {
                return RE::BSEventNotifyControl::kContinue;
            }
            ++g_statKills;

            GoreEvent base;
            base.killer = killer->GetHandle();
            base.killerName = ActorName(killer);
            base.killerIsPlayer = killerIsPlayer;
            base.victimName = ActorName(victim);
            base.victimId = victim->GetFormID();
            if (auto npc = victim->GetActorBase()) {
                base.victimUnique = npc->IsUnique();
            }
            RE::TESObjectWEAP* w = hitWeapon;
            if (!w) {
                if (auto weapon = killer->GetEquippedObject(false)) {
                    w = weapon->As<RE::TESObjectWEAP>();
                }
            }
            if (w) {
                const char* name = w->GetName();
                if (name && name[0] != '\0' && !w->IsHandToHandMelee()) {
                    base.weaponName = name;
                }
            }
            base.powerAttack = powerAttack;
            base.killerFromHit = killerFromHit;
            base.killMove = victim->IsInKillMove() || killer->IsInKillMove();
            logger::debug("{} killed {}", base.killerName, base.victimName);

            const auto generation = g_sessionGeneration.load();
            auto victimHandle = victim->GetHandle();
            const auto delay = std::chrono::milliseconds(static_cast<int>(g_settings.checkDelaySeconds * 1000.0f));
            Scheduler::Get().After(delay, [victimHandle, base, generation]() {
                InspectVictim(victimHandle, base, generation);
            });
            return RE::BSEventNotifyControl::kContinue;
        }
    };

    void ResetSession()
    {
        ++g_sessionGeneration;
        g_chimSettingsApplied = false;
        {
            std::lock_guard lock(g_fightMutex);
            g_fight = FightState{};
        }
        {
            std::lock_guard lock(g_seenMutex);
            g_seenVictims.clear();
        }
        {
            std::lock_guard lock(g_hitMutex);
            g_lastHits.clear();
        }
    }

    void AnnounceActivation()
    {
        if (!g_chim) {
            Notify("activated, but CHIM is not loaded", true);
            logger::warn("CHIM (chim.dll) did not send its API; nothing is tracked");
            return;
        }
        ApplyChimSettings();
        const int state = PluginState();
        if (state != 1 && state != 2) {
            Notify(std::format("activated, but the CHIM plugin {} is {}", kPluginId, PluginStateText(state)), true);
            logger::info("CHIM plugin {} is {}", kPluginId, PluginStateText(state));
            return;
        }
        if (!g_settings.enabled) {
            Notify("disabled", true);
            return;
        }
        const auto mods = ActiveModsText();
        if (mods.empty()) {
            Notify("activated, but no supported gore mod is active", true);
        } else {
            Notify(std::format("activated ({})", mods), true);
        }
        logger::info("Activated for this session: {} (CHIM plugin {})", mods.empty() ? "no gore mod" : mods, PluginStateText(state));
        SendStatus();
    }

    // Pushes from CHIM for chim-gore, on the game thread: a settings save in CHIM.
    void OnChimPush(ChimApi::PushKind kind, const char* name, const char*, void*)
    {
        if (kind == ChimApi::PushKind::MOD_EVENT && name && std::string_view(name) == "SettingsChanged") {
            ApplyChimSettings();
            logger::info("Settings changed in CHIM");
        }
    }

    // Takes the CHIM_API table chim.dll sends at kPostPostLoad.
    void OnChimMessage(SKSE::MessagingInterface::Message* message)
    {
        if (!message || message->type != ChimApi::MESSAGE_INTERFACE || !message->data ||
            message->dataLen < offsetof(ChimApi::ChimApiV1, pluginSettingInt)) {
            return;
        }
        g_chim = static_cast<const ChimApi::ChimApiV1*>(message->data);
        if (!g_chim->addPushListener(kPluginId, OnChimPush, nullptr)) {
            logger::warn("CHIM refused the push listener; settings changes apply within 30 s");
        }
        logger::info("CHIM_API level {} found", g_chim->level);
    }

    void OnMessage(SKSE::MessagingInterface::Message* message)
    {
        switch (message->type) {
        case SKSE::MessagingInterface::kPostLoad:
            if (auto messaging = SKSE::GetMessagingInterface()) {
                messaging->RegisterListener(ChimApi::SENDER_CHIM, OnChimMessage);
            }
            break;
        case SKSE::MessagingInterface::kDataLoaded:
            DetectIntegrations();
            if (auto holder = RE::ScriptEventSourceHolder::GetSingleton()) {
                holder->AddEventSink<RE::TESDeathEvent>(DeathSink::Get());
                holder->AddEventSink<RE::TESHitEvent>(HitSink::Get());
            }
            Scheduler::Get().Start();
            Scheduler::Get().After(30s, []() { StatusLoop(); });
            logger::info("Ready{}", g_chim ? "" : " (CHIM not found)");
            break;
        case SKSE::MessagingInterface::kPreLoadGame:
            ResetSession();
            break;
        case SKSE::MessagingInterface::kNewGame:
            ResetSession();
            Scheduler::Get().After(3000ms, []() { AnnounceActivation(); });
            break;
        case SKSE::MessagingInterface::kPostLoadGame:
            Scheduler::Get().After(3000ms, []() { AnnounceActivation(); });
            break;
        default:
            break;
        }
    }
}

SKSEPluginLoad(const SKSE::LoadInterface* skse)
{
    SKSE::Init(skse);
    SetupLog();
    LoadIniSettings();
    ApplyLogLevel();
    logger::info("CHIM Gore {} loading (enabled={}, debug={})", kPluginVersion, g_settings.enabled, g_settings.debug);
    if (auto messaging = SKSE::GetMessagingInterface()) {
        messaging->RegisterListener(OnMessage);
    }
    return true;
}
