#include <cctype>
#include <cstring>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <vector>
#include <unordered_set>

#include "SKSEMenuFramework.h"
#include "dmzwriter.h"

// windows.h turns GetObject into GetObjectW, which breaks Papyrus variable access further down.
#ifdef GetObject
#undef GetObject
#endif

namespace {
    // N. Key codes are DirectInput scan codes (N = 49).
    constexpr int kSampleMs = 33;               // about 30 position samples per second
    constexpr float kRange = 3000.0f;           // record positions within this distance of the player
    constexpr float kBoneRange = 1500.0f;       // record bones within this distance of the player
    constexpr std::size_t kMaxBoneActors = 8;   // player plus the 7 closest actors
    constexpr std::size_t kMaxNodes = 3000;     // safety limit when walking a skeleton
    constexpr std::uint64_t kBoneEvery = 3;     // bones every 3rd sample, about 10 per second (measurement step)
    constexpr int kMaxSeconds = 300;            // a recording stops by itself after this long
    constexpr int kNoticeSeconds = 10;          // on-screen "recording" message interval

    std::atomic<bool> g_recording{ false };
    std::thread g_thread;
    std::mutex g_mutex;
    dmz::Writer g_out;                   // build 19: recordings are written straight into compact .dmz files
    std::chrono::steady_clock::time_point g_start;
    std::chrono::steady_clock::time_point g_lastFlush;
    std::chrono::steady_clock::time_point g_lastNotice;
    std::uint64_t g_samples = 0;
    // Build 11: pause, hitch and snap tracking.
    struct LastPose { float x, y, z, az, sc; };
    std::unordered_map<std::uint32_t, LastPose> g_lastPose;
    // Build 17: corpses that stopped moving stop writing bones.
    struct DeadBoneState { bool valid = false; float x = 0, y = 0, z = 0; float q[4] = { 0, 0, 0, 1 }; std::int64_t lastMs = 0; };
    std::unordered_map<std::uint32_t, DeadBoneState> g_deadBones;
    std::unordered_set<std::string> g_metaThreads;
    std::int64_t g_prevMs = -1;
    bool g_wasPaused = false;
    std::int64_t g_worstGap = 0;
    std::int64_t g_worstGapAt = 0;
    constexpr std::int64_t kHitchMs = 100;
    constexpr float kSnapDist = 20.0f;
    constexpr float kSnapRot = 0.35f;
    std::filesystem::path g_path;
    std::mutex g_sceneMutex;
    std::unordered_map<std::string, std::vector<std::uint32_t>> g_sceneByThread;
    bool IsSceneActor(std::uint32_t id) {
        std::lock_guard l(g_sceneMutex);
        for (auto& kv : g_sceneByThread) for (auto a : kv.second) if (a == id) return true;
        return false;
    }
    std::unordered_map<std::uint32_t, std::vector<std::string>> g_skeletons;
    std::unordered_map<std::uint32_t, bool> g_boneCountLogged;
    std::unordered_map<std::uint32_t, bool> g_faceLogged;

    // Naming (console commands)
    std::string g_prefix;                // NameDefault: added to the start of every recording name
    std::string g_nextName;              // NameNextRec: used once, by the next recording
    std::string g_curPrefix;             // prefix used by the recording in progress
    std::string g_curStamp;              // timestamp of the recording in progress
    std::string g_baseStamp;             // timestamp of the first part of a long recording
    int g_segment = 1;                   // part number of a long recording
    std::chrono::steady_clock::time_point g_firstStart;  // start of the first part
    std::string g_pendingName;           // NamePrevRec while still recording: applied at stop
    std::filesystem::path g_lastDir;     // folder of the last finished recording (build 19: one folder per recording)
    std::string g_lastBaseStamp;
    std::string g_lastPrefix;
    std::string g_lastName;
    std::filesystem::path g_sessionDir;  // folder of the recording in progress (all of its parts go in here)
    std::string g_sessionPrefix;         // prefix and name are fixed when the first part starts
    std::string g_sessionName;
    std::uintmax_t g_logOffset = 0;      // size of DirectorMode_Recorder.log when this recording started

    // The normal SKSE folder. SKSE::log::log_directory() can return a placeholder
    // folder name on newer game versions, so build the usual path ourselves.
    std::filesystem::path SkseDir() {
        auto logDir = SKSE::log::log_directory();
        if (!logDir) return {};
        auto myGames = logDir->parent_path().parent_path();
        return myGames / "Skyrim Special Edition" / "SKSE";
    }

    std::filesystem::path MarkerPath() {
        auto base = SkseDir();
        if (base.empty()) return {};
        return base / "DirectorModeRecordings" / "recording.active";
    }

    void SetupLog() {
        auto folder = SkseDir();
        if (folder.empty()) {
            SKSE::stl::report_and_fail("Director Mode: SKSE log folder not found");
        }
        std::error_code ec;
        std::filesystem::create_directories(folder, ec);
        auto path = folder / "DirectorMode_Recorder.log";
        auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(path.string(), true);
        auto logger = std::make_shared<spdlog::logger>("log", std::move(sink));
        spdlog::set_default_logger(std::move(logger));
        spdlog::set_level(spdlog::level::info);
        spdlog::flush_on(spdlog::level::info);
    }

    // If the marker file is still there at launch, the last session ended
    // (crash or force quit) while a recording was running.
    void CheckForUnfinishedRecording() {
        auto marker = MarkerPath();
        if (marker.empty()) return;
        std::error_code ec;
        if (!std::filesystem::exists(marker, ec)) return;
        std::string which;
        {
            std::ifstream in(marker);
            std::getline(in, which);
        }
        spdlog::warn("Previous session ended while recording. Unfinished recording (still usable): {}", which);
        std::filesystem::remove(marker, ec);
    }

    std::string Escape(const char* s) {
        std::string out;
        if (!s) return out;
        for (const char* p = s; *p; ++p) {
            if (*p == '"' || *p == '\\') out.push_back('\\');
            if (static_cast<unsigned char>(*p) < 32) continue;
            out.push_back(*p);
        }
        return out;
    }

    // Makes text safe to use in a file name.
    std::string Sanitize(std::string s) {
        auto isTrim = [](char c) { return c == ' ' || c == '"' || c == '\'' || c == '\t'; };
        while (!s.empty() && isTrim(s.front())) s.erase(s.begin());
        while (!s.empty() && isTrim(s.back())) s.pop_back();
        for (auto& c : s) {
            if (static_cast<unsigned char>(c) < 32 || std::string_view("<>:\"/\\|?*").find(c) != std::string_view::npos) {
                c = '_';
            } else if (c == ' ') {
                c = '_';
            }
        }
        if (s.size() > 60) s.resize(60);
        while (!s.empty() && s.back() == '.') s.pop_back();
        return s;
    }

    // Names the plugin made itself in older builds (Recorder_build_29, Editor_build_.24 ...) are treated as "automatic" so they follow the real versions
    bool LooksAutoPrefix(const std::string& p) { return p.rfind("Recorder_build_", 0) == 0; }
    bool LooksAutoName(const std::string& n) { return n.rfind("Editor_", 0) == 0; }
    std::string AutoPrefix() { return "Recorder_build_37"; }
    std::string AutoName() {
        std::ifstream in(SkseDir() / "DirectorMode_Editor" / "version.txt");
        std::string v; if (in && std::getline(in, v)) { v.erase(std::remove_if(v.begin(), v.end(), [](unsigned char c) { return !(std::isalnum(c) || c == '.' || c == '_' || c == '-'); }), v.end()); if (!v.empty()) return "Editor_" + v; }
        return "";
    }

    std::string StemFor(const std::string& stamp, const std::string& prefix0, const std::string& name0) {
        const std::string prefix = (prefix0.empty() || LooksAutoPrefix(prefix0)) ? std::string() : prefix0;
        const std::string name = (name0.empty() || LooksAutoName(name0)) ? std::string() : name0;
        std::string s;
        auto add = [&](const std::string& part) {
            if (part.empty()) return;
            if (!s.empty()) s += "_";
            s += part;
        };
        // defaults so every file says which versions made it: prefix = this Recorder build, name = installed Editor version
        add(prefix.empty() ? AutoPrefix() : prefix);
        std::string nm = name;
        if (nm.empty()) nm = AutoName();
        add(nm);
        add("rec_" + stamp);
        return s;
    }

    void Say(const std::string& msg) {
        if (auto c = RE::ConsoleLog::GetSingleton()) c->Print("%s", msg.c_str());
        spdlog::info("{}", msg);
    }

    std::filesystem::path PrefixFile() {
        auto base = SkseDir();
        if (base.empty()) return {};
        return base / "DirectorModeRecordings" / "prefix.txt";
    }

    void SavePrefix() {
        auto p = PrefixFile();
        if (p.empty()) return;
        std::error_code ec;
        std::filesystem::create_directories(p.parent_path(), ec);
        std::ofstream out(p, std::ios::out | std::ios::trunc);
        out << g_prefix << "\n";
    }

    void LoadPrefix() {
        auto p = PrefixFile();
        if (p.empty()) return;
        std::ifstream in(p);
        std::string line;
        if (std::getline(in, line)) g_prefix = Sanitize(line);
    }

    std::filesystem::path NamingFile() {
        auto base = SkseDir();
        if (base.empty()) return {};
        return base / "DirectorModeRecordings" / "naming.txt";
    }

    void WriteNamingFile() {
        auto p = NamingFile();
        if (p.empty()) return;
        std::error_code ec;
        std::filesystem::create_directories(p.parent_path(), ec);
        std::ofstream out(p, std::ios::out | std::ios::trunc);
        out << "# Director Mode naming. Edit, save, then start or stop a recording and it is picked up.\n";
        out << "# prefix = added to the start of every recording name (stays until you change it)\n";
        out << "# next   = name added after the prefix for every recording (stays until you change it)\n";
        out << "# prev   = rename the last finished recording\n";
        out << "prefix=" << g_prefix << "\n";
        out << "next=" << g_nextName << "\n";
        out << "prev=\n";
    }

    std::string RenameLast(const std::string& rawName);

    // Reads naming.txt. prefix stays; next and prev are used once and cleared.
    void ApplyNamingFile() {
        auto p = NamingFile();
        if (p.empty()) return;
        std::error_code ec;
        if (!std::filesystem::exists(p, ec)) {
            WriteNamingFile();
            return;
        }
        std::string prev;
        std::string next;
        bool haveNext = false;
        bool havePrefix = false;
        std::string prefix;
        {
            std::ifstream in(p);
            std::string line;
            while (std::getline(in, line)) {
                if (line.empty() || line[0] == '#') continue;
                auto eq = line.find('=');
                if (eq == std::string::npos) continue;
                auto key = line.substr(0, eq);
                auto value = Sanitize(line.substr(eq + 1));
                if (key == "prefix") {
                    havePrefix = true;
                    prefix = (value == "none" || value == "clear" || value == "off") ? std::string{} : value;
                } else if (key == "next") {
                    haveNext = true;
                    next = (value == "none" || value == "clear" || value == "off") ? std::string{} : value;
                } else if (key == "prev") {
                    prev = value;
                }
            }
        }
        if (havePrefix && prefix != g_prefix) {
            g_prefix = prefix;
            SavePrefix();
            spdlog::info("Naming file: prefix is now \"{}\"", g_prefix);
        }
        if (haveNext && next != g_nextName) {
            g_nextName = next;
            spdlog::info("Naming file: recordings will be named \"{}\"", next);
        }
        if (!prev.empty() && !g_recording.load()) {
            spdlog::info("Naming file: {}", RenameLast(prev));
        }
        if (!prev.empty()) WriteNamingFile();  // prev is used once, so clear it
    }

    // True while the game is paused, or any menu is open where the hotkey
    // could be a typed letter (for example the inventory search box).
    bool InBlockingMenu() {
        auto ui = RE::UI::GetSingleton();
        if (!ui) return true;
        if (ui->GameIsPaused()) return true;
        static constexpr std::string_view names[] = {
            "InventoryMenu", "MagicMenu", "ContainerMenu", "BarterMenu", "GiftMenu",
            "FavoritesMenu", "MapMenu", "Journal Menu", "TweenMenu", "StatsMenu",
            "LevelUp Menu", "Sleep/Wait Menu", "Crafting Menu", "Lockpicking Menu",
            "Book Menu", "MessageBoxMenu", "RaceSex Menu", "Console",
            "Console Native UI Menu", "Main Menu", "Loading Menu", "Training Menu",
            "Custom Menu", "Credits Menu", "TutorialMenu"
        };
        for (auto name : names) {
            if (ui->IsMenuOpen(name)) return true;
        }
        return false;
    }

    void CollectNodes(RE::NiAVObject* obj, std::vector<RE::NiNode*>& out) {
        if (!obj || out.size() >= kMaxNodes) return;
        auto node = obj->AsNode();
        if (!node) return;
        out.push_back(node);
        for (auto& child : node->GetChildren()) {
            CollectNodes(child.get(), out);
        }
    }

    // Real skeleton bones only: skip hair, clothing and physics helper nodes,
    // so the list stays stable when equipment changes.
    bool IsSkeletonBone(std::string_view n) {
        return n.starts_with("NPC ") || n.starts_with("CME ") || n.starts_with("WEAPON") ||
               n.starts_with("SHIELD") || n.starts_with("QUIVER") || n.starts_with("MagicEffects") ||
               n.find("Vagina") != std::string_view::npos || n.find("Clitoral") != std::string_view::npos ||
               n.find("Genital") != std::string_view::npos || n.find("Penis") != std::string_view::npos ||
               n.find("Pussy") != std::string_view::npos || n.find("Anus") != std::string_view::npos ||
               n.find("Scrot") != std::string_view::npos;
    }

    void MatrixToQuat(const RE::NiMatrix3& m, float q[4]) {
        const float m00 = m.entry[0][0], m01 = m.entry[0][1], m02 = m.entry[0][2];
        const float m10 = m.entry[1][0], m11 = m.entry[1][1], m12 = m.entry[1][2];
        const float m20 = m.entry[2][0], m21 = m.entry[2][1], m22 = m.entry[2][2];
        const float trace = m00 + m11 + m22;
        float x, y, z, w;
        if (trace > 0.0f) {
            const float s = std::sqrt(trace + 1.0f) * 2.0f;
            w = 0.25f * s;
            x = (m21 - m12) / s;
            y = (m02 - m20) / s;
            z = (m10 - m01) / s;
        } else if (m00 > m11 && m00 > m22) {
            const float s = std::sqrt(1.0f + m00 - m11 - m22) * 2.0f;
            w = (m21 - m12) / s;
            x = 0.25f * s;
            y = (m01 + m10) / s;
            z = (m02 + m20) / s;
        } else if (m11 > m22) {
            const float s = std::sqrt(1.0f + m11 - m00 - m22) * 2.0f;
            w = (m02 - m20) / s;
            x = (m01 + m10) / s;
            y = 0.25f * s;
            z = (m12 + m21) / s;
        } else {
            const float s = std::sqrt(1.0f + m22 - m00 - m11) * 2.0f;
            w = (m10 - m01) / s;
            x = (m02 + m20) / s;
            y = (m12 + m21) / s;
            z = 0.25f * s;
        }
        q[0] = x;
        q[1] = y;
        q[2] = z;
        q[3] = w;
    }

    // True when a dead actor's body has not moved since its bones were last written (a refresh is still written every 1.2 s).
    bool DeadBonesUnchanged(RE::Actor* a, std::int64_t ms) {
        if (!a->IsDead()) return false;
        auto n3d = a->Get3D();
        if (!n3d) return false;
        auto com = n3d->GetObjectByName(RE::BSFixedString("NPC COM [COM ]"));
        if (!com) return false;
        float q[4];
        MatrixToQuat(com->world.rotate, q);
        const auto& t = com->world.translate;
        auto& st = g_deadBones[a->GetFormID()];
        bool moved = !st.valid;
        if (st.valid) {
            const float dx = t.x - st.x, dy = t.y - st.y, dz = t.z - st.z;
            const float dot = std::fabs(q[0] * st.q[0] + q[1] * st.q[1] + q[2] * st.q[2] + q[3] * st.q[3]);
            moved = (dx * dx + dy * dy + dz * dz) > 0.25f || dot < 0.99995f || (ms - st.lastMs) >= 1200;
        }
        if (moved) {
            st.valid = true; st.x = t.x; st.y = t.y; st.z = t.z;
            for (int i = 0; i < 4; ++i) st.q[i] = q[i];
            st.lastMs = ms;
            return false;
        }
        return true;
    }

    // Collects the skeleton's bone names and local transforms for one actor.
    bool BuildBones(RE::Actor* a, std::vector<std::string>& names, std::string& data, std::vector<int>& parents) {
        auto root = a->Get3D(false);
        if (!root) return false;
        std::vector<RE::NiNode*> nodes;
        CollectNodes(root, nodes);
        if (nodes.empty()) return false;

        // Humanoids: real skeleton bones only (keeps the list stable when gear changes).
        // Creatures (spiders and so on) use other bone names, so record every named node.
        std::size_t skeletonLike = 0;
        for (auto node : nodes) {
            const char* raw = node->name.c_str();
            if (raw && IsSkeletonBone(raw)) ++skeletonLike;
        }
        const bool humanoid = skeletonLike >= 100;

        names.clear();
        parents.clear();
        std::vector<RE::NiNode*> keptNodes;
        data = "[";
        bool first = true;
        std::size_t kept = 0;
        for (auto node : nodes) {
            const char* raw = node->name.c_str();
            std::string_view name = raw ? raw : "";
            if (name.empty()) continue;
            if (humanoid && !IsSkeletonBone(name)) continue;
            ++kept;
            names.emplace_back(name);
            keptNodes.push_back(node);
            float q[4];
            MatrixToQuat(node->local.rotate, q);
            const auto& t = node->local.translate;
            if (!first) data += ",";
            first = false;
            data += std::format("[{:.3f},{:.3f},{:.3f},{:.3f},{:.1f},{:.1f},{:.1f},{:.3f}]",
                                q[0], q[1], q[2], q[3], t.x, t.y, t.z, node->local.scale);
        }
        data += "]";

        // Parent link of each recorded bone: the nearest recorded ancestor (-1 = none).
        {
            std::unordered_map<RE::NiNode*, int> index;
            for (std::size_t i = 0; i < keptNodes.size(); ++i) index[keptNodes[i]] = static_cast<int>(i);
            for (auto n : keptNodes) {
                int pi = -1;
                for (RE::NiNode* up = n->parent; up; up = up->parent) {
                    auto it = index.find(up);
                    if (it != index.end()) { pi = it->second; break; }
                }
                parents.push_back(pi);
            }
        }

        auto& logged = g_boneCountLogged[a->GetFormID()];
        if (!logged) {
            logged = true;
            spdlog::info("Bones for {} ({:08X}): {} nodes in the tree, {} bones recorded ({})",
                         a->GetName() ? a->GetName() : "?", a->GetFormID(), nodes.size(), kept,
                         humanoid ? "humanoid" : "creature, all nodes");
        }
        return kept > 0;
    }

