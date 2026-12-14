// DMZ2 writer (DMZ1 plus one "ext" column for extra per-sample keys such as pz and fp) for Director Mode: turns recording lines into compact .dmz blocks on a background thread.
// Format = the same one the Director Viewer reads ("DMZ2", then blocks [u32 packedLen][u32 rawLen][raw deflate]).
// Each block is independent, so a crash loses at most the block still being collected (about 10 seconds).
// Anything that does not fit the columns exactly is stored as an ordinary text line, so nothing is ever lost.
#pragma once
#include <zlib.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace dmz {
    constexpr std::size_t kBlockRecords = 600;      // records per block, at most
    constexpr int kBlockSeconds = 10;               // a block is also closed after this long (crash safety)
    constexpr double SCC[7] = { 10, 10, 10, 1e4, 1e4, 1e4, 1e4 };
    constexpr double SCV[7] = { 100, 100, 100, 1e4, 1e4, 1e4, 1e3 };
    constexpr double SCB[8] = { 1e3, 1e3, 1e3, 1e3, 10, 10, 10, 1e3 };
    constexpr double SCF = 1e3;
    enum { SEQ, TXT, HDR, CAM, ID, FLG, META, X, Y, Z, AX, AY, AZ, SC, B0, B1, B2, B3, B4, B5, B6, B7, F, EXT, NSTREAM };

    using Bytes = std::vector<std::uint8_t>;
    inline void Vi(Bytes& a, std::uint64_t n) {
        while (n >= 128) { a.push_back(static_cast<std::uint8_t>(n % 128 + 128)); n /= 128; }
        a.push_back(static_cast<std::uint8_t>(n));
    }
    inline void Zz(Bytes& a, std::int64_t d) { Vi(a, d < 0 ? static_cast<std::uint64_t>(-2 * d - 1) : static_cast<std::uint64_t>(2 * d)); }
    inline bool Q(double v, double sc, std::int64_t& out) {
        if (!std::isfinite(v)) return false;
        const double q = std::round(v * sc);
        if (std::fabs(q) > 4e15 || std::fabs(q / sc - v) > 1e-9) return false;
        out = static_cast<std::int64_t>(q);
        return true;
    }

    struct Act {
        std::uint32_t id = 0;
        std::int64_t v[7] = {};
        std::string rest;                           // JSON text of the other keys (name, tr, rd, cm ...)
        bool hasB = false, hasF = false;
        std::vector<std::array<std::int64_t, 8>> b;
        std::vector<std::int64_t> f[4];
    };
    struct Plan {
        std::int64_t t = 0;
        std::int64_t cam[7] = {};
        std::string ext;                            // raw extra keys between "t" and "cam", e.g. "pz":1,"fp":1,
        std::vector<Act> acts;
    };

    // ---- tiny JSON scanner, only for the sample lines the recorder itself writes
    struct Cur { const char* p; const char* e; };
    inline void Ws(Cur& c) { while (c.p < c.e && (*c.p == ' ' || *c.p == '\t' || *c.p == '\r')) ++c.p; }
    inline bool Ch(Cur& c, char ch) { Ws(c); if (c.p < c.e && *c.p == ch) { ++c.p; return true; } return false; }
    inline bool Num(Cur& c, double& v) {
        Ws(c);
        if (c.p >= c.e) return false;
        const char* s = c.p;
        if (*s != '-' && (*s < '0' || *s > '9')) return false;
        char* end = nullptr;
        v = std::strtod(s, &end);
        if (end == s || end > c.e) return false;
        c.p = end;
        return true;
    }
    inline bool Str(Cur& c, std::string& raw) {   // raw text including the quotes
        Ws(c);
        if (c.p >= c.e || *c.p != '"') return false;
        const char* s = c.p++;
        while (c.p < c.e && *c.p != '"') { if (*c.p == '\\') ++c.p; ++c.p; }
        if (c.p >= c.e) return false;
        ++c.p;
        raw.assign(s, c.p);
        return true;
    }
    inline bool SkipValue(Cur& c, std::string& raw) {   // any JSON value, returns its raw text
        Ws(c);
        const char* s = c.p;
        if (c.p >= c.e) return false;
        if (*c.p == '"') { std::string t; if (!Str(c, t)) return false; }
        else if (*c.p == '{' || *c.p == '[') {
            int depth = 0;
            while (c.p < c.e) {
                const char ch = *c.p;
                if (ch == '"') { std::string t; if (!Str(c, t)) return false; continue; }
                if (ch == '{' || ch == '[') ++depth;
                else if (ch == '}' || ch == ']') { --depth; if (depth == 0) { ++c.p; break; } }
                ++c.p;
            }
            if (depth != 0) return false;
        } else {
            while (c.p < c.e && *c.p != ',' && *c.p != '}' && *c.p != ']') ++c.p;
        }
        raw.assign(s, c.p);
        while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\r')) raw.pop_back();
        return true;
    }
    inline bool NumArray(Cur& c, std::vector<double>& out) {
        out.clear();
        if (!Ch(c, '[')) return false;
        if (Ch(c, ']')) return true;
        for (;;) {
            double v; if (!Num(c, v)) return false;
            out.push_back(v);
            if (Ch(c, ',')) continue;
            return Ch(c, ']');
        }
    }

    // Returns true when the line is a sample that fits the columns exactly.
    inline bool ParseSample(const std::string& line, Plan& pl) {
        Cur c{ line.data(), line.data() + line.size() };
        std::string key;
        double d;
        if (!Ch(c, '{') || !Str(c, key) || key != "\"t\"" || !Ch(c, ':') || !Num(c, d)) return false;
        if (d < 0 || d != std::floor(d) || d > 9e15) return false;
        pl.t = static_cast<std::int64_t>(d);
        pl.ext.clear();
        if (!Ch(c, ',')) return false;
        Ws(c);
        const char* extStart = c.p;
        for (;;) {
            Ws(c);
            const char* keyStart = c.p;
            if (!Str(c, key)) return false;
            if (key == "\"cam\"") { pl.ext.assign(extStart, keyStart); break; }
            std::string raw;
            if (!Ch(c, ':') || !SkipValue(c, raw) || !Ch(c, ',')) return false;
        }
        if (!Ch(c, ':')) return false;
        std::vector<double> arr;
        if (!NumArray(c, arr) || arr.size() != 7) return false;
        for (int i = 0; i < 7; i++) if (!Q(arr[i], SCC[i], pl.cam[i])) return false;
        if (!Ch(c, ',') || !Str(c, key) || key != "\"actors\"" || !Ch(c, ':') || !Ch(c, '[')) return false;
        pl.acts.clear();
        if (!Ch(c, ']')) {
            for (;;) {
                Act a; bool have[7] = {}; bool haveId = false;
                if (!Ch(c, '{')) return false;
                if (!Ch(c, '}')) {
                    for (;;) {
                        if (!Str(c, key) || !Ch(c, ':')) return false;
                        const std::string k = key.substr(1, key.size() - 2);
                        static const char* names[7] = { "x", "y", "z", "ax", "ay", "az", "sc" };
                        int vi = -1;
                        for (int i = 0; i < 7; i++) if (k == names[i]) vi = i;
                        if (k == "id") {
                            if (!Num(c, d) || d < 0 || d != std::floor(d) || d > 4294967295.0) return false;
                            a.id = static_cast<std::uint32_t>(d); haveId = true;
                        } else if (vi >= 0) {
                            if (!Num(c, d) || !Q(d, SCV[vi], a.v[vi])) return false;
                            have[vi] = true;
                        } else if (k == "b") {
                            if (!Ch(c, '[')) return false;
                            a.hasB = true;
                            if (!Ch(c, ']')) {
                                for (;;) {
                                    if (!NumArray(c, arr) || arr.size() != 8) return false;
                                    std::array<std::int64_t, 8> row;
                                    for (int q = 0; q < 8; q++) if (!Q(arr[q], SCB[q], row[q])) return false;
                                    a.b.push_back(row);
                                    if (Ch(c, ',')) continue;
                                    if (!Ch(c, ']')) return false;
                                    break;
                                }
                            }
                        } else if (k == "f") {
                            if (!Ch(c, '{')) return false;
                            a.hasF = true;
                            static const char* fk[4] = { "\"e\"", "\"m\"", "\"p\"", "\"c\"" };
                            for (int g = 0; g < 4; g++) {
                                if (g > 0 && !Ch(c, ',')) return false;
                                if (!Str(c, key) || key != fk[g] || !Ch(c, ':') || !NumArray(c, arr)) return false;
                                for (double v : arr) { std::int64_t q; if (!Q(v, SCF, q)) return false; a.f[g].push_back(q); }
                            }
                            if (!Ch(c, '}')) return false;
                        } else {
                            std::string raw;
                            if (!SkipValue(c, raw)) return false;
                            a.rest += (a.rest.empty() ? "{" : ",") + key + ":" + raw;
                        }
                        if (Ch(c, ',')) continue;
                        if (!Ch(c, '}')) return false;
                        break;
                    }
                }
                if (!haveId) return false;
                for (int i = 0; i < 7; i++) if (!have[i]) return false;
                a.rest += a.rest.empty() ? "{}" : "}";
                pl.acts.push_back(std::move(a));
                if (Ch(c, ',')) continue;
                if (!Ch(c, ']')) return false;
                break;
            }
        }
        if (!Ch(c, '}')) return false;
        Ws(c);
        return c.p == c.e;
    }

    struct ActState { std::int64_t v[7] = {}; std::vector<std::array<std::int64_t, 8>> b; std::vector<std::int64_t> f[4]; };

    // Packs one block (a list of lines) into [u32 packedLen][u32 rawLen][deflate].
    inline bool PackBlock(const std::vector<std::string>& lines, Bytes& out) {
        Bytes st[NSTREAM];
        std::int64_t t = 0, cam[7] = {};
        std::string prevExt;
        std::unordered_map<std::uint32_t, ActState> acts;
        std::unordered_map<std::uint32_t, std::string> meta;
        Plan pl;
        for (const auto& line : lines) {
            bool plan = line.size() > 6 && line.compare(0, 5, "{\"t\":") == 0 && ParseSample(line, pl);
            if (!plan) {
                st[SEQ].push_back(1);
                Vi(st[TXT], line.size());
                st[TXT].insert(st[TXT].end(), line.begin(), line.end());
                continue;
            }
            st[SEQ].push_back(0);
            if (pl.ext == prevExt) st[EXT].push_back(0);
            else { st[EXT].push_back(1); Vi(st[EXT], pl.ext.size()); st[EXT].insert(st[EXT].end(), pl.ext.begin(), pl.ext.end()); prevExt = pl.ext; }
            Zz(st[HDR], pl.t - t); t = pl.t;
            Vi(st[HDR], pl.acts.size());
            for (int i = 0; i < 7; i++) { Zz(st[CAM], pl.cam[i] - cam[i]); cam[i] = pl.cam[i]; }
            for (auto& A : pl.acts) {
                auto& s = acts[A.id];
                Vi(st[ID], A.id);
                auto mit = meta.find(A.id);
                const bool changed = (mit == meta.end()) || mit->second != A.rest;
                if (changed) meta[A.id] = A.rest;
                st[FLG].push_back(static_cast<std::uint8_t>((A.hasB ? 1 : 0) | (A.hasF ? 2 : 0) | (changed ? 4 : 0)));
                if (changed) { Vi(st[META], A.rest.size()); st[META].insert(st[META].end(), A.rest.begin(), A.rest.end()); }
                for (int i = 0; i < 7; i++) { Zz(st[X + i], A.v[i] - s.v[i]); s.v[i] = A.v[i]; }
                if (A.hasB) {
                    Vi(st[B0], A.b.size());
                    if (s.b.size() < A.b.size()) s.b.resize(A.b.size(), std::array<std::int64_t, 8>{});
                    for (std::size_t i = 0; i < A.b.size(); i++)
                        for (int k = 0; k < 8; k++) { Zz(st[B0 + k], A.b[i][k] - s.b[i][k]); s.b[i][k] = A.b[i][k]; }
                    s.b.resize(A.b.size());
                }
                if (A.hasF) {
                    for (int g = 0; g < 4; g++) {
                        Vi(st[F], A.f[g].size());
                        auto& pv = s.f[g];
                        if (pv.size() < A.f[g].size()) pv.resize(A.f[g].size(), 0);
                        for (std::size_t i = 0; i < A.f[g].size(); i++) { Zz(st[F], A.f[g][i] - pv[i]); pv[i] = A.f[g][i]; }
                        pv.resize(A.f[g].size());
                    }
                }
            }
        }
        Bytes raw;
        for (int i = 0; i < NSTREAM; i++) Vi(raw, st[i].size());
        for (int i = 0; i < NSTREAM; i++) raw.insert(raw.end(), st[i].begin(), st[i].end());
        z_stream z{};
        if (deflateInit2(&z, 5, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK) return false;
        Bytes packed(deflateBound(&z, static_cast<uLong>(raw.size())) + 16);
        z.next_in = raw.data(); z.avail_in = static_cast<uInt>(raw.size());
        z.next_out = packed.data(); z.avail_out = static_cast<uInt>(packed.size());
        const int r = deflate(&z, Z_FINISH);
        const auto packedLen = static_cast<std::uint32_t>(z.total_out);
        deflateEnd(&z);
        if (r != Z_STREAM_END) return false;
        const auto rawLen = static_cast<std::uint32_t>(raw.size());
        out.resize(8);
        std::memcpy(out.data(), &packedLen, 4);
        std::memcpy(out.data() + 4, &rawLen, 4);
        out.insert(out.end(), packed.begin(), packed.begin() + packedLen);
        return true;
    }

    // Collects lines, hands finished blocks to a background thread that compresses and appends them to the file.
    class Writer {
    public:
        ~Writer() { Close(); }
        bool Open(const std::filesystem::path& p) {
            Close();
            file_.open(p, std::ios::out | std::ios::binary | std::ios::trunc);
            if (!file_.is_open()) return false;
            file_.write("DMZ2", 4);
            file_.flush();
            done_ = false; failed_ = false; open_ = true;
            cur_.clear();
            blockStart_ = std::chrono::steady_clock::now();
            worker_ = std::thread([this] { Run(); });
            return true;
        }
        bool IsOpen() const { return open_; }
        bool Failed() const { return failed_; }
        // text may hold several lines; empty lines are skipped
        void AddText(const std::string& text) {
            if (!open_) return;
            std::size_t a = 0;
            while (a < text.size()) {
                std::size_t b = text.find('\n', a);
                if (b == std::string::npos) b = text.size();
                std::size_t e = b;
                while (e > a && text[e - 1] == '\r') --e;
                if (e > a) cur_.emplace_back(text, a, e - a);
                a = b + 1;
            }
            const auto now = std::chrono::steady_clock::now();
            if (cur_.size() >= kBlockRecords || now - blockStart_ >= std::chrono::seconds(kBlockSeconds)) Submit();
        }
        void Close() {
            if (!open_) return;
            Submit();
            {
                std::lock_guard<std::mutex> lk(mx_);
                done_ = true;
            }
            cv_.notify_all();
            if (worker_.joinable()) worker_.join();
            file_.flush();
            file_.close();
            open_ = false;
        }
    private:
        void Submit() {
            blockStart_ = std::chrono::steady_clock::now();
            if (cur_.empty()) return;
            {
                std::lock_guard<std::mutex> lk(mx_);
                queue_.push_back(std::move(cur_));
            }
            cur_.clear();
            cv_.notify_one();
        }
        void Run() {
            for (;;) {
                std::vector<std::string> blk;
                {
                    std::unique_lock<std::mutex> lk(mx_);
                    cv_.wait(lk, [this] { return done_ || !queue_.empty(); });
                    if (queue_.empty()) { if (done_) return; continue; }
                    blk = std::move(queue_.front());
                    queue_.pop_front();
                }
                Bytes out;
                if (!PackBlock(blk, out)) { failed_ = true; continue; }
                file_.write(reinterpret_cast<const char*>(out.data()), static_cast<std::streamsize>(out.size()));
                file_.flush();
                if (!file_) failed_ = true;
            }
        }
        std::ofstream file_;
        std::vector<std::string> cur_;
        std::deque<std::vector<std::string>> queue_;
        std::mutex mx_;
        std::condition_variable cv_;
        std::thread worker_;
        std::chrono::steady_clock::time_point blockStart_;
        bool done_ = false;
        bool open_ = false;
        std::atomic<bool> failed_{ false };
    };
}