    // Facial expression, modifier (blink, brow, eye) and phoneme (mouth shape) values.
    // Written so it still compiles if the library names a group differently.
    std::string BuildFace(RE::Actor* a) {
        auto fg = a->GetFaceGenAnimationData();
        if (!fg) return {};
        auto arr = [](auto* kf) -> std::string {
            std::string s = "[";
            if (kf && kf->values && kf->count > 0 && kf->count <= 64) {
                for (std::uint32_t i = 0; i < kf->count; ++i) {
                    if (i) s += ",";
                    s += std::format("{:.2f}", kf->values[i]);
                }
            }
            return s + "]";
        };
        auto build = [&](auto* f) -> std::string {
            std::string e = "[]", m = "[]", p = "[]", c = "[]";
            if constexpr (requires { f->expressionKeyFrame; }) e = arr(&f->expressionKeyFrame);
            if constexpr (requires { f->modifierKeyFrame; }) m = arr(&f->modifierKeyFrame);
            if constexpr (requires { f->phenomeKeyFrame; }) p = arr(&f->phenomeKeyFrame);
            if constexpr (requires { f->customKeyFrame; }) c = arr(&f->customKeyFrame);
            return std::format("{{\"e\":{},\"m\":{},\"p\":{},\"c\":{}}}", e, m, p, c);
        };
        return build(fg);
    }

    void RegisterGraphSink(RE::Actor* a);


    // ---------------------------------------------------------------- build 13: settings, markers, zones
    constexpr float kUnitsPerMeter = 70.0f;  // one game unit is about 1.43 cm

    struct Settings {
        int placeKey = 49;          // N (DirectInput scan code)
        int clearKey = 49;          // N again; with Shift held it clears the markers (clearMods)
        float greenM = 15.0f;       // green ring: full detail around Trixy
        float orangeM = 50.0f;      // orange ring: mid distance actors (bones, lower rate)
        float redM = 150.0f;        // red ring: far actors (positions only)
        float yellowM = 40.0f;      // yellow ring around each marker: record everything
        float corridorM = 8.0f;     // half width of the corridor between Trixy and a marker
        int maxBoneActors = 24;
        bool showZones = true;
        bool showCorridor = true;
        bool autoHostile = true;
        bool autoDragon = true;
        // build 14
        int toggleKey = 19;         // R: start / stop recording
        int moveLogKey = 27;        // ]: SexLab scene move key, logged as an event while recording
        int skinDumpKey = 66;       // F8: write the skin shader dump now
        // modifier masks for the hotkeys: 1 = Shift, 2 = Ctrl, 4 = Alt (must match exactly)
        int toggleMods = 1, placeMods = 0, clearMods = 1, skinMods = 0;
        bool skinAuto = true;       // dump the player's skin shaders at recording start, scene start and scene end
        bool skinFlat = true;       // cap shine on the player's own body skin
        bool skinOnlyNoSpec = true; // ...only on skin that has no specular map (the plastic signature)
        float skinCapSpec = 0.35f;  // highest specular strength allowed on body skin
        float skinCapGloss = 20.0f; // highest glossiness (specular power) allowed on body skin
        bool skinSpecOff = false;   // test: switch specular off on body skin completely
        bool sceneFullRate = true;  // scene actors get bones every sample (not every third)
        // build 37: Practical Defeat watcher
        bool pdWatch = true;        // watch for a stuck Practical Defeat state and log it
        bool pdAuto = true;         // run the recovery commands when stuck
        int pdSeconds = 20;         // seconds the stuck state must last before the first fix
    };
    Settings g_cfg;
    int g_capture = 0;  // which hotkey field is waiting for a key press (0 = none)
    const char* KeyName(int c) {
        static const char* row1 = "QWERTYUIOP";
        static const char* row2 = "ASDFGHJKL";
        static const char* row3 = "ZXCVBNM";
        static char buf[24];
        if (c >= 16 && c <= 25) { buf[0] = row1[c - 16]; buf[1] = 0; return buf; }
        if (c >= 30 && c <= 38) { buf[0] = row2[c - 30]; buf[1] = 0; return buf; }
        if (c >= 44 && c <= 50) { buf[0] = row3[c - 44]; buf[1] = 0; return buf; }
        if (c >= 2 && c <= 10) { std::snprintf(buf, sizeof buf, "%d", c - 1); return buf; }
        if (c == 11) return "0";
        if (c >= 59 && c <= 68) { std::snprintf(buf, sizeof buf, "F%d", c - 58); return buf; }
        if (c == 87) return "F11";
        if (c == 88) return "F12";
        switch (c) {
            case 26: return "[";
            case 27: return "]";
            case 39: return ";";
            case 40: return "'";
            case 41: return "`";
            case 43: return "\\";
            case 51: return ",";
            case 52: return ".";
            case 53: return "/";
            case 12: return "-";
            case 13: return "=";
            case 14: return "Backspace";
            case 15: return "Tab";
            case 57: return "Space";
            case 199: return "Home";
            case 207: return "End";
            case 210: return "Insert";
            case 211: return "Delete";
            case 201: return "PageUp";
            case 209: return "PageDown";
        }
        std::snprintf(buf, sizeof buf, "key %d", c);
        return buf;
    }
    // Reads the keyboard directly while a hotkey field is waiting, because the menu window swallows the game's key events.
    // Returns 1 and sets outCode when a key was pressed, -1 when Esc cancelled, 0 when nothing happened.
    int PollKeyCapture(int& outCode) {
        for (int vk = 8; vk < 255; ++vk) {
            if (vk == 1 || vk == 2 || vk == 4 || vk == 5 || vk == 6 || vk == 16 || vk == 17 || vk == 18) continue;
            if (!(GetAsyncKeyState(vk) & 0x8000)) continue;
            if (vk == 27) return -1;
            UINT sc = MapVirtualKeyW((UINT)vk, MAPVK_VK_TO_VSC_EX);
            int code = ((sc & 0xFF00) == 0xE000) ? int((sc & 0xFF) | 0x80) : int(sc & 0xFF);
            if (code <= 0) continue;
            outCode = code;
            return 1;
        }
        return 0;
    }
    int* ModsPtr(int id) {
        switch (id) {
            case 1: return &g_cfg.toggleMods;
            case 2: return &g_cfg.placeMods;
            case 3: return &g_cfg.clearMods;
            case 5: return &g_cfg.skinMods;
        }
        return nullptr;
    }
    std::string ComboName(int key, int mods) {
        std::string r;
        if (mods & 2) r += "Ctrl+";
        if (mods & 4) r += "Alt+";
        if (mods & 1) r += "Shift+";
        return r + KeyName(key);
    }
    int HeldMods() {
        return ((GetAsyncKeyState(VK_SHIFT) & 0x8000) ? 1 : 0) | ((GetAsyncKeyState(VK_CONTROL) & 0x8000) ? 2 : 0) | ((GetAsyncKeyState(VK_MENU) & 0x8000) ? 4 : 0);
    }
    int* KeyPtr(int id) {
        switch (id) {
            case 1: return &g_cfg.toggleKey;
            case 2: return &g_cfg.placeKey;
            case 3: return &g_cfg.clearKey;
            case 4: return &g_cfg.moveLogKey;
            case 5: return &g_cfg.skinDumpKey;
        }
        return nullptr;
    }

    struct Marker { float x, y, z; };
    std::vector<Marker> g_markers;
    std::mutex g_markerMutex;

    struct Ring {
        std::vector<RE::NiPoint3> pts;
        std::uint32_t color = 0;  // 0xAABBGGRR
        int kind = 0;             // 0 closed ring, 1 open line, 2 flag (pts[0] base, pts[1] top)
    };
    std::vector<Ring> g_rings;
    std::mutex g_ringMutex;

    std::filesystem::path CfgPath() {
        auto b = SkseDir();
        return b.empty() ? std::filesystem::path{} : b / "DirectorModeSettings.ini";
    }

    void SaveCfg() {
        auto path = CfgPath();
        if (path.empty()) return;
        std::ofstream f(path, std::ios::out | std::ios::trunc);
        if (!f.is_open()) return;
        f << "; Director Mode settings. Distances are in meters. Key numbers are DirectInput scan codes\n"
             "; (R = 19, T = 20, Y = 21, G = 34, H = 35, J = 36, K = 37, L = 38, F5 = 63, F6 = 64).\n"
             "; Defaults: Shift+R records, Shift+N drops a marker, Alt+N clears markers. Modifiers are set per key in the menu.\n"
             "; If you set a different clear key, it works without Shift.\n";
        f << std::format("PlaceMarkerKey={}\nClearMarkerKey={}\n", g_cfg.placeKey, g_cfg.clearKey);
        f << std::format("GreenRadiusM={}\nOrangeRadiusM={}\nRedRadiusM={}\nYellowRadiusM={}\nCorridorHalfWidthM={}\n",
                         g_cfg.greenM, g_cfg.orangeM, g_cfg.redM, g_cfg.yellowM, g_cfg.corridorM);
        f << "ConfigVersion=18\n";
        f << std::format("ToggleMods={}\nPlaceMods={}\nClearMods={}\nSkinDumpMods={}\n", g_cfg.toggleMods, g_cfg.placeMods, g_cfg.clearMods, g_cfg.skinMods);
        f << std::format("SkinOnlyNoSpecMap={}\n", g_cfg.skinOnlyNoSpec ? 1 : 0);
        f << std::format("ToggleKey={}\nSceneMoveLogKey={}\nSkinDumpKey={}\nSkinAutoDump={}\nSkinFlat={}\nSkinCapSpecular={}\nSkinCapGloss={}\nSkinSpecularOff={}\nSceneFullRate={}\n",
                         g_cfg.toggleKey, g_cfg.moveLogKey, g_cfg.skinDumpKey, g_cfg.skinAuto ? 1 : 0, g_cfg.skinFlat ? 1 : 0,
                         g_cfg.skinCapSpec, g_cfg.skinCapGloss, g_cfg.skinSpecOff ? 1 : 0, g_cfg.sceneFullRate ? 1 : 0);
        f << std::format("MaxBoneActors={}\nShowZones={}\nShowCorridor={}\nAutoHostile={}\nAutoDragon={}\n",
                         g_cfg.maxBoneActors, g_cfg.showZones ? 1 : 0, g_cfg.showCorridor ? 1 : 0,
                         g_cfg.autoHostile ? 1 : 0, g_cfg.autoDragon ? 1 : 0);
        f << std::format("PdWatch={}\nPdAuto={}\nPdSeconds={}\n", g_cfg.pdWatch ? 1 : 0, g_cfg.pdAuto ? 1 : 0, g_cfg.pdSeconds);
    }

    void LoadCfg() {
        auto path = CfgPath();
        if (path.empty()) return;
        std::ifstream f(path);
        if (!f.is_open()) {
            SaveCfg();
            return;
        }
        std::string line;
        int cfgVersion = 0;
        while (std::getline(f, line)) {
            if (line.empty() || line[0] == ';' || line[0] == '#') continue;
            auto eq = line.find('=');
            if (eq == std::string::npos) continue;
            std::string k = line.substr(0, eq), v = line.substr(eq + 1);
            while (!v.empty() && (v.back() == '\r' || v.back() == ' ')) v.pop_back();
            float num = 0;
            try { num = std::stof(v); } catch (...) { continue; }
            if (k == "PlaceMarkerKey") g_cfg.placeKey = (int)num;
            else if (k == "ClearMarkerKey") g_cfg.clearKey = (int)num;
            else if (k == "GreenRadiusM") g_cfg.greenM = num;
            else if (k == "OrangeRadiusM") g_cfg.orangeM = num;
            else if (k == "RedRadiusM") g_cfg.redM = num;
            else if (k == "YellowRadiusM") g_cfg.yellowM = num;
            else if (k == "CorridorHalfWidthM") g_cfg.corridorM = num;
            else if (k == "MaxBoneActors") g_cfg.maxBoneActors = std::clamp((int)num, 1, 64);
            else if (k == "ShowZones") g_cfg.showZones = num != 0;
            else if (k == "ShowCorridor") g_cfg.showCorridor = num != 0;
            else if (k == "AutoHostile") g_cfg.autoHostile = num != 0;
            else if (k == "AutoDragon") g_cfg.autoDragon = num != 0;
            else if (k == "ToggleKey") g_cfg.toggleKey = (int)num;
            else if (k == "SceneMoveLogKey") g_cfg.moveLogKey = (int)num;
            else if (k == "SkinDumpKey") g_cfg.skinDumpKey = (int)num;
            else if (k == "SkinAutoDump") g_cfg.skinAuto = num != 0;
            else if (k == "SkinFlat") g_cfg.skinFlat = num != 0;
            else if (k == "SkinCapSpecular") g_cfg.skinCapSpec = num;
            else if (k == "SkinCapGloss") g_cfg.skinCapGloss = num;
            else if (k == "SkinSpecularOff") g_cfg.skinSpecOff = num != 0;
            else if (k == "SceneFullRate") g_cfg.sceneFullRate = num != 0;
            else if (k == "SkinOnlyNoSpecMap") g_cfg.skinOnlyNoSpec = num != 0;
            else if (k == "PdWatch") g_cfg.pdWatch = num != 0;
            else if (k == "PdAuto") g_cfg.pdAuto = num != 0;
            else if (k == "PdSeconds") g_cfg.pdSeconds = std::clamp((int)num, 5, 300);
            else if (k == "ConfigVersion") cfgVersion = (int)num;
            else if (k == "ToggleMods") g_cfg.toggleMods = (int)num & 7;
            else if (k == "PlaceMods") g_cfg.placeMods = (int)num & 7;
            else if (k == "ClearMods") g_cfg.clearMods = (int)num & 7;
            else if (k == "SkinDumpMods") g_cfg.skinMods = (int)num & 7;
        }
        if (cfgVersion < 18) {  // build 18 defaults: Shift+R records, Shift+N places a marker, Alt+N clears markers
            g_cfg.toggleKey = 19; g_cfg.toggleMods = 1;
            g_cfg.placeKey = 49;  g_cfg.placeMods = 1;
            g_cfg.clearKey = 49;  g_cfg.clearMods = 4;
            g_cfg.skinMods = 0;
            if (cfgVersion >= 15) SaveCfg();
        }
        else if (cfgVersion < 16) {  // Shift+R records (harder to hit by accident); Shift+N clears markers
            g_cfg.toggleMods = 1;
            g_cfg.placeMods = 0;
            g_cfg.clearMods = 1;
            g_cfg.skinMods = 0;
            if (cfgVersion >= 15) SaveCfg();
        }
        if (cfgVersion < 15) {  // new default keys: R records, N places markers, F8 skin dump (F5 and F7 are quick save and load)
            g_cfg.toggleKey = 19;
            g_cfg.placeKey = 49;
            g_cfg.clearKey = 49;
            g_cfg.skinDumpKey = 66;
            g_cfg.skinFlat = true;
            SaveCfg();
        }
        spdlog::info("Settings: green {} m, orange {} m, red {} m, yellow {} m, corridor {} m, place key {}, clear key {}",
                     g_cfg.greenM, g_cfg.orangeM, g_cfg.redM, g_cfg.yellowM, g_cfg.corridorM, g_cfg.placeKey, g_cfg.clearKey);
    }

    float GroundZ(const RE::NiPoint3& p, float fallback) {
        float h = 0.0f;
        auto tes = RE::TES::GetSingleton();
        if (tes && tes->GetLandHeight(p, h)) return h;
        return fallback;
    }

    // Distance in the ground plane from point (px,py) to the segment a-b.
    float DistToSegment2D(float px, float py, float ax, float ay, float bx, float by) {
        const float dx = bx - ax, dy = by - ay;
        const float len2 = dx * dx + dy * dy;
        float t = len2 > 0.0f ? ((px - ax) * dx + (py - ay) * dy) / len2 : 0.0f;
        t = std::clamp(t, 0.0f, 1.0f);
        const float cx = ax + dx * t - px, cy = ay + dy * t - py;
        return std::sqrt(cx * cx + cy * cy);
    }

    Ring MakeRing(const RE::NiPoint3& c, float radius, std::uint32_t color) {
        Ring r;
        r.color = color;
        r.kind = 0;
        constexpr int segs = 96;
        float lastZ = c.z;
        for (int i = 0; i < segs; ++i) {
            const float a = 6.2831853f * float(i) / float(segs);
            RE::NiPoint3 p{ c.x + std::cos(a) * radius, c.y + std::sin(a) * radius, lastZ };
            lastZ = GroundZ(p, lastZ);  // terrain height; keeps the previous height where no ground is loaded
            p.z = lastZ + 8.0f;
            r.pts.push_back(p);
        }
        return r;
    }

    // Runs on the game thread a few times a second: terrain lookups stay off the render thread.
    void RebuildRings() {
        auto player = RE::PlayerCharacter::GetSingleton();
        if (!player || !player->Is3DLoaded() || !g_cfg.showZones) {
            std::lock_guard l(g_ringMutex);
            g_rings.clear();
            return;
        }
        std::vector<Ring> out;
        const auto pp = player->GetPosition();
        out.push_back(MakeRing(pp, g_cfg.greenM * kUnitsPerMeter, IM_COL32(60, 220, 90, 255)));
        out.push_back(MakeRing(pp, g_cfg.orangeM * kUnitsPerMeter, IM_COL32(255, 150, 30, 255)));
        out.push_back(MakeRing(pp, g_cfg.redM * kUnitsPerMeter, IM_COL32(235, 50, 50, 255)));
        std::vector<Marker> markers;
        {
            std::lock_guard l(g_markerMutex);
            markers = g_markers;
        }
        for (auto& m : markers) {
            RE::NiPoint3 mc{ m.x, m.y, m.z };
            out.push_back(MakeRing(mc, g_cfg.yellowM * kUnitsPerMeter, IM_COL32(255, 220, 40, 255)));
            Ring flag;
            flag.kind = 2;
            flag.color = IM_COL32(255, 220, 40, 255);
            flag.pts = { RE::NiPoint3{ m.x, m.y, m.z + 8.0f }, RE::NiPoint3{ m.x, m.y, m.z + 150.0f } };
            out.push_back(std::move(flag));
            if (g_cfg.showCorridor) {
                const float dx = m.x - pp.x, dy = m.y - pp.y;
                const float len = std::sqrt(dx * dx + dy * dy);
                if (len > 200.0f) {
                    const float nx = -dy / len, ny = dx / len;
                    const float hw = g_cfg.corridorM * kUnitsPerMeter;
                    const int n = std::clamp(int(len / 700.0f), 2, 60);
                    for (int side = -1; side <= 1; side += 2) {
                        Ring line;
                        line.kind = 1;
                        line.color = IM_COL32(70, 140, 255, 255);
                        float z = pp.z;
                        for (int i = 0; i <= n; ++i) {
                            const float t = float(i) / float(n);
                            RE::NiPoint3 p{ pp.x + dx * t + nx * hw * side, pp.y + dy * t + ny * hw * side, z };
                            z = GroundZ(p, z);
                            p.z = z + 8.0f;
                            line.pts.push_back(p);
                        }
                        out.push_back(std::move(line));
                    }
                }
            }
        }
        std::lock_guard l(g_ringMutex);
        g_rings = std::move(out);
    }

    // Overlay, drawn by the SKSE Menu Framework every frame on the render thread. Only reads copies.
    bool Project(RE::NiCamera* cam, const RE::NiPoint3& p, float w, float h, ImGuiMCP::ImVec2& out) {
        float x = 0, y = 0, z = 0;
        auto& rd = cam->GetRuntimeData();
        auto& rd2 = cam->GetRuntimeData2();
        if (!RE::NiCamera::WorldPtToScreenPt3(rd.worldToCam, rd2.port, p, x, y, z, 1e-5f)) return false;
        if (z < 0.0f || z > 1.0f) return false;
        out.x = x * w;
        out.y = (1.0f - y) * h;
        return true;
    }

    void __stdcall RenderOverlay() {
        if (!g_cfg.showZones) return;
        auto cam = RE::Main::WorldRootCamera();
        auto draw = ImGuiMCP::GetForegroundDrawList();
        auto io = ImGuiMCP::GetIO();
        if (!cam || !draw || !io) return;
        const float w = io->DisplaySize.x, h = io->DisplaySize.y;
        std::vector<Ring> rings;
        {
            std::lock_guard l(g_ringMutex);
            rings = g_rings;
        }
        for (auto& r : rings) {
            if (r.kind == 2) {
                ImGuiMCP::ImVec2 a, b;
                if (!Project(cam, r.pts[0], w, h, a) || !Project(cam, r.pts[1], w, h, b)) continue;
                ImGuiMCP::ImDrawListManager::AddLine(draw, a, b, r.color, 3.0f);
                const float s = std::max(14.0f, (a.y - b.y) * 0.35f);
                ImGuiMCP::ImDrawListManager::AddTriangleFilled(
                    draw, b, ImGuiMCP::ImVec2(b.x + s * 1.4f, b.y + s * 0.5f), ImGuiMCP::ImVec2(b.x, b.y + s), r.color);
                continue;
            }
            const std::size_t n = r.pts.size();
            if (n < 2) continue;
            ImGuiMCP::ImVec2 prev{}, first{};
            bool prevOk = false, firstOk = false;
            for (std::size_t i = 0; i < n; ++i) {
                ImGuiMCP::ImVec2 cur{};
                const bool ok = Project(cam, r.pts[i], w, h, cur);
                if (i == 0) { first = cur; firstOk = ok; }
                if (ok && prevOk) ImGuiMCP::ImDrawListManager::AddLine(draw, prev, cur, r.color, 2.5f);
                prev = cur;
                prevOk = ok;
            }
            if (r.kind == 0 && prevOk && firstOk) ImGuiMCP::ImDrawListManager::AddLine(draw, prev, first, r.color, 2.5f);
        }
    }

    // Markers.
    std::int64_t NowMs();
    void WriteEventLine(const std::string& s);

    void PlaceMarker() {
        auto player = RE::PlayerCharacter::GetSingleton();
        if (!player) return;
        RE::NiPoint3 pos = player->GetPosition();
        if (auto cam = RE::PlayerCamera::GetSingleton(); cam && cam->cameraRoot) pos = cam->cameraRoot->world.translate;
        const float z = GroundZ(pos, player->GetPositionZ());
        {
            std::lock_guard l(g_markerMutex);
            if (g_markers.size() >= 8) g_markers.erase(g_markers.begin());
            g_markers.push_back({ pos.x, pos.y, z });
        }
        WriteEventLine(std::format("{{\"ev\":\"marker\",\"t\":{},\"x\":{:.1f},\"y\":{:.1f},\"z\":{:.1f}}}\n", NowMs(), pos.x, pos.y, z));
        RE::DebugNotification("Director: marker placed");
    }

    void ClearMarkers() {
        {
            std::lock_guard l(g_markerMutex);
            g_markers.clear();
        }
        WriteEventLine(std::format("{{\"ev\":\"marker\",\"t\":{},\"clear\":1}}\n", NowMs()));
        RE::DebugNotification("Director: markers cleared");
    }

    void WriteMarkerSnapshot() {
        std::vector<Marker> m;
        {
            std::lock_guard l(g_markerMutex);
            m = g_markers;
        }
        for (auto& k : m)
            WriteEventLine(std::format("{{\"ev\":\"marker\",\"t\":{},\"x\":{:.1f},\"y\":{:.1f},\"z\":{:.1f}}}\n", NowMs(), k.x, k.y, k.z));
    }

    std::unordered_set<std::uint32_t> g_seenActors;
    std::unordered_map<std::uint32_t, bool> g_isDragon;
    std::int64_t g_lastEnvMs = -10000;
    std::uint32_t g_lastPlaceCell = 0xFFFFFFFF;   // cell last written as a "place" line

    // "Plugin.esp|LOCALID" for a form, so a recording still points at the right form after the load order changes.
    std::string Qualified(const RE::TESForm* f) {
        if (!f) return "";
        auto id = f->GetFormID();
        const RE::TESFile* file = f->GetFile(0);
        if (!file) return std::format("|{:X}", id);
        const std::uint32_t local = (id >> 24) == 0xFE ? (id & 0xFFF) : (id & 0xFFFFFF);
        return std::format("{}|{:X}", file->GetFilename(), local);
    }

    // ---- scene props: spawned or animated objects near the player (creatures that are not actors, tentacles, toys, furniture)
    struct PropInfo { RE::ObjectRefHandle h; std::int64_t lastPos = -1000, lastBone = -1000, lastSeen = 0; std::size_t nBones = 0; };
    std::map<std::uint32_t, PropInfo> g_props;
    std::int64_t g_propScan = -100000;
    std::string RecordProps(std::int64_t ms, RE::PlayerCharacter* player) {
        std::string out;
        if (ms < g_propScan) { g_props.clear(); g_propScan = -100000; }
        const auto pp = player->GetPosition();
        if (ms - g_propScan >= 1000) {
            g_propScan = ms;
            std::vector<RE::TESObjectREFR*> found;
            if (auto cell = player->GetParentCell()) {   // the cell's own list: the world-wide search crashed inside interiors
                cell->ForEachReferenceInRange(pp, 1500.0f, [&](auto&& rr) {
                    RE::TESObjectREFR* r = nullptr;
                    if constexpr (std::is_pointer_v<std::remove_reference_t<decltype(rr)>>) r = rr; else r = &rr;
                    if (!r || found.size() >= 40) return RE::BSContainer::ForEachResult::kContinue;
                    if (r == player || r->As<RE::Actor>() || r->IsDisabled() || !r->Get3D()) return RE::BSContainer::ForEachResult::kContinue;
                    auto* base = r->GetBaseObject(); if (!base) return RE::BSContainer::ForEachResult::kContinue;
                    const auto ft = base->GetFormType();
                    const bool dyn = r->GetFormID() >= 0xFF000000;
                    const bool kind = ft == RE::FormType::Static || ft == RE::FormType::MovableStatic || ft == RE::FormType::Activator ||
                                      ft == RE::FormType::Furniture || ft == RE::FormType::Misc || ft == RE::FormType::Weapon || ft == RE::FormType::Container ||
                                      ft == RE::FormType::TalkingActivator;
                    if (!kind) return RE::BSContainer::ForEachResult::kContinue;
                    const auto bid = base->GetFormID();
                    if (bid == 0x3B || bid == 0x34 || bid == 0x10) return RE::BSContainer::ForEachResult::kContinue;   // invisible X-markers: noise
                    const bool nearby = r->GetPosition().GetDistance(pp) < 450.0f;
                    if (dyn || ((ft == RE::FormType::Furniture || ft == RE::FormType::Activator) && nearby)) found.push_back(r);
                    return RE::BSContainer::ForEachResult::kContinue;
                });
            }
            for (auto* r : found) {
                const auto id = r->GetFormID();
                auto it = g_props.find(id);
                if (it != g_props.end()) { it->second.lastSeen = ms; continue; }
                if (g_props.size() >= 16) break;
                PropInfo pi; pi.h = r->GetHandle(); pi.lastSeen = ms;
                std::vector<RE::NiNode*> nodes; CollectNodes(r->Get3D(), nodes);
                std::string names = "[";
                bool first = true; std::size_t nn = 0;
                if (nodes.size() > 1 && nodes.size() <= 160) {
                    for (auto n : nodes) { const char* nm = n->name.c_str(); if (!nm || !*nm) continue; if (!first) names += ","; first = false; names += "\"" + Escape(nm) + "\""; ++nn; }
                }
                names += "]";
                pi.nBones = nn;
                auto* base = r->GetBaseObject();
                out += std::format("{{\"ev\":\"propdef\",\"t\":{},\"id\":{},\"bq\":\"{}\",\"n\":\"{}\",\"ft\":{},\"dyn\":{},\"names\":{}}}\n",
                                   ms, id, Escape(Qualified(base).c_str()), Escape(base->GetName() ? base->GetName() : ""), static_cast<int>(base->GetFormType()),
                                   id >= 0xFF000000 ? 1 : 0, names);
                spdlog::info("Prop: {:08X} {} ({}) base {} type {} nodes {} dynamic {}", id, base->GetName() ? base->GetName() : "?", r->GetName() ? r->GetName() : "", Qualified(base),
                             static_cast<int>(base->GetFormType()), nodes.size(), id >= 0xFF000000);
                g_props.emplace(id, std::move(pi));
            }
        }
        for (auto it = g_props.begin(); it != g_props.end();) {
            auto ref = it->second.h.get();
            auto* o = ref ? ref->Get3D() : nullptr;
            if (!ref || !o || ref->IsDisabled() || ref->GetPosition().GetDistance(pp) > 2600.0f || ms - it->second.lastSeen > 6000) { it = g_props.erase(it); continue; }
            if (ms - it->second.lastPos >= 99) {
                it->second.lastPos = ms;
                float q[4]; MatrixToQuat(o->world.rotate, q);
                const auto& t = o->world.translate;
                std::string line = std::format("{{\"ev\":\"prop\",\"t\":{},\"id\":{},\"p\":[{:.1f},{:.1f},{:.1f}],\"q\":[{:.4f},{:.4f},{:.4f},{:.4f}],\"s\":{:.3f}",
                                               ms, it->first, t.x, t.y, t.z, q[0], q[1], q[2], q[3], o->world.scale);
                if (it->second.nBones > 0 && ms - it->second.lastBone >= 299) {
                    it->second.lastBone = ms;
                    std::vector<RE::NiNode*> nodes; CollectNodes(o, nodes);
                    line += ",\"b\":[";
                    bool first = true;
                    for (auto n : nodes) {
                        const char* nm = n->name.c_str(); if (!nm || !*nm) continue;
                        float bq[4]; MatrixToQuat(n->local.rotate, bq); const auto& lt = n->local.translate;
                        if (!first) line += ","; first = false;
                        line += std::format("[{:.3f},{:.3f},{:.3f},{:.3f},{:.1f},{:.1f},{:.1f},{:.3f}]", bq[0], bq[1], bq[2], bq[3], lt.x, lt.y, lt.z, n->local.scale);
                    }
                    line += "]";
                }
                line += "}\n";
                out += line;
            }
            ++it;
        }
        return out;
    }
    // "look" event: what an actor wears and its basic body numbers, so the Editor can dress a stand-in copy.
    std::mutex g_lookMx;
    std::unordered_set<std::uint32_t> g_lookDirty;   // actors whose equipment changed since their last look line
    // Attached parts: meshes and named nodes that are not part of the plain skeleton (ovipositors, tentacles, tails, worn meshes), with their hidden flag and scale.
    // Scripts show, hide and scale these without any equip event, so the list is also re-checked every few seconds.
    void CollectAtt(RE::NiAVObject* n, std::vector<std::string>& out, int depth) {
        if (!n || depth > 25 || out.size() >= 60) return;
        const char* nm = n->name.c_str();
        if (nm && nm[0] && std::strncmp(nm, "NPC ", 4) != 0 && !std::strstr(nm, "[Ovl") && !std::strstr(nm, "[ovl")) {   // RaceMenu overlay slots are skipped
            static const char* kw[] = { "Genital", "Penis", "Ovipos", "Tentacle", "Schlong", "SOS", "Egg", "Tail", "Wing", "Sac", "Cock", "Dick", "Scrot", "Stinger", "Mandible" };
            bool take = n->AsGeometry() != nullptr;
            if (!take) for (auto* w : kw) if (std::strstr(nm, w)) { take = true; break; }
            if (take) {
                std::string e = std::format("{}|{}|{:.3f}", nm, n->GetFlags().all(RE::NiAVObject::Flag::kHidden) ? 1 : 0, n->local.scale);
                bool dup = false; for (auto& o : out) if (o == e) { dup = true; break; }
                if (!dup) out.push_back(std::move(e));
            }
        }
        if (auto* nn = n->AsNode()) for (auto& ch : nn->GetChildren()) if (ch) CollectAtt(ch.get(), out, depth + 1);
    }
    std::string AttList(RE::Actor* a) {
        std::vector<std::string> v;
        if (auto* r = a ? a->Get3D() : nullptr) CollectAtt(r, v, 0);
        std::string s;
        for (auto& e : v) { if (!s.empty()) s += ","; s += std::format("\"{}\"", Escape(e.c_str())); }
        return s;
    }
    std::unordered_map<std::uint32_t, std::string> g_attSig;
    std::int64_t g_lastAttMs = 0;
    std::string LookLine(RE::Actor* a, std::int64_t ms) {
        auto base = a->GetActorBase();
        std::string worn;
        auto inv = a->GetInventory([](RE::TESBoundObject& o) { return o.IsArmor() || o.IsWeapon() || o.IsAmmo(); });
        for (auto& kv : inv) {
            if (!kv.first || !kv.second.second || !kv.second.second->IsWorn()) continue;
            if (!worn.empty()) worn += ",";
            worn += std::format("\"{}\"", Escape(Qualified(kv.first).c_str()));
        }
        auto outfit = base ? base->defaultOutfit : nullptr;
        const std::string att = AttList(a);
        g_attSig[a->GetFormID()] = att;
        return std::format("{{\"ev\":\"look\",\"t\":{},\"id\":{},\"sex\":{},\"wt\":{:.1f},\"ht\":{:.3f},\"outfit\":\"{}\",\"worn\":[{}],\"att\":[{}]}}\n",
                           ms, a->GetFormID(), base ? (int)base->GetSex() : -1, base ? base->weight : 0.f, base ? base->height : 1.f,
                           Escape(Qualified(outfit).c_str()), worn, att);
    }
    void StopRecording();
    // Recorder and Editor share named events so a recording and a playback never run at the same time.
    HANDLE SharedEv(const char* name) {   // kept open for the life of the game: a named event vanishes when its last handle closes
        static std::mutex mx; static std::map<std::string, HANDLE> hs;
        std::lock_guard<std::mutex> lk(mx);
        auto it = hs.find(name); if (it != hs.end()) return it->second;
        HANDLE h = CreateEventA(nullptr, TRUE, FALSE, name); hs[name] = h; return h;
    }
    bool EvIsSet(const char* name) { HANDLE h = SharedEv(name); return h && WaitForSingleObject(h, 0) == WAIT_OBJECT_0; }
    void EvSet(const char* name, bool on) { HANDLE h = SharedEv(name); if (!h) return; if (on) SetEvent(h); else ResetEvent(h); }
    float g_lastCamSent = 0;

    // Runs on the game thread.
    void WriteSample() {
        if (g_recording.load() && EvIsSet("DirectorMode_StopRecordingReq")) {   // the Editor wants to play: stop (next frame, outside the lock)
            EvSet("DirectorMode_StopRecordingReq", false);
            SKSE::GetTaskInterface()->AddTask([] { if (g_recording.load()) StopRecording(); });
            return;
        }
        std::lock_guard lock(g_mutex);
        if (!g_recording.load() || !g_out.IsOpen()) return;

        auto player = RE::PlayerCharacter::GetSingleton();
        if (!player || !player->Is3DLoaded()) return;
        auto lists = RE::ProcessLists::GetSingleton();
        if (!lists) return;

        const auto now = std::chrono::steady_clock::now();
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - g_start).count();
        const auto playerPos = player->GetPosition();

        // Pause and hitch tracking. A real pause leaves the world frozen, so the
        // samples are marked and the importer can cut that stretch out.
        bool paused = false;
        if (auto ui = RE::UI::GetSingleton()) paused = ui->GameIsPaused();
        std::string extra;
        if (paused != g_wasPaused) {
            g_wasPaused = paused;
            extra += std::format("{{\"ev\":\"pause\",\"t\":{},\"on\":{}}}\n", ms, paused ? 1 : 0);
        }
        if (g_prevMs >= 0) {
            const auto gap = ms - g_prevMs;
            if (gap > kHitchMs) {
                extra += std::format("{{\"ev\":\"hitch\",\"t\":{},\"gap\":{},\"paused\":{}}}\n", ms, gap, paused ? 1 : 0);
            }
            if (gap > g_worstGap) { g_worstGap = gap; g_worstGapAt = ms; }
        }
        g_prevMs = ms;
        if (ms / 60000 != (ms - 34) / 60000 && g_worstGap > 0) {
            spdlog::info("Worst sample gap in the last minute: {} ms at {} ms", g_worstGap, g_worstGapAt);
            g_worstGap = 0;
        }

        // On-screen reminder that a recording is running.
        if (now - g_lastNotice >= std::chrono::seconds(kNoticeSeconds)) {
            g_lastNotice = now;
            const auto secs = ms / 1000;
            RE::DebugNotification(std::format("Director: RECORDING {}:{:02}", secs / 60, secs % 60).c_str());
        }

        // Zones: tier 3 = full bones (green ring, marker rings, corridor, hostile/dragon upgrades),
        // tier 2 = bones at a lower rate (orange), tier 1 = position only (red).
        const Settings cfg = g_cfg;
        std::vector<Marker> markers;
        {
            std::lock_guard ml(g_markerMutex);
            markers = g_markers;
        }
        const float gU = cfg.greenM * kUnitsPerMeter, oU = cfg.orangeM * kUnitsPerMeter, rU = cfg.redM * kUnitsPerMeter;
        const float yU = cfg.yellowM * kUnitsPerMeter, cU = cfg.corridorM * kUnitsPerMeter;
        struct Entry { float d; RE::Actor* a; int tier; };
        std::vector<Entry> entries;
        entries.push_back({ 0.0f, player, 3 });
        for (auto& handle : lists->highActorHandles) {
            auto ptr = handle.get();
            RE::Actor* a = ptr.get();
            if (!a || a == player || !a->Is3DLoaded() || a->IsDisabled()) continue;
            const auto ap = a->GetPosition();
            const float d = ap.GetDistance(playerPos);
            int tier = 0;
            if (d <= gU) tier = 3;
            else if (d <= oU) tier = 2;
            else if (d <= rU) tier = 1;
            for (auto& m : markers) {
                const float dx = ap.x - m.x, dy = ap.y - m.y, dz = ap.z - m.z;
                if (std::sqrt(dx * dx + dy * dy + dz * dz) <= yU) tier = 3;
                else if (DistToSegment2D(ap.x, ap.y, playerPos.x, playerPos.y, m.x, m.y) <= cU) tier = 3;
            }
            if (tier < 3 && d <= rU * 1.5f) {
                if (cfg.autoDragon) {
                    auto it = g_isDragon.find(a->GetFormID());
                    if (it == g_isDragon.end()) it = g_isDragon.emplace(a->GetFormID(), a->HasKeywordString("ActorTypeDragon")).first;
                    if (it->second) tier = 3;
                }
                if (tier < 3 && cfg.autoHostile && !a->IsDead() && a->IsInCombat() && a->IsHostileToActor(player))
                    tier = (d <= oU) ? 3 : std::max(tier, 2);
            }
            if (tier > 0) entries.push_back({ d, a, tier });
        }

        for (auto& e : entries) if (e.tier < 3 && IsSceneActor(e.a->GetFormID())) e.tier = 3;
        // Listen to animation events of the actors we record in detail.
        for (auto& e : entries) {
            if (e.tier >= 3) RegisterGraphSink(e.a);
        }

        // One line the first time an actor is seen: base form, race, whether it is the player.
        for (auto& e : entries) {
            if (g_seenActors.insert(e.a->GetFormID()).second) {
                auto base = e.a->GetActorBase();
                auto race = e.a->GetRace();
                extra += std::format("{{\"ev\":\"actor\",\"t\":{},\"id\":{},\"base\":{},\"bq\":\"{}\",\"n\":\"{}\",\"race\":\"{}\",\"pc\":{},\"dead\":{}}}\n",
                                     ms, e.a->GetFormID(), base ? base->GetFormID() : 0, Escape(Qualified(base).c_str()), Escape(e.a->GetName()),
                                     Escape(race && race->GetName() ? race->GetName() : ""), e.a == player ? 1 : 0,
                                     e.a->IsDead() ? 1 : 0);
                extra += LookLine(e.a, ms);
            }
        }
        {   // equipment changed since the last look line: write a fresh one
            std::vector<std::uint32_t> dirty;
            { std::lock_guard<std::mutex> lk(g_lookMx); if (!g_lookDirty.empty()) { dirty.assign(g_lookDirty.begin(), g_lookDirty.end()); g_lookDirty.clear(); } }
            for (auto id : dirty)
                for (auto& e : entries) if (e.a->GetFormID() == id) { extra += LookLine(e.a, ms); break; }
        }

        if (ms - g_lastAttMs >= 4000) {   // attached parts changed without an equip event (a script showed or scaled a node)?
            g_lastAttMs = ms;
            for (auto& e : entries) {
                auto it = g_attSig.find(e.a->GetFormID());
                if (it != g_attSig.end() && AttList(e.a) != it->second) extra += LookLine(e.a, ms);
            }
        }

        // Environment: game hour, weather, cell. Twice a second, so sleeping and waiting can be replayed.
        if (ms - g_lastEnvMs >= 500) {
            g_lastEnvMs = ms;
            float hour = 0.0f;
            if (auto cal = RE::Calendar::GetSingleton()) hour = cal->GetHour();
            std::uint32_t wx = 0;
            float wxPct = 0.0f;
            if (auto sky = RE::Sky::GetSingleton()) {
                if (sky->currentWeather) wx = sky->currentWeather->GetFormID();
                wxPct = sky->currentWeatherPct;
            }
            auto cell = player->GetParentCell();
            const std::uint32_t cellId = cell ? cell->GetFormID() : 0;
            if (cellId != g_lastPlaceCell) {   // where the scene happens: written at the start and whenever the cell changes
                g_lastPlaceCell = cellId;
                {   // a real zone change (door, new worldspace): write every actor's look again so the Editor knows what they wear here
                    static std::uint32_t lastWs = 0xFFFFFFFF; static int lastInt = -1;
                    auto ws0 = player->GetWorldspace();
                    const std::uint32_t wsId = ws0 ? ws0->GetFormID() : 0; const int isInt = (cell && cell->IsInteriorCell()) ? 1 : 0;
                    if (wsId != lastWs || isInt != lastInt || isInt) g_seenActors.clear();
                    lastWs = wsId; lastInt = isInt;
                }
                auto ws = player->GetWorldspace();
                auto p = player->GetPosition();
                extra += std::format("{{\"ev\":\"place\",\"t\":{},\"cell\":{},\"cq\":\"{}\",\"cn\":\"{}\",\"int\":{},\"ws\":{},\"wq\":\"{}\",\"wn\":\"{}\",\"ce\":\"{}\",\"we\":\"{}\",\"x\":{:.1f},\"y\":{:.1f},\"z\":{:.1f}}}\n",
                                     ms, cellId, Escape(Qualified(cell).c_str()), Escape(cell && cell->GetName() ? cell->GetName() : ""),
                                     (cell && cell->IsInteriorCell()) ? 1 : 0, ws ? ws->GetFormID() : 0, Escape(Qualified(ws).c_str()),
                                     Escape(ws && ws->GetName() ? ws->GetName() : ""), Escape(cell && cell->GetFormEditorID() ? cell->GetFormEditorID() : ""),
                                     Escape(ws && ws->GetFormEditorID() ? ws->GetFormEditorID() : ""), p.x, p.y, p.z);
            }
            extra += std::format("{{\"ev\":\"env\",\"t\":{},\"hour\":{:.4f},\"wx\":{},\"wxp\":{:.3f},\"cell\":{},\"int\":{}}}\n", ms,
                                 hour, wx, wxPct, cell ? cell->GetFormID() : 0, (cell && cell->IsInteriorCell()) ? 1 : 0);
        }

        // Pick who gets bones this sample.
        std::vector<RE::Actor*> boneActors;
        {
            const bool tier3Turn = (g_samples % kBoneEvery) == 0;
            const bool tier2Turn = (g_samples % (kBoneEvery * 2)) == 0;
            auto sorted = entries;
            std::sort(sorted.begin(), sorted.end(), [](const Entry& l, const Entry& r) {
                if (l.tier != r.tier) return l.tier > r.tier;
                return l.d < r.d;
            });
            for (auto& e : sorted) {
                if (boneActors.size() >= std::size_t(cfg.maxBoneActors)) break;
                const bool inScene = cfg.sceneFullRate && IsSceneActor(e.a->GetFormID());
                if ((e.tier == 3 && (tier3Turn || inScene)) || (e.tier == 2 && tier2Turn)) boneActors.push_back(e.a);
            }
        }
        const auto budgetStart = std::chrono::steady_clock::now();

        std::string skeletonLines;
        std::string camField;
        if (auto pc = RE::PlayerCamera::GetSingleton(); pc && pc->cameraRoot) {
            const auto& wt = pc->cameraRoot->world;
            float q[4];
            MatrixToQuat(wt.rotate, q);
            camField = std::format("\"fp\":{},", pc->IsInFirstPerson() ? 1 : 0) + std::format("\"cam\":[{:.1f},{:.1f},{:.1f},{:.4f},{:.4f},{:.4f},{:.4f}],", wt.translate.x, wt.translate.y,
                                   wt.translate.z, q[0], q[1], q[2], q[3]);
        }
        std::string line = std::format("{{\"t\":{},{}{}\"actors\":[", ms, paused ? "\"pz\":1," : "", camField);
        bool first = true;
        for (auto& entry : entries) {
            RE::Actor* a = entry.a;
            const auto p = a->GetPosition();
            {
                // Snap detection: a sudden jump in position, facing or scale.
                const float az = a->GetAngleZ();
                const float sc = a->GetScale();
                auto it = g_lastPose.find(a->GetFormID());
                if (it != g_lastPose.end()) {
                    const auto& o = it->second;
                    const float dx = p.x - o.x, dy = p.y - o.y, dz = p.z - o.z;
                    const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
                    float dr = std::fabs(az - o.az);
                    if (dr > 3.14159265f) dr = 6.2831853f - dr;
                    const bool dsc = std::fabs(sc - o.sc) > 0.01f;
                    if (dist > kSnapDist || dr > kSnapRot || dsc) {
                        extra += std::format("{{\"ev\":\"snap\",\"t\":{},\"id\":{},\"d\":{:.1f},\"r\":{:.3f},\"sc\":{:.3f},\"sc0\":{:.3f}}}\n",
                                             ms, a->GetFormID(), dist, dr, sc, o.sc);
                    }
                }
                g_lastPose[a->GetFormID()] = { p.x, p.y, p.z, az, sc };
            }
            if (!first) line += ",";
            first = false;
            line += std::format(
                "{{\"id\":{},\"n\":\"{}\",\"x\":{:.2f},\"y\":{:.2f},\"z\":{:.2f},\"ax\":{:.4f},\"ay\":{:.4f},\"az\":{:.4f},\"sc\":{:.3f}",
                a->GetFormID(), Escape(a->GetName()), p.x, p.y, p.z, a->GetAngleX(), a->GetAngleY(), a->GetAngleZ(),
                a->GetScale());
            if (entry.tier < 3) line += std::format(",\"tr\":{}", entry.tier);
            if (a->IsInKillMove()) line += ",\"km\":1";
            if (a->IsInRagdollState() || a->IsDead()) {
                // Ragdoll: the actor position does not move, so record the body's centre of mass instead.
                if (auto n3d = a->Get3D()) {
                    if (auto com = n3d->GetObjectByName(RE::BSFixedString("NPC COM [COM ]"))) {
                        float q[4];
                        MatrixToQuat(com->world.rotate, q);
                        line += std::format(",\"rd\":{},\"cm\":[{:.1f},{:.1f},{:.1f},{:.4f},{:.4f},{:.4f},{:.4f}]",
                                            a->IsInRagdollState() ? 1 : 0, com->world.translate.x, com->world.translate.y,
                                            com->world.translate.z, q[0], q[1], q[2], q[3]);
                    }
                }
            }

            if (std::chrono::steady_clock::now() - budgetStart < std::chrono::milliseconds(14) && std::find(boneActors.begin(), boneActors.end(), a) != boneActors.end() && !DeadBonesUnchanged(a, static_cast<std::int64_t>(ms))) {
                std::vector<std::string> names;
                std::string data;
                std::vector<int> parents;
                if (BuildBones(a, names, data, parents)) {
                    auto& known = g_skeletons[a->GetFormID()];
                    if (known != names) {
                        known = names;
                        skeletonLines += std::format("{{\"skeleton\":{{\"id\":{},\"bones\":[", a->GetFormID());
                        for (std::size_t i = 0; i < names.size(); ++i) {
                            if (i) skeletonLines += ",";
                            skeletonLines += std::format("\"{}\"", Escape(names[i].c_str()));
                        }
                        skeletonLines += "],\"parents\":[";
                        for (std::size_t i = 0; i < parents.size(); ++i) {
                            if (i) skeletonLines += ",";
                            skeletonLines += std::to_string(parents[i]);
                        }
                        skeletonLines += "]}}\n";
                    }
                    line += ",\"b\":" + data;
                }
                auto face = BuildFace(a);
                if (!face.empty()) {
                    line += ",\"f\":" + face;
                    auto& logged = g_faceLogged[a->GetFormID()];
                    if (!logged) {
                        logged = true;
                        spdlog::info("Face data for {} ({:08X}): {}", a->GetName() ? a->GetName() : "?",
                                     a->GetFormID(), face);
                    }
                }
            }
            line += "}";
        }
        line += "]}\n";
        g_out.AddText(skeletonLines);
        extra += RecordProps(ms, player);
        g_out.AddText(extra);
        g_out.AddText(line);   // the writer saves a finished block every ~10 s, so a crash loses at most that much
        ++g_samples;
    }

    void StopRecording();
    void StartRecording(bool continued);

    // ---------------------------------------------------------------- events
    std::int64_t NowMs() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - g_start).count();
    }

    void WriteEventLine(const std::string& s) {
        std::lock_guard lock(g_mutex);
        if (!g_recording.load() || !g_out.IsOpen()) return;
        g_out.AddText(s);
    }

    // Equip and unequip events, for every actor.
    class EquipSink : public RE::BSTEventSink<RE::TESEquipEvent> {
    public:
        static EquipSink* Get() {
            static EquipSink instance;
            return &instance;
        }
        RE::BSEventNotifyControl ProcessEvent(const RE::TESEquipEvent* e,
                                              RE::BSTEventSource<RE::TESEquipEvent>*) override {
            if (!e || !g_recording.load()) return RE::BSEventNotifyControl::kContinue;
            auto actor = e->actor.get();
            if (!actor) return RE::BSEventNotifyControl::kContinue;
            const char* itemName = "";
            if (auto form = RE::TESForm::LookupByID(e->baseObject)) {
                if (auto n = form->GetName()) itemName = n;
            }
            { std::lock_guard<std::mutex> lk(g_lookMx); g_lookDirty.insert(actor->GetFormID()); }
            WriteEventLine(std::format("{{\"ev\":\"equip\",\"t\":{},\"actor\":{},\"item\":{},\"name\":\"{}\",\"on\":{}}}\n",
                                       NowMs(), actor->GetFormID(), e->baseObject, Escape(itemName),
                                       e->equipped ? 1 : 0));
            return RE::BSEventNotifyControl::kContinue;
        }
    };


    // ---------------------------------------------------------------- build 12 sinks
    std::unordered_map<std::uint32_t, std::chrono::steady_clock::time_point> g_graphRegistered;
    std::atomic<int> g_graphBudget{ 400 };
    std::atomic<std::int64_t> g_graphWindow{ 0 };

    // Animation graph events: names such as SoundPlay.xxx or custom markers from animation files.
    class GraphSink : public RE::BSTEventSink<RE::BSAnimationGraphEvent> {
    public:
        static GraphSink* Get() {
            static GraphSink instance;
            return &instance;
        }
        RE::BSEventNotifyControl ProcessEvent(const RE::BSAnimationGraphEvent* e,
                                              RE::BSTEventSource<RE::BSAnimationGraphEvent>*) override {
            if (!e || !g_recording.load() || !e->holder) return RE::BSEventNotifyControl::kContinue;
            const char* tag = e->tag.c_str();
            if (!tag || !*tag) return RE::BSEventNotifyControl::kContinue;
            std::string_view tv(tag);
            static constexpr std::string_view noisy[] = { "Foot", "move", "turn", "idleChat", "SoundPlay.NPCHumanFoot",
                                                          "SoundPlay.NPCHumanWalk", "SoundPlay.NPCHumanRun" };
            for (auto n : noisy) {
                if (tv.starts_with(n)) return RE::BSEventNotifyControl::kContinue;
            }
            // At most about 400 events per second so a chatty mod cannot flood the file.
            const auto sec = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
            if (g_graphWindow.exchange(sec) != sec) g_graphBudget.store(400);
            if (g_graphBudget.fetch_sub(1) <= 0) return RE::BSEventNotifyControl::kContinue;
            const char* payload = e->payload.c_str();
            WriteEventLine(std::format("{{\"ev\":\"gfx\",\"t\":{},\"id\":{},\"tag\":\"{}\",\"p\":\"{}\"}}\n",
                                       NowMs(), e->holder->GetFormID(), Escape(tag), Escape(payload ? payload : "")));
            return RE::BSEventNotifyControl::kContinue;
        }
    };

    void RegisterGraphSink(RE::Actor* a) {
        if (!a) return;
        const auto now = std::chrono::steady_clock::now();
        auto& last = g_graphRegistered[a->GetFormID()];
        if (last.time_since_epoch().count() != 0 && now - last < std::chrono::seconds(10)) return;
        last = now;
        a->AddAnimationGraphEventSink(GraphSink::Get());
    }

    // Spells cast and magic effects applied (effects layer).
    class SpellSink : public RE::BSTEventSink<RE::TESSpellCastEvent> {
    public:
        static SpellSink* Get() {
            static SpellSink instance;
            return &instance;
        }
        RE::BSEventNotifyControl ProcessEvent(const RE::TESSpellCastEvent* e,
                                              RE::BSTEventSource<RE::TESSpellCastEvent>*) override {
            if (!e || !g_recording.load() || !e->object) return RE::BSEventNotifyControl::kContinue;
            const char* nm = "";
            if (auto form = RE::TESForm::LookupByID(e->spell)) {
                if (auto n = form->GetName()) nm = n;
            }
            WriteEventLine(std::format("{{\"ev\":\"cast\",\"t\":{},\"id\":{},\"spell\":{},\"name\":\"{}\"}}\n",
                                       NowMs(), e->object->GetFormID(), e->spell, Escape(nm)));
            return RE::BSEventNotifyControl::kContinue;
        }
    };

    class EffectSink : public RE::BSTEventSink<RE::TESMagicEffectApplyEvent> {
    public:
        static EffectSink* Get() {
            static EffectSink instance;
            return &instance;
        }
        RE::BSEventNotifyControl ProcessEvent(const RE::TESMagicEffectApplyEvent* e,
                                              RE::BSTEventSource<RE::TESMagicEffectApplyEvent>*) override {
            if (!e || !g_recording.load()) return RE::BSEventNotifyControl::kContinue;
            {
                // Mods re-apply the same effect many times a second as bookkeeping: keep one per 2 seconds.
                static std::unordered_map<std::uint64_t, std::int64_t> lastSeen;
                const std::uint64_t key = (std::uint64_t(e->target ? e->target->GetFormID() : 0) << 32) | e->magicEffect;
                const auto nowMs = NowMs();
                auto it = lastSeen.find(key);
                if (it != lastSeen.end() && nowMs >= it->second && nowMs - it->second < 2000) return RE::BSEventNotifyControl::kContinue;
                if (lastSeen.size() > 4000 || nowMs < 1000) lastSeen.clear();
                lastSeen[key] = nowMs;
            }
            const char* nm = "";
            if (auto form = RE::TESForm::LookupByID(e->magicEffect)) {
                if (auto n = form->GetName()) nm = n;
            }
            WriteEventLine(std::format("{{\"ev\":\"effect\",\"t\":{},\"target\":{},\"caster\":{},\"effect\":{},\"name\":\"{}\"}}\n",
                                       NowMs(), e->target ? e->target->GetFormID() : 0, e->caster ? e->caster->GetFormID() : 0,
                                       e->magicEffect, Escape(nm)));
            return RE::BSEventNotifyControl::kContinue;
        }
    };

    // Reads the SexLab scene (animation name, stage number) from the thread's script.
    // SexLab sends the thread controller as the sender of its mod events.
    // Best effort: if anything is missing it logs a short note and carries on.

    // ---------------------------------------------------------------- skin shader inspection (shiny body hunt)
    void WalkGeometry(RE::NiAVObject* o, std::vector<RE::BSGeometry*>& out, int depth = 0) {
        if (!o || depth > 24 || out.size() > 400) return;
        if (auto g = o->AsGeometry()) {
            out.push_back(g);
            return;
        }
        if (auto n = o->AsNode()) {
            for (auto& c : n->GetChildren()) WalkGeometry(c.get(), out, depth + 1);
        }
    }

    bool NameHas(const std::string& hay, const char* needle) {
        std::string a = hay, b = needle;
        for (auto& c : a) c = (char)std::tolower((unsigned char)c);
        for (auto& c : b) c = (char)std::tolower((unsigned char)c);
        return a.find(b) != std::string::npos;
    }

    // Body skin = a geometry that is not clothing: its diffuse texture is under actors\character, or it is called Body.
    // Overlays (RaceMenu [Ovl] slots, SlaveTats) are left alone, because they are the part that is meant to shine.
    bool IsBodySkinGeometry(const std::string& name, const std::string& diffuse) {
        if (NameHas(name, "[ovl") || NameHas(name, "slavetat") || NameHas(diffuse, "overlays") || NameHas(diffuse, "slavetats")) return false;
        if (NameHas(diffuse, "actors\\character\\")) return !NameHas(diffuse, "facegen") && !NameHas(name, "head") && !NameHas(name, "brow") && !NameHas(name, "eye") && !NameHas(name, "hair") && !NameHas(name, "mouth") && !NameHas(name, "teeth");
        return NameHas(name, "body");
    }

    struct ShaderInfo {
        bool ok = false;
        RE::BSLightingShaderProperty* prop = nullptr;
        RE::BSLightingShaderMaterialBase* mat = nullptr;
        std::string diffuse, normal, spec;
    };
    ShaderInfo ReadShader(RE::BSGeometry* g) {
        ShaderInfo si;
        auto* np = g->GetGeometryRuntimeData().properties[RE::BSGeometry::States::kEffect].get();
        if (!np) return si;
        auto* sp = static_cast<RE::BSShaderProperty*>(np);
        if (!sp->material) return si;
        if (sp->GetMaterialType() != RE::BSShaderMaterial::Type::kLighting) return si;
        si.prop = static_cast<RE::BSLightingShaderProperty*>(sp);
        si.mat = static_cast<RE::BSLightingShaderMaterialBase*>(sp->material);
        if (auto ts = si.mat->textureSet.get()) {
            const char* d = ts->GetTexturePath(RE::BSTextureSet::Textures::kDiffuse);
            const char* n = ts->GetTexturePath(RE::BSTextureSet::Textures::kNormal);
            const char* sp2 = ts->GetTexturePath(RE::BSTextureSet::Textures::kSpecular);
            if (d) si.diffuse = d;
            if (n) si.normal = n;
            if (sp2) si.spec = sp2;
        }
        si.ok = true;
        return si;
    }

    // Writes one text report (SKSE\DirectorModeRecordings\SkinDumps) and, while recording, one "skin" event.
    // Debug: list what an actor is wearing, slot by slot (no inventory search). Target = player, or the actor under the crosshair.
    void DumpEquipment(bool crosshair) {
        auto player = RE::PlayerCharacter::GetSingleton();
        if (!player) return;
        RE::Actor* who = player;
        if (crosshair) {
            if (auto cp = RE::CrosshairPickData::GetSingleton()) {
                auto r = cp->target.get();
                if (r) if (auto* ac = r->As<RE::Actor>()) who = ac;
            }
        }
        std::string out;
        const auto tt = std::time(nullptr);
        char tb[32]; std::strftime(tb, sizeof tb, "%Y-%m-%d %H:%M:%S", std::localtime(&tt));
        const char* nm = who->GetName();
        out += std::format("=== Equipment report {} - {} ({:08X}) ===\n", tb, nm ? nm : "?", who->GetFormID());
        int n = 0;
        auto inv = who->GetInventory([](RE::TESBoundObject& o) { return o.IsArmor() || o.IsWeapon() || o.IsAmmo(); });
        for (auto& kv : inv) {
            if (!kv.first || !kv.second.second || !kv.second.second->IsWorn()) continue;
            auto* o = kv.first;
            const char* on = o->GetName();
            std::string slots;
            if (auto* arm = o->As<RE::TESObjectARMO>()) {
                const std::uint32_t m = static_cast<std::uint32_t>(arm->GetSlotMask());
                for (int bit = 0; bit < 32; bit++) if (m & (1u << bit)) slots += std::to_string(bit + 30) + " ";
            } else slots = o->IsWeapon() ? "weapon " : "ammo ";
            out += std::format("slot {}: {} | {} | {:08X}\n", slots, on && *on ? on : "(no name)", Qualified(o), o->GetFormID());
            n++;
        }
        out += std::format("{} equipped items\n\n", n);
        spdlog::info("{}", out);
        auto base = SkseDir();
        if (!base.empty()) {
            auto dir = base / "DirectorModeRecordings" / "EquipmentReports";
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            std::ofstream f(dir / "equipment_report.txt", std::ios::out | std::ios::app);
            f << out;
        }
        RE::DebugNotification(std::format("Director: equipment report written ({} items)", n).c_str());
    }
    void DumpSkin(const char* why) {
        auto player = RE::PlayerCharacter::GetSingleton();
        if (!player || !player->Is3DLoaded()) return;
        std::vector<RE::Actor*> who{ player };
        // a control: the nearest other actor
        float best = 1e12f;
        RE::Actor* ctl = nullptr;
        if (auto lists = RE::ProcessLists::GetSingleton()) {
            for (auto& h : lists->highActorHandles) {
                auto ptr = h.get();
                RE::Actor* a = ptr.get();
                if (!a || a == player || !a->Is3DLoaded() || a->IsDead()) continue;
                const float d = a->GetPosition().GetDistance(player->GetPosition());
                if (d < best) { best = d; ctl = a; }
            }
        }
        if (ctl) who.push_back(ctl);
        auto base = SkseDir();
        std::ofstream txt;
        if (!base.empty()) {
            auto dir = base / "DirectorModeRecordings" / "SkinDumps";
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            txt.open(dir / "skin_dump.txt", std::ios::out | std::ios::app);
        }
        const auto tt = std::time(nullptr);
        char stamp[32];
        std::tm tmv{};
        localtime_s(&tmv, &tt);
        std::strftime(stamp, sizeof stamp, "%H:%M:%S", &tmv);
        for (auto* a : who) {
            std::vector<RE::BSGeometry*> geos;
            WalkGeometry(a->Get3D(), geos);
            if (txt.is_open()) txt << "\n=== " << stamp << "  " << why << "  " << (a == player ? "PLAYER" : "CONTROL") << " " << (a->GetName() ? a->GetName() : "?")
                                   << " (" << std::format("{:08X}", a->GetFormID()) << ") ===\n";
            std::string geo;
            for (auto* g : geos) {
                auto si = ReadShader(g);
                if (!si.ok) continue;
                const std::string gname = g->name.c_str() ? g->name.c_str() : "";
                const auto flags = static_cast<std::uint64_t>(si.prop->flags.get());
                const bool body = IsBodySkinGeometry(gname, si.diffuse);
                if (txt.is_open()) {
                    txt << std::format("  {:<28} flags={:016X} feat={} gloss={:.2f} specStr={:.3f} specRGB=({:.2f},{:.2f},{:.2f}) rim={:.2f} {}\n",
                                       gname, flags, (int)si.mat->GetFeature(), si.mat->specularPower, si.mat->specularColorScale,
                                       si.mat->specularColor.red, si.mat->specularColor.green, si.mat->specularColor.blue,
                                       si.mat->rimLightPower, body ? "[body skin]" : "");
                    txt << "      diffuse: " << si.diffuse << "\n      normal : " << si.normal << "\n      spec   : " << si.spec << "\n";
                }
                if (a == player) {
                    if (!geo.empty()) geo += ",";
                    geo += std::format("{{\"n\":\"{}\",\"fl\":{},\"ft\":{},\"gl\":{:.2f},\"ss\":{:.3f},\"bs\":{},\"d\":\"{}\",\"nm\":\"{}\",\"sp\":\"{}\"}}",
                                       Escape(gname.c_str()), flags, (int)si.mat->GetFeature(), si.mat->specularPower,
                                       si.mat->specularColorScale, body ? 1 : 0, Escape(si.diffuse.c_str()), Escape(si.normal.c_str()),
                                       Escape(si.spec.c_str()));
                }
            }
            if (a == player && g_recording.load()) {
                WriteEventLine(std::format("{{\"ev\":\"skin\",\"t\":{},\"id\":{},\"why\":\"{}\",\"geo\":[{}]}}\n", NowMs(), a->GetFormID(), why, geo));
            }
        }
        spdlog::info("Skin dump ({}) written", why);
    }

    // Test fix: limit the shine of the player's own body skin. Runs on the game thread, twice a second.
    void ApplySkinFlatten() {
        if (!g_cfg.skinFlat && !g_cfg.skinSpecOff) return;
        auto player = RE::PlayerCharacter::GetSingleton();
        if (!player || !player->Is3DLoaded()) return;
        std::vector<RE::BSGeometry*> geos;
        WalkGeometry(player->Get3D(), geos);
        for (auto* g : geos) {
            auto si = ReadShader(g);
            if (!si.ok) continue;
            const std::string gname = g->name.c_str() ? g->name.c_str() : "";
            if (!IsBodySkinGeometry(gname, si.diffuse)) continue;
            if (g_cfg.skinFlat && !(g_cfg.skinOnlyNoSpec && !si.spec.empty())) {
                if (si.mat->specularColorScale > g_cfg.skinCapSpec) si.mat->specularColorScale = g_cfg.skinCapSpec;
                if (si.mat->specularPower > g_cfg.skinCapGloss) si.mat->specularPower = g_cfg.skinCapGloss;
            }
            if (g_cfg.skinSpecOff) si.prop->flags.reset(RE::BSShaderProperty::EShaderPropertyFlag::kSpecular);
        }
    }
    // While recording: notice the moment the player's body shader changes and say so in the recording.
    std::string g_lastBodySig;
    std::int64_t g_lastBodyDump = 0;
    void SkinWatch() {
        if (!g_recording.load()) { g_lastBodySig.clear(); return; }
        auto player = RE::PlayerCharacter::GetSingleton();
        if (!player || !player->Is3DLoaded()) return;
        std::vector<RE::BSGeometry*> geos;
        WalkGeometry(player->Get3D(), geos);
        std::string sig;
        for (auto* g : geos) {
            auto si = ReadShader(g);
            if (!si.ok) continue;
            const std::string gname = g->name.c_str() ? g->name.c_str() : "";
            if (!IsBodySkinGeometry(gname, si.diffuse)) continue;
            sig += std::format("{}:{:.0f}:{:.1f}:{};", gname, si.mat->specularPower, si.mat->specularColorScale, si.spec.empty() ? "nomap" : "map");
        }
        if (sig.empty() || sig == g_lastBodySig) return;
        const bool first = g_lastBodySig.empty();
        g_lastBodySig = sig;
        if (first) return;
        WriteEventLine(std::format("{{\"ev\":\"skinchange\",\"t\":{},\"sig\":\"{}\"}}\n", NowMs(), Escape(sig.c_str())));
        const auto now = (std::int64_t)NowMs();
        if (now - g_lastBodyDump > 8000) { g_lastBodyDump = now; DumpSkin("body shader changed"); }
    }

    // Practical Defeat watcher (build 37). Practical Defeat sometimes leaves the player defeated while its handler quest never starts or
    // never moves on, or leaves the surrender flag set. This notices that, logs it, writes it into the recording, and can run the same
    // console commands a person would type: first "set PD_Surrendered to 0" and "StopCombat", then stopquest / resetquest / startquest.
    struct PdState {
        bool lookedUp = false, haveQuest = false, haveGlobal = false;
        RE::TESQuest* quest = nullptr;
        RE::TESQuest* loop = nullptr;
        RE::TESGlobal* surr = nullptr;
        std::int64_t stuckSince = 0;   // steady-clock ms when a stuck state first held, 0 when not stuck
        int stuckKind = 0;             // 1 defeated and handler idle, 2 handler stalled early, 3 stale surrender flag
        int fixStep = 0;               // 0 nothing done yet, 1 flag cleared, 2 stopquest, 3 resetquest, 4 startquest (finished), -1 auto-fix off
        std::int64_t lastStepMs = 0;
        int lastStage = -2;
        std::int64_t stageSince = 0;
        std::string lastSig;
        int fixesInWindow = 0;
        std::int64_t windowStart = 0;
    } g_pd;
    std::int64_t SteadyMs() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    void PdConsole(const char* cmd) {
        auto factory = RE::IFormFactory::GetConcreteFormFactoryByType<RE::Script>();
        auto script = factory ? factory->Create() : nullptr;
        if (!script) { spdlog::warn("Practical Defeat watcher: could not create a script object for: {}", cmd); return; }
        script->SetCommand(cmd);
        script->CompileAndRun(RE::PlayerCharacter::GetSingleton());
        delete script;
        spdlog::info("Practical Defeat watcher: ran console command: {}", cmd);
        WriteEventLine(std::format("{{\"ev\":\"pd\",\"t\":{},\"what\":\"cmd\",\"cmd\":\"{}\"}}\n", NowMs(), Escape(cmd)));
    }
    void PdRunStep(int step) {
        switch (step) {
            case 1: PdConsole("set PD_Surrendered to 0"); PdConsole("StopCombat"); break;
            case 2: PdConsole("stopquest PD_DefeatHandler"); break;
            case 3: PdConsole("resetquest PD_DefeatHandler"); break;
            case 4: PdConsole("startquest PD_DefeatHandler"); break;
            default: break;
        }
    }
    // The menu button: the whole sequence at once, two and a half seconds between steps.
    void PdForceFix() {
        std::thread([] {
            for (int step = 1; step <= 4; ++step) {
                SKSE::GetTaskInterface()->AddTask([step] { PdRunStep(step); });
                std::this_thread::sleep_for(std::chrono::milliseconds(2500));
            }
            SKSE::GetTaskInterface()->AddTask([] { Say("Director: Practical Defeat recovery commands finished"); });
        }).detach();
    }
    void PdWatch() {
        if (!g_cfg.pdWatch) return;
        auto player = RE::PlayerCharacter::GetSingleton();
        if (!player || !player->Is3DLoaded()) return;
        auto& st = g_pd;
        if (!st.lookedUp) {
            st.lookedUp = true;
            st.quest = RE::TESForm::LookupByEditorID<RE::TESQuest>("PD_DefeatHandler");
            st.loop = RE::TESForm::LookupByEditorID<RE::TESQuest>("PD_EventLoop");
            st.surr = RE::TESForm::LookupByEditorID<RE::TESGlobal>("PD_Surrendered");
            st.haveQuest = st.quest != nullptr;
            st.haveGlobal = st.surr != nullptr;
            spdlog::info("Practical Defeat watcher: PD_DefeatHandler quest {}, PD_EventLoop quest {}, PD_Surrendered global {}",
                         st.haveQuest ? "found" : "NOT found", st.loop ? "found" : "NOT found", st.haveGlobal ? "found" : "NOT found");
        }
        if (!st.haveQuest) return;   // Practical Defeat is not installed: nothing to watch
        const std::int64_t now = SteadyMs();
        auto as = player->AsActorState();
        const bool defeated = as && (as->IsBleedingOut() || as->IsUnconscious());
        const bool combat = player->IsInCombat();
        const bool running = st.quest->IsRunning();
        const int stage = (int)st.quest->GetCurrentStageID();
        const bool loopRunning = st.loop && st.loop->IsRunning();
        const float surr = st.surr ? st.surr->value : 0.0f;
        const bool scene = IsSceneActor(player->GetFormID());
        if (stage != st.lastStage) { st.lastStage = stage; st.stageSince = now; }
        const std::int64_t stageSecs = (now - st.stageSince) / 1000;
        const std::int64_t T = g_cfg.pdSeconds;

        int kind = 0;
        if (!combat && !scene) {
            if (defeated && !running) kind = 1;
            else if (defeated && running && stage <= 10 && !loopRunning && stageSecs >= 3 * T) kind = 2;
            else if (!defeated && surr > 0.5f && !running) kind = 3;
        }
        const std::string sig = std::format("def={} combat={} run={} stage={} loop={} surr={:.0f} scene={}", defeated ? 1 : 0, combat ? 1 : 0, running ? 1 : 0,
                                            stage, loopRunning ? 1 : 0, surr, scene ? 1 : 0);
        if (sig != st.lastSig) {   // every change of state is logged and written into the recording
            st.lastSig = sig;
            spdlog::info("Practical Defeat watcher: {}", sig);
            WriteEventLine(std::format("{{\"ev\":\"pd\",\"t\":{},\"what\":\"state\",\"def\":{},\"combat\":{},\"run\":{},\"stage\":{},\"loop\":{},\"surr\":{:.0f},\"scene\":{}}}\n",
                                       NowMs(), defeated ? 1 : 0, combat ? 1 : 0, running ? 1 : 0, stage, loopRunning ? 1 : 0, surr, scene ? 1 : 0));
        }
        if (kind == 0) {
            if (st.stuckSince) {
                spdlog::info("Practical Defeat watcher: state is normal again");
                WriteEventLine(std::format("{{\"ev\":\"pd\",\"t\":{},\"what\":\"clear\"}}\n", NowMs()));
            }
            st.stuckSince = 0; st.stuckKind = 0; st.fixStep = 0;
            return;
        }
        if (st.stuckSince == 0 || st.stuckKind != kind) {
            st.stuckSince = now; st.stuckKind = kind; st.fixStep = 0; st.lastStepMs = now;
            spdlog::info("Practical Defeat watcher: looks stuck (kind {}): {}", kind, sig);
            WriteEventLine(std::format("{{\"ev\":\"pd\",\"t\":{},\"what\":\"stuck\",\"kind\":{}}}\n", NowMs(), kind));
            return;
        }
        const std::int64_t stuckSecs = (now - st.stuckSince) / 1000;
        if (stuckSecs < T) return;
        if (!g_cfg.pdAuto) {
            if (st.fixStep == 0) {
                st.fixStep = -1;
                Say("Director: Practical Defeat looks stuck (auto-fix is off; the menu has a Run recovery now button)");
            }
            return;
        }
        if (st.fixStep < 0) st.fixStep = 0;
        if (now - st.windowStart > 600000) { st.windowStart = now; st.fixesInWindow = 0; }   // at most 3 recoveries in 10 minutes
        if (st.fixStep == 0) {
            if (st.fixesInWindow >= 3) return;
            st.fixesInWindow++;
            PdRunStep(1);
            st.fixStep = (kind == 3) ? 4 : 1;
            st.lastStepMs = now;
            Say("Director: Practical Defeat looked stuck: cleared the surrender flag and combat");
            return;
        }
        if (st.fixStep >= 4) return;
        const std::int64_t since = now - st.lastStepMs;
        if (st.fixStep == 1 && since >= 10000) {
            PdRunStep(2); st.fixStep = 2; st.lastStepMs = now;
            Say("Director: Practical Defeat still stuck: restarting its handler quest");
        } else if (st.fixStep == 2 && since >= 2000) {
            PdRunStep(3); st.fixStep = 3; st.lastStepMs = now;
        } else if (st.fixStep == 3 && since >= 2000) {
            PdRunStep(4); st.fixStep = 4; st.lastStepMs = now;
        }
    }
    std::atomic<bool> g_skinRun{ false };
    void SkinLoop() {
        while (g_skinRun.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            if (g_cfg.skinFlat || g_cfg.skinSpecOff) SKSE::GetTaskInterface()->AddTask([] { ApplySkinFlatten(); });
            static int tick = 0;
            ++tick;
            if (tick % 4 == 0) SKSE::GetTaskInterface()->AddTask([] { SkinWatch(); });
            if (tick % 2 == 0) SKSE::GetTaskInterface()->AddTask([] { PdWatch(); });
        }
    }

    // Combat: every hit and every death, so kill moves and arrow kills can be identified.
    class HitSink : public RE::BSTEventSink<RE::TESHitEvent> {
    public:
        static HitSink* Get() { static HitSink i; return &i; }
        RE::BSEventNotifyControl ProcessEvent(const RE::TESHitEvent* e, RE::BSTEventSource<RE::TESHitEvent>*) override {
            if (!e || !g_recording.load() || !e->target) return RE::BSEventNotifyControl::kContinue;
            std::string src;
            if (auto form = RE::TESForm::LookupByID(e->source)) { const char* n = form->GetName(); if (n) src = n; }
            WriteEventLine(std::format("{{\"ev\":\"hit\",\"t\":{},\"tgt\":{},\"atk\":{},\"src\":\"{}\",\"proj\":{},\"fl\":{}}}\n", NowMs(),
                                       e->target->GetFormID(), e->cause ? e->cause->GetFormID() : 0, Escape(src.c_str()), e->projectile,
                                       static_cast<int>(e->flags.get())));
            return RE::BSEventNotifyControl::kContinue;
        }
    };
    class DeathSink : public RE::BSTEventSink<RE::TESDeathEvent> {
    public:
        static DeathSink* Get() { static DeathSink i; return &i; }
        RE::BSEventNotifyControl ProcessEvent(const RE::TESDeathEvent* e, RE::BSTEventSource<RE::TESDeathEvent>*) override {
            if (!e || !g_recording.load() || !e->actorDying) return RE::BSEventNotifyControl::kContinue;
            WriteEventLine(std::format("{{\"ev\":\"death\",\"t\":{},\"id\":{},\"by\":{},\"dead\":{}}}\n", NowMs(), e->actorDying->GetFormID(),
                                       e->actorKiller ? e->actorKiller->GetFormID() : 0, e->dead ? 1 : 0));
            return RE::BSEventNotifyControl::kContinue;
        }
    };

    void LogSceneInfo(std::uint32_t formId, std::int64_t t, const std::string& onEvent, const std::string& threadId) {
        static int failures = 0;
        auto fail = [&](const char* why) {
            if (failures++ < 6) spdlog::info("Scene info for {:08X} unavailable: {}", formId, why);
        };
        if (!g_recording.load()) return;
        auto form = RE::TESForm::LookupByID(formId);
        if (!form) return fail("sender form not found");
        auto vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
        if (!vm) return fail("script system not available");
        auto policy = vm->GetObjectHandlePolicy();
        if (!policy) return fail("no handle policy");
        auto handle = policy->GetHandleForObject(form->GetFormType(), form);
        RE::BSTSmartPointer<RE::BSScript::Object> obj;
        for (auto cls : { "sslThreadController", "sslThreadModel" }) {
            if (vm->FindBoundObject(handle, cls, obj) && obj) break;
        }
        if (!obj) return fail("no SexLab thread script on the sender");

        std::string anim;
        int stage = -1;
        if (auto v = obj->GetProperty(RE::BSFixedString("Animation"))) {
            if (v->IsObject()) {
                auto ao = v->GetObject();
                if (ao) {
                    if (auto n = ao->GetProperty(RE::BSFixedString("Name"))) {
                        if (n->IsString()) anim = std::string(n->GetString());
                    }
                }
            }
        }
        if (auto s = obj->GetProperty(RE::BSFixedString("Stage"))) {
            if (s->IsInt()) stage = s->GetSInt();
        }
        if (anim.empty() && stage < 0) return fail("thread script found but animation and stage could not be read");

        // The actors taking part in this scene (SexLab keeps them in "Positions").
        std::string actors = "[";
        std::vector<int> slGender;
        if (auto p = obj->GetProperty(RE::BSFixedString("Positions"))) {
            if (p->IsArray()) {
                auto arr = p->GetArray();
                if (arr) {
                    bool first = true;
                    for (std::uint32_t i = 0; i < arr->size() && i < 10; ++i) {
                        auto& el = (*arr)[i];
                        if (!el.IsObject()) continue;
                        auto eo = el.GetObject();
                        if (!eo) continue;
                        const auto h = eo->handle;
                        auto f = policy->GetObjectForHandle(RE::FormType::ActorCharacter, h);
                        if (!f) continue;
                        if (!first) actors += ",";
                        first = false;
                        actors += std::to_string(f->GetFormID());
                        {
                            int sg = -99;  // SexLab's own idea of this actor's gender, if the alias script exposes it
                            if (auto gp = eo->GetProperty(RE::BSFixedString("Gender"))) { if (gp->IsInt()) sg = gp->GetSInt(); }
                            slGender.push_back(sg);
                        }
                    }
                }
            }
        }
        actors += "]";
        {
            std::vector<std::uint32_t> ids;
            std::size_t pos = 1;
            while (pos < actors.size()) {
                auto e2 = actors.find_first_of(",]", pos);
                if (e2 == std::string::npos) break;
                if (e2 > pos) { try { ids.push_back((std::uint32_t)std::stoul(actors.substr(pos, e2 - pos))); } catch (...) {} }
                pos = e2 + 1;
            }
            if (onEvent == "AnimationStart" || onEvent == "AnimationChange" || g_metaThreads.insert(threadId).second) {
                // Who is in the scene: base sex, SexLab's gender, race and mesh names (shows genital add-ons).
                std::string who = "[";
                for (std::size_t i = 0; i < ids.size(); ++i) {
                    if (i) who += ",";
                    auto* act = RE::TESForm::LookupByID<RE::Actor>(ids[i]);
                    if (!act) { who += std::format("{{\"id\":{}}}", ids[i]); continue; }
                    auto* nb = act->GetActorBase();
                    auto* rc = act->GetRace();
                    std::vector<RE::BSGeometry*> geos;
                    WalkGeometry(act->Get3D(), geos);
                    std::string gn = "[";
                    for (std::size_t k = 0; k < geos.size() && k < 40; ++k) {
                        if (k) gn += ",";
                        gn += std::format("\"{}\"", Escape(geos[k]->name.c_str()));
                    }
                    gn += "]";
                    who += std::format("{{\"id\":{},\"sex\":{},\"base\":{},\"race\":\"{}\",\"sl\":{},\"geo\":{}}}", ids[i],
                                       nb ? static_cast<int>(nb->GetSex()) : -2, nb ? nb->GetFormID() : 0u,
                                       Escape(rc && rc->GetName() ? rc->GetName() : ""), i < slGender.size() ? slGender[i] : -99, gn);
                }
                who += "]";
                WriteEventLine(std::format("{{\"ev\":\"scenemeta\",\"t\":{},\"thread\":\"{}\",\"on\":\"{}\",\"who\":{}}}\n", t,
                                           Escape(threadId.c_str()), Escape(onEvent.c_str()), who));
            }
            std::lock_guard l(g_sceneMutex);
            g_sceneByThread[threadId] = ids;
        }
        WriteEventLine(std::format("{{\"ev\":\"scene\",\"t\":{},\"on\":\"{}\",\"thread\":\"{}\",\"anim\":\"{}\",\"stage\":{},\"actors\":{}}}\n",
                                   t, Escape(onEvent.c_str()), Escape(threadId.c_str()), Escape(anim.c_str()), stage, actors));
    }

    // Every mod event (SexLab sends its scene start, stage, orgasm and end this way).
    class ModEventSink : public RE::BSTEventSink<SKSE::ModCallbackEvent> {
    public:
        static ModEventSink* Get() {
            static ModEventSink instance;
            return &instance;
        }
        RE::BSEventNotifyControl ProcessEvent(const SKSE::ModCallbackEvent* e,
                                              RE::BSTEventSource<SKSE::ModCallbackEvent>*) override {
            if (!e || !g_recording.load()) return RE::BSEventNotifyControl::kContinue;
            const char* name = e->eventName.c_str();
            const char* str = e->strArg.c_str();
            if (!name || !*name) return RE::BSEventNotifyControl::kContinue;
            // Chatty HUD and widget events that carry nothing useful for a scene.
            static constexpr std::string_view kIgnored[] = { "SKIWF_hudModeChanged", "_SH_UpdateWidget",
                                                              "SKICP_configManagerReady" };
            for (auto ig : kIgnored) {
                if (ig == name) return RE::BSEventNotifyControl::kContinue;
            }
            const std::uint32_t sender = e->sender ? e->sender->GetFormID() : 0;
            // On scene events, also look up which animation and stage SexLab is on.
            if (sender != 0 && (std::string_view(name) == "AnimationStart" || std::string_view(name) == "StageStart" ||
                                std::string_view(name) == "AnimationChange")) {
                const auto when = NowMs();
                SKSE::GetTaskInterface()->AddTask([sender, when, evName = std::string(name), thread = std::string(str ? str : "")] {
                    LogSceneInfo(sender, when, evName, thread);
                });
            }
            if (std::string_view(name) == "AnimationEnd") {
                std::lock_guard l(g_sceneMutex);
                g_sceneByThread.erase(std::string(str ? str : ""));
            }
            if (g_cfg.skinAuto && sender != 0 && (std::string_view(name) == "AnimationStart" || std::string_view(name) == "AnimationEnd")) {
                const std::string why = std::string(name) == "AnimationStart" ? "scene start" : "scene end";
                SKSE::GetTaskInterface()->AddTask([why] { DumpSkin(why.c_str()); });
            }
            WriteEventLine(std::format("{{\"ev\":\"mod\",\"t\":{},\"name\":\"{}\",\"s\":\"{}\",\"n\":{:.3f},\"from\":{}}}\n",
                                       NowMs(), Escape(name), Escape(str), e->numArg, sender));
            return RE::BSEventNotifyControl::kContinue;
        }
    };

    // ---------------------------------------------------------------- naming
    // Renames the last finished recording. Returns a message for the console.
    std::string RenameLast(const std::string& rawName) {
        auto name = Sanitize(rawName);
        if (g_lastDir.empty()) return "No finished recording to rename yet.";
        const auto oldStem = StemFor(g_lastBaseStamp, g_lastPrefix, g_lastName);
        const auto newStem = StemFor(g_lastBaseStamp, g_lastPrefix, name);
        auto newDir = g_lastDir.parent_path() / newStem;
        std::error_code ec;
        if (!std::filesystem::exists(g_lastDir, ec)) return "The recording folder is gone: " + g_lastDir.filename().string();
        if (newDir != g_lastDir && std::filesystem::exists(newDir, ec)) return "A folder with that name already exists: " + newStem;
        // rename the files inside first (parts and log start with the recording name), then the folder
        std::vector<std::filesystem::path> inside;
        for (auto& e : std::filesystem::directory_iterator(g_lastDir, ec)) inside.push_back(e.path());
        for (auto& p : inside) {
            auto fn = p.filename().string();
            if (fn.rfind(oldStem, 0) != 0) continue;
            std::error_code ec2;
            std::filesystem::rename(p, g_lastDir / (newStem + fn.substr(oldStem.size())), ec2);
        }
        std::filesystem::rename(g_lastDir, newDir, ec);
        if (ec) return "Could not rename: " + ec.message();
        g_lastDir = newDir;
        g_lastName = name;
        return "Renamed to " + newStem;
    }

    std::string ArgOf(RE::SCRIPT_FUNCTION::ScriptData* data) {
        if (!data) return {};
        auto chunk = data->GetStringChunk();
        if (!chunk) return {};
        return chunk->GetString();
    }

    bool CmdNameNext(const RE::SCRIPT_PARAMETER*, RE::SCRIPT_FUNCTION::ScriptData* data, RE::TESObjectREFR*,
                     RE::TESObjectREFR*, RE::Script*, RE::ScriptLocals*, double&, std::uint32_t&) {
        auto name = Sanitize(ArgOf(data));
        if (name == "none" || name == "clear" || name == "off") name.clear();
        std::lock_guard lock(g_mutex);
        g_nextName = name;
        WriteNamingFile();
        Say(name.empty() ? "Director: recording name cleared"
                         : "Director: recordings will be named \"" + name + "\" until you change it");
        return true;
    }

    bool CmdNamePrev(const RE::SCRIPT_PARAMETER*, RE::SCRIPT_FUNCTION::ScriptData* data, RE::TESObjectREFR*,
                     RE::TESObjectREFR*, RE::Script*, RE::ScriptLocals*, double&, std::uint32_t&) {
        auto name = Sanitize(ArgOf(data));
        if (g_recording.load()) {
            std::lock_guard lock(g_mutex);
            g_pendingName = name;
            Say("Director: the recording in progress will be renamed to \"" + name + "\" when you stop it");
            return true;
        }
        Say("Director: " + RenameLast(name));
        return true;
    }

    bool CmdNameDefault(const RE::SCRIPT_PARAMETER*, RE::SCRIPT_FUNCTION::ScriptData* data, RE::TESObjectREFR*,
                        RE::TESObjectREFR*, RE::Script*, RE::ScriptLocals*, double&, std::uint32_t&) {
        auto name = Sanitize(ArgOf(data));
        if (name == "none" || name == "clear" || name == "off") name.clear();
        std::lock_guard lock(g_mutex);
        g_prefix = name;
        SavePrefix();
        WriteNamingFile();
        Say(name.empty() ? "Director: name prefix cleared"
                         : "Director: all recordings will start with \"" + name + "\"");
        return true;
    }

    // Skyrim has no way to add console commands with text arguments, so three
    // rarely used developer console commands (memory debugging) are renamed and
    // given our code. Their names come from the game's own command table.
    void InstallConsoleCommands() {
        using SF = RE::SCRIPT_FUNCTION;
        struct Def {
            const char* name;
            const char* help;
            SF::Execute_t* fn;
        };
        const Def defs[] = {
            { "NameNextRec", "NameNextRec \"Name\": name for Director Mode recordings (none = clear)", CmdNameNext },
            { "NamePrevRec", "NamePrevRec \"Name\": rename the last (or current) Director Mode recording", CmdNamePrev },
            { "NameDefault", "NameDefault \"Prefix\": prefix for all Director Mode recordings (none = clear)", CmdNameDefault },
        };
        static constexpr const char* donors[] = { "SetMemCheckPoint", "IncMemCheckPoint", "GetMemCheckPoint",
                                                  "AddWatchAddress", "RemoveWatchAddress", "OutputAllocations",
                                                  "WasteMemory" };

        static RE::SCRIPT_PARAMETER param[1];
        param[0].paramName = "Name";
        param[0].paramType = RE::SCRIPT_PARAM_TYPE::kChar;
        param[0].optional = false;

        std::size_t donor = 0;
        int installed = 0;
        for (auto& d : defs) {
            SF* c = nullptr;
            while (donor < std::size(donors) && !c) c = SF::LocateConsoleCommand(donors[donor++]);
            if (!c) {
                spdlog::warn("Console command {}: no unused command found to replace", d.name);
                continue;
            }
            spdlog::info("Console command {} replaces unused built-in command {}", d.name, c->functionName);
            c->functionName = d.name;
            c->shortName = d.name;
            c->helpString = d.help;
            c->referenceFunction = false;
            c->numParams = 1;
            c->params = param;
            c->executeFunction = d.fn;
            c->conditionFunction = nullptr;
            ++installed;
        }
        spdlog::info("Console commands installed: {} of 3", installed);
    }

    void SamplerLoop() {
        while (g_recording.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(kSampleMs));
            if (!g_recording.load()) break;

            const auto elapsed = std::chrono::steady_clock::now() - g_start;
            if (elapsed >= std::chrono::seconds(kMaxSeconds)) {
                // Time limit reached: stop on the game thread, then end this loop.
                SKSE::GetTaskInterface()->AddTask([] {
                    if (g_recording.load()) {
                        // Long scene: close this part and carry on in the next one.
                        RE::DebugNotification("Director: continuing in a new part");
                        StopRecording();
                        StartRecording(true);
                    }
                });
                break;
            }
            SKSE::GetTaskInterface()->AddTask([] { WriteSample(); });
        }
    }

    // Copies the PPA / BJ Physics settings files next to the recording, so a recording keeps the physics settings it was made with.
    void CopySettingsSnapshot() {
        if (g_sessionDir.empty()) return;
        std::error_code ec;
        const auto dest = g_sessionDir / "settings_snapshot";
        std::filesystem::create_directories(dest, ec);
        const std::filesystem::path plug = std::filesystem::path("Data") / "SKSE" / "Plugins";
        for (const char* f : { "BJPhysics.json", "accurate-penetration.toml" })
            std::filesystem::copy_file(plug / f, dest / f, std::filesystem::copy_options::overwrite_existing, ec);
        const auto ov = plug / "ppa-override-configs";
        if (std::filesystem::exists(ov, ec)) {
            std::filesystem::create_directories(dest / "ppa-override-configs", ec);
            for (auto& e : std::filesystem::directory_iterator(ov, ec))
                if (e.path().extension() == ".toml") std::filesystem::copy_file(e.path(), dest / "ppa-override-configs" / e.path().filename(), std::filesystem::copy_options::overwrite_existing, ec);
        }
    }
    // Copies the part of DirectorMode_Recorder.log that belongs to this recording next to its parts.
    void WriteLogCopy() {
        CopySettingsSnapshot();
        if (g_sessionDir.empty()) return;
        spdlog::default_logger()->flush();
        auto src = SkseDir() / "DirectorMode_Recorder.log";
        std::ifstream in(src, std::ios::binary);
        if (!in) return;
        in.seekg(0, std::ios::end);
        const auto size = static_cast<std::uintmax_t>(in.tellg());
        const auto from = g_logOffset <= size ? g_logOffset : 0;
        in.seekg(static_cast<std::streamoff>(from));
        std::string body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        const auto stem = StemFor(g_baseStamp, g_sessionPrefix, g_sessionName);
        std::ofstream out(g_sessionDir / (stem + ".log"), std::ios::binary | std::ios::trunc);
        if (!out) return;
        out << "Director Mode: Recorder build 37 - log for recording " << stem << "\n"
            << "Game " << REL::Module::get().version().string() << ", parts so far: " << g_segment << "\n"
            << "Only the log lines written since this recording started (everything else is in DirectorMode_Recorder.log).\n"
            << "----------------------------------------------------------------\n"
            << body;
    }

    void StartRecording(bool continued) {
        if (!continued && EvIsSet("DirectorMode_PlaybackActive")) {   // an Editor playback is running: stop it, then the user presses record again
            static std::chrono::steady_clock::time_point askedAt{};
            const auto nowT = std::chrono::steady_clock::now();
            if (askedAt != std::chrono::steady_clock::time_point{} && nowT - askedAt > std::chrono::seconds(3)) {
                // the Editor did not answer within 3 s: the flag is stale (left over), so clear it and record
                EvSet("DirectorMode_PlaybackActive", false); EvSet("DirectorMode_StopPlaybackReq", false);
                askedAt = std::chrono::steady_clock::time_point{};
                spdlog::info("Stale DirectorMode_PlaybackActive flag cleared");
            } else {
                askedAt = nowT;
                EvSet("DirectorMode_StopPlaybackReq", true);
                RE::DebugNotification("Director: stopping the playback first. Press record again.");
                return;
            }
        }
        auto base = SkseDir();
        if (base.empty()) return;
        auto dir = base / "DirectorModeRecordings";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);

        std::time_t t = std::time(nullptr);
        std::tm tm{};
        localtime_s(&tm, &t);
        char stamp[32]{};
        std::strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", &tm);

        ApplyNamingFile();

        {
            std::lock_guard lock(g_mutex);
            if (!continued) {
                g_segment = 1;
                g_baseStamp = stamp;
                g_firstStart = std::chrono::steady_clock::now();
                g_sessionPrefix = g_prefix;
                g_sessionName = g_nextName;
                g_sessionDir = dir / StemFor(g_baseStamp, g_sessionPrefix, g_sessionName);
                std::error_code lec;
                g_logOffset = std::filesystem::file_size(base / "DirectorMode_Recorder.log", lec);
                if (lec) g_logOffset = 0;
            } else {
                ++g_segment;
            }
            g_curStamp = g_baseStamp + (g_segment > 1 ? "_part" + std::to_string(g_segment) : std::string{});
            g_curPrefix = g_sessionPrefix;
            g_pendingName.clear();
            std::filesystem::create_directories(g_sessionDir, ec);
            g_path = g_sessionDir / (StemFor(g_curStamp, g_sessionPrefix, g_sessionName) + ".dmz");
            g_out.Open(g_path);
            if (!g_out.IsOpen()) {
                spdlog::error("Could not open recording file {}", g_path.string());
                RE::DebugNotification("Director: could not open recording file");
                return;
            }
            g_out.AddText(std::format("{{\"format\":\"directormode-2\",\"game\":\"{}\",\"sample_ms\":{},\"bone_every\":{},\"bone_fields\":\"qx,qy,qz,qw,tx,ty,tz,scale\",\"part\":{},\"offset_ms\":{}}}\n",
                                 REL::Module::get().version().string(), kSampleMs, kBoneEvery, g_segment,
                                 std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - g_firstStart).count()));
            g_samples = 0;
            g_lastPose.clear();
            g_deadBones.clear();
            g_metaThreads.clear();
            g_graphRegistered.clear();
            g_seenActors.clear();
            g_isDragon.clear();
            g_lastEnvMs = -10000;
            g_lastPlaceCell = 0xFFFFFFFF;
            g_prevMs = -1;
            g_wasPaused = false;
            g_worstGap = 0;
            g_skeletons.clear();
            g_boneCountLogged.clear();
            g_faceLogged.clear();
            g_start = std::chrono::steady_clock::now();
            g_lastFlush = g_start;
            g_lastNotice = g_start;
        }

        // Marker file: removed on a clean stop, so a leftover one means a crash.
        {
            std::ofstream marker(MarkerPath(), std::ios::out | std::ios::trunc);
            marker << g_path.string() << "\n";
        }

        g_recording.store(true);
        EvSet("DirectorMode_RecordingActive", true);
        WriteMarkerSnapshot();
        {
            std::lock_guard l(g_sceneMutex);
            g_sceneByThread.clear();
        }
        if (g_cfg.skinAuto) SKSE::GetTaskInterface()->AddTask([] { DumpSkin("recording start"); });
        g_thread = std::thread(SamplerLoop);
        spdlog::info("Recording started: {}", g_path.string());
        WriteLogCopy();
        RE::DebugNotification(("Director: recording " + g_path.stem().string() + " (press " + ComboName(g_cfg.toggleKey, g_cfg.toggleMods) + " to stop)").c_str());
    }

    void StopRecording() {
        g_recording.store(false);
        EvSet("DirectorMode_RecordingActive", false);
        if (g_thread.joinable()) g_thread.join();
        {
            std::lock_guard lock(g_mutex);
            g_out.Close();   // writes the last block and waits for it to reach the disk
        }
        std::error_code ec;
        std::filesystem::remove(MarkerPath(), ec);
        spdlog::info("Recording stopped: {} samples, file {}", g_samples, g_path.string());
        g_lastDir = g_sessionDir;
        g_lastBaseStamp = g_baseStamp;
        g_lastPrefix = g_sessionPrefix;
        g_lastName = g_sessionName;
        if (g_out.Failed()) spdlog::error("A block of the recording could not be written (disk full?)");
        WriteLogCopy();
        if (!g_pendingName.empty()) {
            auto msg = RenameLast(g_pendingName);
            g_pendingName.clear();
            Say("Director: " + msg);
        }
        ApplyNamingFile();
        RE::DebugNotification("Director: recording stopped");
    }

    void Toggle() {
        if (g_recording.load()) {
            StopRecording();
        } else {
            StartRecording(false);
        }
    }

    // Menus opening and closing (lets the editor tell inventory time from play time).
    class MenuSink : public RE::BSTEventSink<RE::MenuOpenCloseEvent> {
    public:
        static MenuSink* Get() {
            static MenuSink instance;
            return &instance;
        }
        RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* e,
                                              RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override {
            if (!e || !g_recording.load()) return RE::BSEventNotifyControl::kContinue;
            std::string_view n(e->menuName.c_str());
            if (n == "Cursor Menu" || n == "Fader Menu" || n == "HUD Menu" || n.empty()) return RE::BSEventNotifyControl::kContinue;
            WriteEventLine(std::format("{{\"ev\":\"menu\",\"t\":{},\"name\":\"{}\",\"on\":{}}}\n", NowMs(),
                                       Escape(e->menuName.c_str()), e->opening ? 1 : 0));
            return RE::BSEventNotifyControl::kContinue;
        }
    };

    // Items moving between the world, containers and inventories (loot, drops, pickups).
    class ContainerSink : public RE::BSTEventSink<RE::TESContainerChangedEvent> {
    public:
        static ContainerSink* Get() {
            static ContainerSink instance;
            return &instance;
        }
        RE::BSEventNotifyControl ProcessEvent(const RE::TESContainerChangedEvent* e,
                                              RE::BSTEventSource<RE::TESContainerChangedEvent>*) override {
            if (!e || !g_recording.load()) return RE::BSEventNotifyControl::kContinue;
            const bool world = e->oldContainer == 0 || e->newContainer == 0;
            const bool player = e->oldContainer == 0x14 || e->newContainer == 0x14;
            if (!world && !player) return RE::BSEventNotifyControl::kContinue;
            const char* nm = "";
            if (auto form = RE::TESForm::LookupByID(e->baseObj)) {
                if (auto n = form->GetName()) nm = n;
            }
            std::string pos;
            if (e->newContainer == 0) {
                if (auto ref = e->reference.get()) {
                    const auto p = ref->GetPosition();
                    pos = std::format(",\"x\":{:.1f},\"y\":{:.1f},\"z\":{:.1f},\"ref\":{}", p.x, p.y, p.z, ref->GetFormID());
                }
            }
            WriteEventLine(std::format("{{\"ev\":\"item\",\"t\":{},\"from\":{},\"to\":{},\"base\":{},\"name\":\"{}\",\"n\":{}{}}}\n",
                                       NowMs(), e->oldContainer, e->newContainer, e->baseObj, Escape(nm), e->itemCount, pos));
            return RE::BSEventNotifyControl::kContinue;
        }
    };

    class ActivateSink : public RE::BSTEventSink<RE::TESActivateEvent> {
    public:
        static ActivateSink* Get() {
            static ActivateSink instance;
            return &instance;
        }
        RE::BSEventNotifyControl ProcessEvent(const RE::TESActivateEvent* e,
                                              RE::BSTEventSource<RE::TESActivateEvent>*) override {
            if (!e || !g_recording.load() || !e->objectActivated) return RE::BSEventNotifyControl::kContinue;
            const char* nm = e->objectActivated->GetName();
            WriteEventLine(std::format("{{\"ev\":\"act\",\"t\":{},\"obj\":{},\"name\":\"{}\",\"by\":{}}}\n", NowMs(),
                                       e->objectActivated->GetFormID(), Escape(nm ? nm : ""),
                                       e->actionRef ? e->actionRef->GetFormID() : 0));
            return RE::BSEventNotifyControl::kContinue;
        }
    };

    // ---- settings panel (SKSE Menu Framework, Mod Control Panel)
    // Caps Lock was being read as Shift by the menu's text boxes (2 came out as #). Put the digit row and punctuation back (US layout).
    int CapsFixFilter(ImGuiMCP::ImGuiInputTextCallbackData* d) {
        if (d->EventFlag != ImGuiMCP::ImGuiInputTextFlags_CallbackCharFilter) return 0;
        const bool caps = (GetKeyState(VK_CAPITAL) & 1) != 0;
        if (!caps) return 0;
        const bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
        static const char* un = "1234567890-=[];',./`\\";
        static const char* sh = "!@#$%^&*()_+{}:\"<>?~|";
        const unsigned c = d->EventChar;
        if (c > 127) return 0;
        for (int i = 0; un[i] && sh[i]; i++) {
            if (!shift && c == (unsigned)(unsigned char)sh[i]) { d->EventChar = (ImGuiMCP::ImWchar)un[i]; return 0; }
            if (shift && c == (unsigned)(unsigned char)un[i]) { d->EventChar = (ImGuiMCP::ImWchar)sh[i]; return 0; }
        }
        return 0;
    }
    void RenderSettingsPage(int page) {
        using namespace ImGuiMCP;
        bool changed = false;
        Text("Director Mode: Recorder build 37");
        Separator();
        if (page == 1 && g_capture > 0) {
            int code = 0;
            const int r = PollKeyCapture(code);
            if (r == 1) {
                if (auto kp = KeyPtr(g_capture)) { *kp = code; changed = true; }
                if (auto mp = ModsPtr(g_capture)) *mp = HeldMods();
                g_capture = 0;
            } else if (r == -1) g_capture = 0;
        }
        if (page == 0) SeparatorText("Recording");
        if (page == 0) {
            const bool rec = g_recording.load();
            Text(rec ? "Recording is ON" : "Recording is off");
            SameLine();
            if (Button(rec ? "Stop recording" : "Start recording")) SKSE::GetTaskInterface()->AddTask([] { Toggle(); });
        }
        if (page == 0) SeparatorText("Recording names");
        if (page == 0) {
            static char prefixBuf[64] = "", nextBuf[64] = "", prevBuf[64] = "";
            static bool init = false;
            if (!init) {
                init = true;
                std::snprintf(prefixBuf, sizeof prefixBuf, "%s", (g_prefix.empty() || LooksAutoPrefix(g_prefix)) ? AutoPrefix().c_str() : g_prefix.c_str());
                std::snprintf(nextBuf, sizeof nextBuf, "%s", (g_nextName.empty() || LooksAutoName(g_nextName)) ? AutoName().c_str() : g_nextName.c_str());
            }
            InputText("Name prefix (stays)", prefixBuf, sizeof prefixBuf, ImGuiMCP::ImGuiInputTextFlags_CallbackCharFilter, CapsFixFilter);
            InputText("Recording name (stays until changed)", nextBuf, sizeof nextBuf, ImGuiMCP::ImGuiInputTextFlags_CallbackCharFilter, CapsFixFilter);
            Text("Automatic names: %s_%s", AutoPrefix().c_str(), AutoName().c_str());
            if (Button("Reset to automatic")) {
                std::lock_guard lock(g_mutex);
                g_prefix.clear(); g_nextName.clear(); SavePrefix(); WriteNamingFile();
                std::snprintf(prefixBuf, sizeof prefixBuf, "%s", AutoPrefix().c_str());
                std::snprintf(nextBuf, sizeof nextBuf, "%s", AutoName().c_str());
                Say("Director: names reset to automatic");
            }
            SameLine();
            if (Button("Apply names")) {
                std::lock_guard lock(g_mutex);
                g_prefix = Sanitize(prefixBuf);
                g_nextName = Sanitize(nextBuf);
                SavePrefix();
                WriteNamingFile();
                Say("Director: names set");
            }
            InputText("New name for the last recording", prevBuf, sizeof prevBuf, ImGuiMCP::ImGuiInputTextFlags_CallbackCharFilter, CapsFixFilter);
            if (Button("Rename last recording")) {
                if (g_recording.load()) {
                    std::lock_guard lock(g_mutex);
                    g_pendingName = Sanitize(prevBuf);
                    Say("Director: the recording in progress will be renamed when you stop it");
                } else {
                    Say("Director: " + RenameLast(prevBuf));
                }
            }
        }
        if (page == 1) SeparatorText("Hotkeys");
        if (page == 1) {
            TextWrapped("Click Change, then press the key together with any Shift, Ctrl or Alt; or tick them by hand.");
            struct F { const char* label; int id; };
            const F fields[] = { { "Record on/off", 1 }, { "Place marker", 2 }, { "Clear markers", 3 },
                                 { "Log scene-move key press", 4 }, { "Skin dump now", 5 } };
            for (auto& f : fields) {
                int* k = KeyPtr(f.id);
                PushID(f.id);
                int* mp = ModsPtr(f.id);
                Text("%s: %s", f.label, ComboName(*k, mp ? *mp : 0).c_str());
                SameLine();
                if (Button(g_capture == f.id ? "press a key..." : "Change")) g_capture = (g_capture == f.id) ? 0 : f.id;
                SameLine();
                SetNextItemWidth(90.0f);
                if (InputInt("code", k, 0, 0)) {
                    *k = std::clamp(*k, 1, 255);
                    changed = true;
                }
                if (mp) {
                    bool sh = (*mp & 1) != 0, ct = (*mp & 2) != 0, al = (*mp & 4) != 0;
                    Indent(20.0f);
                    if (Checkbox("Shift", &sh)) changed = true;
                    SameLine();
                    if (Checkbox("Ctrl", &ct)) changed = true;
                    SameLine();
                    if (Checkbox("Alt", &al)) changed = true;
                    Unindent(20.0f);
                    *mp = (sh ? 1 : 0) | (ct ? 2 : 0) | (al ? 4 : 0);
                }
                PopID();
            }
        }
        if (page == 2) {
        SeparatorText("Detail");
        changed |= Checkbox("Scene actors get bones every sample (smooth physics)", &g_cfg.sceneFullRate);
        }
        if (page == 3) {
        SeparatorText("Debug: equipment report");
        if (Button("Report what I am wearing")) SKSE::GetTaskInterface()->AddTask([] { DumpEquipment(false); });
        SameLine();
        if (Button("Report actor under crosshair")) SKSE::GetTaskInterface()->AddTask([] { DumpEquipment(true); });
        TextWrapped("Lists slot, item name and form id for what is worn (no inventory search). File: SKSE\\DirectorModeRecordings\\EquipmentReports\\equipment_report.txt (newest at the bottom).");
        SeparatorText("Skin shine investigation");
        changed |= Checkbox("Dump the player's skin shaders at recording start, scene start and scene end", &g_cfg.skinAuto);
        if (Button("Dump skin shaders now")) SKSE::GetTaskInterface()->AddTask([] { DumpSkin("manual"); });
        TextWrapped("Reports go to SKSE\\DirectorModeRecordings\\SkinDumps\\skin_dump.txt (most recent at the bottom).");
        changed |= Checkbox("Test: cap shine on my body skin (overlays untouched)", &g_cfg.skinFlat);
        changed |= Checkbox("...only on skin that has no specular map (the plastic look); sweat and wet skin stay untouched", &g_cfg.skinOnlyNoSpec);
        changed |= SliderFloat("Highest specular strength", &g_cfg.skinCapSpec, 0.0f, 2.0f, "%.2f");
        changed |= SliderFloat("Highest glossiness", &g_cfg.skinCapGloss, 1.0f, 200.0f, "%.0f");
        changed |= Checkbox("Test: switch specular off on my body skin", &g_cfg.skinSpecOff);
        }
        if (page == 4) {
            SeparatorText("Practical Defeat watcher");
            TextWrapped("Watches for Practical Defeat getting stuck: you are defeated but its handler quest is not running (or never gets past its first stage), or the surrender flag is left set. Every change is written to the log and into the recording as a pd event.");
            changed |= Checkbox("Watch Practical Defeat", &g_cfg.pdWatch);
            changed |= Checkbox("Fix it automatically when stuck", &g_cfg.pdAuto);
            changed |= SliderInt("Seconds stuck before the first fix", &g_cfg.pdSeconds, 5, 120);
            TextWrapped("Automatic fix: first set PD_Surrendered to 0 and StopCombat; if still stuck after 10 more seconds, stopquest, resetquest, startquest on PD_DefeatHandler. At most three recoveries every ten minutes.");
            Text("Quest found: %s    Surrender flag found: %s", g_pd.haveQuest ? "yes" : "no", g_pd.haveGlobal ? "yes" : "no");
            Text("Now: %s", g_pd.lastSig.empty() ? "(no data yet)" : g_pd.lastSig.c_str());
            Text("Stuck: %s", g_pd.stuckSince ? "yes" : "no");
            if (Button("Run recovery now")) PdForceFix();
        }
        if (page == 2) {
        SeparatorText("Capture zones (meters)");
        changed |= SliderFloat("Green: full detail around Trixy", &g_cfg.greenM, 2.0f, 60.0f, "%.0f m");
        changed |= SliderFloat("Orange: mid distance actors", &g_cfg.orangeM, 10.0f, 200.0f, "%.0f m");
        changed |= SliderFloat("Red: far actors (positions only)", &g_cfg.redM, 20.0f, 400.0f, "%.0f m");
        changed |= SliderFloat("Yellow: marker, record everything", &g_cfg.yellowM, 5.0f, 150.0f, "%.0f m");
        changed |= SliderFloat("Corridor half width", &g_cfg.corridorM, 2.0f, 40.0f, "%.0f m");
        changed |= SliderInt("Max actors with bones", &g_cfg.maxBoneActors, 4, 64);
        SeparatorText("Display and automatic capture");
        changed |= Checkbox("Show zone rings in the world", &g_cfg.showZones);
        changed |= Checkbox("Show corridor lines", &g_cfg.showCorridor);
        changed |= Checkbox("Hostile actors in combat get more detail", &g_cfg.autoHostile);
        changed |= Checkbox("Dragons always get full detail", &g_cfg.autoDragon);
        SeparatorText("Markers");
        if (Button("Place marker under camera")) PlaceMarker();
        SameLine();
        if (Button("Clear all markers")) ClearMarkers();
        TextWrapped("All settings are also in DirectorModeSettings.ini.");
        }
        if (changed) SaveCfg();
    }
    void __stdcall RenderSettings0() { RenderSettingsPage(0); }
    void __stdcall RenderSettings1() { RenderSettingsPage(1); }
    void __stdcall RenderSettings2() { RenderSettingsPage(2); }
    void __stdcall RenderSettings3() { RenderSettingsPage(3); }
    void __stdcall RenderSettings4() { RenderSettingsPage(4); }

    std::atomic<bool> g_overlayRun{ false };
    void OverlayLoop() {
        while (g_overlayRun.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            if (!g_cfg.showZones && g_rings.empty()) continue;
            SKSE::GetTaskInterface()->AddTask([] { RebuildRings(); });
        }
    }

    bool g_shift = false, g_ctrl = false, g_alt = false;

    class KeyHandler : public RE::BSTEventSink<RE::InputEvent*> {
    public:
        static KeyHandler* Get() {
            static KeyHandler instance;
            return &instance;
        }

        RE::BSEventNotifyControl ProcessEvent(RE::InputEvent* const* events,
                                              RE::BSTEventSource<RE::InputEvent*>*) override {
            // Commands from the Editor's radial menu (it replaces the keyboard shortcuts when the Editor 0.24+ is installed)
            if (EvIsSet("DirectorMode_Cmd_Record")) { EvSet("DirectorMode_Cmd_Record", false); Toggle(); }
            if (EvIsSet("DirectorMode_Cmd_Marker")) { EvSet("DirectorMode_Cmd_Marker", false); PlaceMarker(); }
            if (EvIsSet("DirectorMode_Cmd_ClearMarkers")) { EvSet("DirectorMode_Cmd_ClearMarkers", false); ClearMarkers(); }
            if (EvIsSet("DirectorMode_Cmd_Skin")) { EvSet("DirectorMode_Cmd_Skin", false); DumpSkin("radial menu"); }
            const bool radial = EvIsSet("DirectorMode_RadialOwner");   // the radial menu owns the shortcuts: the old keys do nothing
            if (!events) return RE::BSEventNotifyControl::kContinue;
            for (auto e = *events; e; e = e->next) {
                if (e->eventType != RE::INPUT_EVENT_TYPE::kButton) continue;
                auto b = e->AsButtonEvent();
                if (!b) continue;
                if (b->GetDevice() != RE::INPUT_DEVICE::kKeyboard) continue;
                const auto code = b->GetIDCode();
                if (code == 42 || code == 54) {  // shift
                    g_shift = !b->IsUp();
                    continue;
                }
                if (code == 29 || code == 157) {  // ctrl
                    g_ctrl = !b->IsUp();
                    continue;
                }
                if (code == 56 || code == 184) {  // alt
                    g_alt = !b->IsUp();
                    continue;
                }
                if (!b->IsDown()) continue;
                if (g_capture != 0) continue;  // the settings panel is reading the keyboard itself
                if (radial) continue;
                const int mods = HeldMods();   // read the real keys; the tracked copy (g_shift...) could get stuck after other plugins took over input
                if (g_recording.load() && code == std::uint32_t(g_cfg.moveLogKey)) {
                    WriteEventLine(std::format("{{\"ev\":\"key\",\"t\":{},\"code\":{},\"name\":\"{}\"}}\n", NowMs(), code, KeyName((int)code)));
                }
                // Ignore keys in menus and while paused, so typing letters
                // (for example in the inventory search box) cannot trigger anything.
                if (code == std::uint32_t(g_cfg.toggleKey)) {   // diagnostic: why a record-key press might be ignored
                    spdlog::info("Record key pressed: mods now {} (need {}), tracked shift {}, blocked by menu/pause {}", mods, g_cfg.toggleMods, g_shift, InBlockingMenu());
                }
                if (InBlockingMenu()) continue;
                if (code == std::uint32_t(g_cfg.skinDumpKey) && mods == g_cfg.skinMods) {
                    DumpSkin("hotkey");
                    continue;
                }
                if (code == std::uint32_t(g_cfg.toggleKey) && mods == g_cfg.toggleMods) {
                    Toggle();
                    continue;
                }
                const bool clearHit = code == std::uint32_t(g_cfg.clearKey) && mods == g_cfg.clearMods;
                const bool placeHit = code == std::uint32_t(g_cfg.placeKey) && mods == g_cfg.placeMods;
                if (clearHit) ClearMarkers();
                else if (placeHit) PlaceMarker();
            }
            return RE::BSEventNotifyControl::kContinue;
        }
    };
}

SKSEPluginLoad(const SKSE::LoadInterface* skse) {
    SKSE::Init(skse);
    SetupLog();

    spdlog::info("Director Mode: Recorder loaded (build 37: Practical Defeat watcher that logs and can fix a stuck defeat, RaceMenu overlay slots left out of attached parts; build 36: attached parts (meshes, ovipositors, tentacles, tails) recorded per actor in the look lines and re-checked every 4 s; build 35: settings menu split into pages, PPA / BJ Physics settings copied next to each recording; build 34: invisible X-marker props no longer recorded; build 33: prop search uses the cell list (fixes a crash in interiors); build 32: scene props (objects that are not actors) are recorded as prop lines; build 31: stale automatic names normalised, Reset to automatic button; build 30: file names default to Recorder_build_30 + Editor_<version>; a stale playback flag no longer blocks recording; build 29: commands from the Editor's radial menu, old shortcuts off when it is installed; build 28: recording and Editor playback exclude each other; build 27: actors' gear is written again at every zone change; build 26: hotkey modifiers read from the real keyboard, record-key diagnostics; build 25: Caps Lock no longer acts as Shift in text boxes; build 24: debug equipment report; build 23: build number at top of menu; build 22: look events with worn gear, sex, weight and height per actor; build 21: renamed to Director Mode: Recorder, DirectorMode_Recorder.dll and .log; build 20: place and plugin-qualified form ids; build 19: one folder per recording with .dmz parts and a log copy; build 18: hotkey checkboxes on their own line, Shift+R record / Shift+N marker / Alt+N clear defaults; build 17: still corpses stop writing bones, scene sex log; build 16: modifier hotkeys, skin change watcher; build 15: key capture fix, R records, N marks, F8 skin dump; build 14: hotkey and naming panel, full-rate scene bones, skin shader dump and test fix, hit and death events, key log)");
    spdlog::info("Game version: {}", REL::Module::get().version().string());
    CheckForUnfinishedRecording();
    {
        std::error_code oec;
        if (std::filesystem::exists("Data\\SKSE\\Plugins\\DirectorMode.dll", oec))
            spdlog::warn("OLD Recorder file DirectorMode.dll is still installed next to DirectorMode_Recorder.dll: delete DirectorMode.dll (two recorders would run)");
    }

    SKSE::GetMessagingInterface()->RegisterListener([](SKSE::MessagingInterface::Message* msg) {
        if (msg->type == SKSE::MessagingInterface::kDataLoaded) {
            if (auto input = RE::BSInputDeviceManager::GetSingleton()) {
                input->AddEventSink(KeyHandler::Get());
            }
            LoadCfg();
            LoadPrefix();
            ApplyNamingFile();
            if (auto ui = RE::UI::GetSingleton()) ui->AddEventSink<RE::MenuOpenCloseEvent>(MenuSink::Get());
            if (SKSEMenuFramework::IsInstalled()) {
                SKSEMenuFramework::SetSection("Director Mode: Recorder");
                SKSEMenuFramework::AddSectionItem("Recording and names", RenderSettings0);
                SKSEMenuFramework::AddSectionItem("Hotkeys", RenderSettings1);
                SKSEMenuFramework::AddSectionItem("Capture detail", RenderSettings2);
                SKSEMenuFramework::AddSectionItem("Debug and skin", RenderSettings3);
                SKSEMenuFramework::AddSectionItem("Practical Defeat", RenderSettings4);
                SKSEMenuFramework::AddHudElement(RenderOverlay);
                spdlog::info("SKSE Menu Framework found: settings panel and zone overlay registered");
            } else {
                spdlog::info("SKSE Menu Framework not found: zones still record, but there is no overlay or panel");
            }
            g_skinRun.store(true);
            std::thread(SkinLoop).detach();
            g_overlayRun.store(true);
            std::thread(OverlayLoop).detach();
            if (auto holder = RE::ScriptEventSourceHolder::GetSingleton()) {
                holder->AddEventSink<RE::TESEquipEvent>(EquipSink::Get());
                holder->AddEventSink<RE::TESContainerChangedEvent>(ContainerSink::Get());
                holder->AddEventSink<RE::TESActivateEvent>(ActivateSink::Get());
                holder->AddEventSink<RE::TESSpellCastEvent>(SpellSink::Get());
                holder->AddEventSink<RE::TESMagicEffectApplyEvent>(EffectSink::Get());
                holder->AddEventSink<RE::TESHitEvent>(HitSink::Get());
                holder->AddEventSink<RE::TESDeathEvent>(DeathSink::Get());
            }
            if (auto modSource = SKSE::GetModCallbackEventSource()) {
                modSource->AddEventSink(ModEventSink::Get());
            }
            InstallConsoleCommands();
            spdlog::info("Director Mode: Recorder ready: press {} to start and stop recording", ComboName(g_cfg.toggleKey, g_cfg.toggleMods));
            RE::ConsoleLog::GetSingleton()->Print("Director Mode: Recorder: press %s to record", ComboName(g_cfg.toggleKey, g_cfg.toggleMods).c_str());
        }
    });

    return true;
}
