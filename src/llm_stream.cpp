#define _CRT_SECURE_NO_WARNINGS
#include "llm_stream.h"
#include "llm_stream_internal.h"
#include "event_adapter.h"
#include "event_schema.h"
#include "common.h"
#include "win_command.h"
#include "nlohmann/json.hpp"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstddef>
#include <new>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <filesystem>
#include <iomanip>
#include <map>
#include <tuple>
#include <regex>
#include <chrono>
#include <ctime>
#include <iterator>
#include <sstream>
#include <thread>
#include <chrono>
#ifndef _WIN32
#include <cerrno>
#include <csignal>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace pc {

namespace {

static std::string ToLowerStr(const std::string& s) {
    std::string out = s;
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

static bool WordMatches(const std::string& text, const std::string& word) {
    size_t p = text.find(word);
    while (p != std::string::npos) {
        bool leftOk = (p == 0) || !std::isalnum(static_cast<unsigned char>(text[p - 1]));
        bool rightOk = (p + word.size() >= text.size()) || !std::isalnum(static_cast<unsigned char>(text[p + word.size()]));
        if (leftOk && rightOk) return true;
        p = text.find(word, p + 1);
    }
    return false;
}

static std::string TrimStr(const std::string& s) {
    size_t first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return "";
    size_t last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1);
}

// Byte-limited prefix that never splits a UTF-8 multi-byte sequence
// (a split sequence makes nlohmann::json::dump() throw).
static std::string Utf8Prefix(const std::string& s, size_t maxBytes) {
    if (s.size() <= maxBytes) return s;
    size_t n = maxBytes;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) n--;
    return s.substr(0, n);
}

constexpr int64_t kUsageRetentionSec = 24 * 60 * 60;
// Local time of day (minutes after midnight) at which older disk history is rounded to whole days.
constexpr int kDefaultUsageRoundMinutes = 5 * 60; // 05:00
static std::atomic<int> g_usageRoundMinutes{kDefaultUsageRoundMinutes};
constexpr size_t kMaxUsagePoints = 200000;
static std::mutex g_usageHistoryMutex;
static std::deque<LlmUsagePoint> g_usageHistory;
static bool g_usageHistoryLoaded = false;
static std::wstring g_usageHistoryLoadedPath;
static bool g_usageHistoryPersist = true;
static bool g_dailyUsagePersist = true;
static std::mutex g_usageFileMutex;
static std::atomic<uint64_t> g_recordCalls{0};
static std::atomic<int64_t> g_lastUsagePruneSec{0};
static std::string g_lastSkipReason;

// Persistent append handles for the usage files (guarded by g_usageFileMutex).
static BufferedLogAppender g_usageHistoryAppender;
static BufferedLogAppender g_dailyUsageAppender;

struct DailyUsageRecordKey {
    std::string date;
    std::string engine;
    std::string model;
    std::string role;
    std::string cardId;
    bool operator<(const DailyUsageRecordKey& o) const {
        if (date != o.date) return date < o.date;
        if (engine != o.engine) return engine < o.engine;
        if (model != o.model) return model < o.model;
        if (role != o.role) return role < o.role;
        return cardId < o.cardId;
    }
};
using DailyUsageAggMap = std::map<DailyUsageRecordKey, LlmDailyUsageRecord>;

struct DailyMonthCacheEntry {
    FileStamp stamp;
    DailyUsageAggMap agg;
};
static std::map<std::wstring, DailyMonthCacheEntry> g_dailyMonthCache;

struct HistoryFileCache {
    std::wstring path;
    FileStamp stamp;
    uint64_t consumedOffset = 0;
    bool valid = false;
    std::vector<LlmUsagePoint> points;
};
static HistoryFileCache g_historyFileCache;

// Deferred maintenance requested by RecordLlmUsagePoint (never runs on the hot ingestion path).
static std::mutex g_deferredMaintMutex;
static int64_t g_pendingPruneEpoch = 0;
static std::vector<std::string> g_pendingCompactMonths;
static bool g_dailyMaintenanceChecked = false;
static std::string g_lastRecordedYm;
static std::wstring g_usageMaintenanceDir;

#ifdef _WIN32
static inline int64_t UtcTimeFromTm(std::tm* tmv) {
    return static_cast<int64_t>(_mkgmtime64(tmv));
}
#else
static inline int64_t UtcTimeFromTm(std::tm* tmv) {
    return static_cast<int64_t>(timegm(tmv));
}
#endif

static bool IsValidYearMonth(const std::string& ym) {
    if (ym.size() != 7) return false;
    for (size_t i = 0; i < 7; ++i) {
        if (i == 4) {
            if (ym[i] != '-') return false;
        } else {
            if (!std::isdigit(static_cast<unsigned char>(ym[i]))) return false;
        }
    }
    return true;
}

static std::wstring UsageHistoryPathWide() {
    return PathJoinWide(GetLogsDirectoryWide(), L"usage_history.jsonl");
}

static void LoadUsageHistoryLocked() {
    const std::wstring currentPath = UsageHistoryPathWide();
    if (g_usageHistoryLoaded && g_usageHistoryLoadedPath == currentPath) return;
    const bool pathChanged = (g_usageHistoryLoadedPath != currentPath);
    g_usageHistoryLoaded = true;
    g_usageHistoryLoadedPath = currentPath;
    if (!g_usageHistoryPersist) {
        if (pathChanged) {
            g_usageHistory.clear();
        }
        return;
    }
    // The persisted file is authoritative: any points recorded in memory while
    // persistence was off are discarded on reload.
    g_usageHistory.clear();
    std::ifstream f(currentPath);
    if (!f) return;
    const int64_t cutoff = GetNowEpochSec() - kUsageRetentionSec;
    std::string line;
    int64_t prevEpoch = 0;
    bool outOfOrder = false;
    while (std::getline(f, line)) {
        if (line.empty()) continue;
        auto j = nlohmann::json::parse(line, nullptr, false);
        if (!j.is_object()) continue;
        LlmUsagePoint p;
        p.epochSec = j.value("epochSec", (int64_t)0);
        if (p.epochSec <= 0 || p.epochSec < cutoff) continue;
        p.inputTokens = j.value("inputTokens", (uint64_t)0);
        p.outputTokens = j.value("outputTokens", (uint64_t)0);
        p.thinkingTokens = j.value("thinkingTokens", (uint64_t)0);
        p.cacheReadTokens = j.value("cacheReadTokens", (uint64_t)0);
        p.cacheWriteTokens = j.value("cacheWriteTokens", (uint64_t)0);
        p.totalTokens = j.value("totalTokens", (uint64_t)0);
        p.costUsd = j.value("costUsd", 0.0);
        p.agentType = j.value("agentType", std::string());
        p.model = j.value("model", std::string());
        p.role = j.value("role", std::string());
        p.cardId = j.value("cardId", std::string());
        if (p.epochSec < prevEpoch) outOfOrder = true;
        prevEpoch = p.epochSec;
        g_usageHistory.push_back(std::move(p));
    }
    if (outOfOrder) {
        std::stable_sort(g_usageHistory.begin(), g_usageHistory.end(),
                         [](const LlmUsagePoint& a, const LlmUsagePoint& b) {
                             return a.epochSec < b.epochSec;
                         });
    }
    while (g_usageHistory.size() > kMaxUsagePoints) g_usageHistory.pop_front();
}

} // namespace

std::wstring GetDailyUsageDirWide() {
    return (std::filesystem::path(GetLogsDirectoryWide()) / L"usage" / L"daily").wstring();
}

std::wstring GetDailyUsagePathWide(const std::string& yearMonth) {
    std::string safeYm = IsValidYearMonth(yearMonth) ? yearMonth : SanitizeFileNameComponent(yearMonth);
    return (std::filesystem::path(GetDailyUsageDirWide()) / (Utf8ToWide(safeYm) + L".jsonl")).wstring();
}

void SetDailyUsagePersistence(bool enabled) {
    std::lock_guard<std::mutex> lock(g_usageHistoryMutex);
    g_dailyUsagePersist = enabled;
}

bool IsDailyUsagePersistence() {
    std::lock_guard<std::mutex> lock(g_usageHistoryMutex);
    return g_dailyUsagePersist;
}

nlohmann::json DailyUsageRecordToJson(const LlmDailyUsageRecord& rec) {
    nlohmann::json j;
    j["schema"] = rec.schema.empty() ? "hancho.usage.day/1" : rec.schema;
    j["date"] = rec.date;
    j["tzOffsetMin"] = rec.tzOffsetMin;
    j["engine"] = rec.engine;
    j["model"] = rec.model;
    // Written only when known, so records from before role/cardId keep their old shape.
    if (!rec.role.empty()) j["role"] = rec.role;
    if (!rec.cardId.empty()) j["cardId"] = rec.cardId;
    j["inputTokens"] = rec.inputTokens;
    j["outputTokens"] = rec.outputTokens;
    j["thinkingTokens"] = rec.thinkingTokens;
    j["cacheReadTokens"] = rec.cacheReadTokens;
    j["cacheWriteTokens"] = rec.cacheWriteTokens;
    j["totalTokens"] = rec.totalTokens;
    j["costUsd"] = rec.costUsd;
    if (!rec.costKnown) {
        j["costKnown"] = false;
    }
    j["runs"] = rec.runs;
    j["firstEpochSec"] = rec.firstEpochSec;
    j["lastEpochSec"] = rec.lastEpochSec;
    return j;
}

static inline bool EngineReportsCost(const std::string& engine) {
    return (engine == "claude" || engine == "opencode");
}

bool ParseDailyUsageRecordJson(const nlohmann::json& j, LlmDailyUsageRecord& out) {
    if (!j.is_object()) return false;
    out = LlmDailyUsageRecord{};
    out.schema = j.value("schema", "hancho.usage.day/1");
    out.date = j.value("date", std::string());
    out.tzOffsetMin = j.value("tzOffsetMin", 0);
    out.engine = j.value("engine", std::string());
    if (out.engine.empty()) out.engine = j.value("agentType", std::string());
    out.model = j.value("model", std::string());
    out.role = j.value("role", std::string());
    out.cardId = j.value("cardId", std::string());
    out.inputTokens = j.value("inputTokens", (uint64_t)0);
    out.outputTokens = j.value("outputTokens", (uint64_t)0);
    out.thinkingTokens = j.value("thinkingTokens", (uint64_t)0);
    out.cacheReadTokens = j.value("cacheReadTokens", (uint64_t)0);
    out.cacheWriteTokens = j.value("cacheWriteTokens", (uint64_t)0);
    out.totalTokens = j.value("totalTokens", (uint64_t)0);
    out.costUsd = j.value("costUsd", 0.0);
    if (j.contains("costKnown")) {
        out.costKnown = j.value("costKnown", true);
    } else {
        out.costKnown = (out.costUsd > 0.0 || (EngineReportsCost(out.engine) && out.totalTokens == 0));
    }
    out.runs = j.value("runs", (uint64_t)0);
    out.firstEpochSec = j.value("firstEpochSec", (int64_t)0);
    out.lastEpochSec = j.value("lastEpochSec", (int64_t)0);
    if (out.firstEpochSec == 0 && j.contains("epochSec")) {
        out.firstEpochSec = j.value("epochSec", (int64_t)0);
        if (out.lastEpochSec == 0) out.lastEpochSec = out.firstEpochSec;
    }
    return !out.date.empty();
}

static void AccumulateDailyUsage(DailyUsageAggMap& agg, LlmDailyUsageRecord rec) {
    DailyUsageRecordKey key{rec.date, rec.engine, rec.model, rec.role, rec.cardId};
    auto it = agg.find(key);
    if (it == agg.end()) {
        if (rec.runs == 0) rec.runs = 1;
        agg.emplace(std::move(key), std::move(rec));
        return;
    }
    auto& ex = it->second;
    ex.inputTokens += rec.inputTokens;
    ex.outputTokens += rec.outputTokens;
    ex.thinkingTokens += rec.thinkingTokens;
    ex.cacheReadTokens += rec.cacheReadTokens;
    ex.cacheWriteTokens += rec.cacheWriteTokens;
    ex.totalTokens += rec.totalTokens;
    ex.costUsd += rec.costUsd;
    if (!rec.costKnown) ex.costKnown = false;
    ex.runs += (rec.runs > 0 ? rec.runs : 1);
    if (rec.firstEpochSec > 0 && (ex.firstEpochSec == 0 || rec.firstEpochSec < ex.firstEpochSec)) {
        ex.firstEpochSec = rec.firstEpochSec;
    }
    if (rec.lastEpochSec > 0 && (ex.lastEpochSec == 0 || rec.lastEpochSec > ex.lastEpochSec)) {
        ex.lastEpochSec = rec.lastEpochSec;
    }
    if (rec.tzOffsetMin != 0 && ex.tzOffsetMin == 0) {
        ex.tzOffsetMin = rec.tzOffsetMin;
    }
}

static void RunDeferredUsageMaintenance() {
    int64_t pruneEpoch = 0;
    std::vector<std::string> compactMonths;
    const std::wstring currentDir = GetEffectiveDataDirectoryWide();
    {
        std::lock_guard<std::mutex> lock(g_deferredMaintMutex);
        if (g_usageMaintenanceDir != currentDir) {
            // Data directory changed: pending work from the old directory must not run here.
            g_usageMaintenanceDir = currentDir;
            g_pendingPruneEpoch = 0;
            g_pendingCompactMonths.clear();
            g_dailyMaintenanceChecked = false;
            g_lastRecordedYm.clear();
        }
        pruneEpoch = g_pendingPruneEpoch;
        g_pendingPruneEpoch = 0;
        compactMonths.swap(g_pendingCompactMonths);
    }
    if (pruneEpoch > 0) {
        PruneUsageHistory(kUsageDiskRetentionSec, pruneEpoch);
    }
    for (const auto& ym : compactMonths) {
        CompactDailyUsage(ym);
    }
}

// Most recent local occurrence of hh:mm at or before `epoch`.
static int64_t LastRoundBoundary(int64_t epoch, int minutesOfDay) {
    std::tm tm = {};
    time_t t = static_cast<time_t>(epoch);
    if (!LocalTimeFromSec(&t, &tm)) return epoch;
    tm.tm_hour = minutesOfDay / 60;
    tm.tm_min = minutesOfDay % 60;
    tm.tm_sec = 0;
    int64_t boundary = static_cast<int64_t>(std::mktime(&tm));
    if (boundary > epoch) {
        tm.tm_mday -= 1;
        boundary = static_cast<int64_t>(std::mktime(&tm));
    }
    return boundary;
}

// Local midnight of the day containing `epoch`.
static int64_t LocalDayStart(int64_t epoch) {
    std::tm tm = {};
    time_t t = static_cast<time_t>(epoch);
    if (!LocalTimeFromSec(&t, &tm)) return epoch;
    tm.tm_hour = 0;
    tm.tm_min = 0;
    tm.tm_sec = 0;
    return static_cast<int64_t>(std::mktime(&tm));
}

bool SetUsageRoundTime(const std::string& hhmm) {
    if (hhmm.size() != 5 || hhmm[2] != ':') return false;
    auto digits = [&](size_t pos) {
        return std::isdigit(static_cast<unsigned char>(hhmm[pos])) != 0;
    };
    if (!digits(0) || !digits(1) || !digits(3) || !digits(4)) return false;
    int h = (hhmm[0] - '0') * 10 + (hhmm[1] - '0');
    int m = (hhmm[3] - '0') * 10 + (hhmm[4] - '0');
    if (h > 23 || m > 59) return false;
    g_usageRoundMinutes.store(h * 60 + m);
    return true;
}

std::string GetUsageRoundTime() {
    int v = g_usageRoundMinutes.load();
    char buf[8];
    snprintf(buf, sizeof(buf), "%02d:%02d", v / 60, v % 60);
    return buf;
}

void PruneUsageHistory(int64_t retentionSec, int64_t nowSec) {
    if (retentionSec <= 0) retentionSec = kUsageDiskRetentionSec;
    int64_t now = nowSec > 0 ? nowSec : GetNowEpochSec();
    int64_t cutoff = now - retentionSec;
    int64_t roundCutoff = LastRoundBoundary(now, g_usageRoundMinutes.load());
    std::wstring path = UsageHistoryPathWide();

    std::lock_guard<std::mutex> fileLock(g_usageFileMutex);
    g_usageHistoryAppender.Close();
    g_historyFileCache = HistoryFileCache{};
    std::ifstream f(path);
    if (!f) return;

    // Points before the last round boundary (the configured local time, default 05:00) are
    // rounded to their local day and merged per (day, agentType, model). Newer points stay as they are.
    static const char* const kCountFields[] = {
        "inputTokens", "outputTokens", "thinkingTokens",
        "cacheReadTokens", "cacheWriteTokens", "totalTokens"};
    std::map<std::tuple<int64_t, std::string, std::string>, nlohmann::json> rounded;
    std::vector<std::string> keptLines;
    std::string line;
    bool changed = false;
    while (std::getline(f, line)) {
        if (line.empty()) continue;
        auto j = nlohmann::json::parse(line, nullptr, false);
        if (!j.is_object()) continue;
        int64_t epoch = j.value("epochSec", (int64_t)0);
        if (epoch < cutoff) {
            changed = true;
            continue;
        }
        if (epoch >= roundCutoff) {
            keptLines.push_back(line);
            continue;
        }
        int64_t day = LocalDayStart(epoch);
        if (day != epoch) changed = true;
        auto key = std::make_tuple(day, j.value("agentType", std::string()), j.value("model", std::string()));
        auto it = rounded.find(key);
        if (it == rounded.end()) {
            nlohmann::json r = j;
            r["epochSec"] = day;
            rounded.emplace(key, std::move(r));
        } else {
            changed = true;
            nlohmann::json& r = it->second;
            for (const char* name : kCountFields) {
                r[name] = r.value(name, (uint64_t)0) + j.value(name, (uint64_t)0);
            }
            r["costUsd"] = r.value("costUsd", 0.0) + j.value("costUsd", 0.0);
        }
    }
    f.close();

    if (changed) {
        // Rounded (older) points first, then the full-resolution points, keeps the file in time order.
        std::string rewritten;
        for (const auto& kv : rounded) {
            rewritten += kv.second.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
            rewritten += "\n";
        }
        for (const auto& l : keptLines) {
            rewritten += l;
            rewritten += "\n";
        }
        WriteFileAtomicWide(path, rewritten);
    }
}

static std::string DateToLocalStr(int64_t epochSec) {
    if (epochSec <= 0) return "";
    time_t t = static_cast<time_t>(epochSec);
    std::tm tm = {};
    if (!LocalTimeFromSec(&t, &tm)) return "";
    char buf[32] = {};
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d",
                  tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
    return std::string(buf);
}

static std::string NormalizeDateFilter(const std::string& raw, bool isUntil) {
    if (raw.empty()) return "";
    std::string s = raw;
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    if (s.empty()) return "";

    int64_t nowSec = GetNowEpochSec();

    if (s == "today") {
        return DateToLocalStr(nowSec);
    }
    if (s == "yesterday") {
        return DateToLocalStr(nowSec - 86400);
    }

    // Check for month duration, e.g. "12m", "1m", or "1mo"
    if (!s.empty() && (s.back() == 'm' || s.back() == 'M' || (s.size() >= 3 && (s.substr(s.size() - 2) == "mo" || s.substr(s.size() - 2) == "MO")))) {
        size_t suffixLen = (s.back() == 'm' || s.back() == 'M') ? 1 : 2;
        std::string digits = s.substr(0, s.size() - suffixLen);
        bool allDigits = !digits.empty();
        for (char c : digits) {
            if (c < '0' || c > '9') { allDigits = false; break; }
        }
        if (allDigits) {
            try {
                int mCount = std::stoi(digits);
                time_t nowT = static_cast<time_t>(nowSec);
                std::tm curTm = {};
                LocalTimeFromSec(&nowT, &curTm);
                int curY = curTm.tm_year + 1900;
                int curM = curTm.tm_mon + 1;
                int m = curM - mCount;
                int y = curY;
                while (m <= 0) { m += 12; y--; }
                char buf[32];
                std::snprintf(buf, sizeof(buf), "%04d-%02d-01", y, m);
                return std::string(buf);
            } catch (...) {}
        }
    }

    int64_t sec = 0;
    if (ParseDurationToSec(s, sec)) {
        int64_t targetSec = nowSec > sec ? nowSec - sec : 0;
        return DateToLocalStr(targetSec);
    }

    if (IsValidYearMonth(s)) {
        return isUntil ? (s + "-99") : (s + "-01");
    }

    if (s.size() == 10 && s[4] == '-' && s[7] == '-') {
        return s;
    }

    int64_t epoch = ParseTimestampStrToEpoch(s);
    if (epoch > 0) {
        return DateToLocalStr(epoch);
    }

    return s;
}

std::vector<LlmDailyUsageRecord> ReadDailyUsageSummary(const std::string& since, const std::string& until) {
    RunDeferredUsageMaintenance();
    std::wstring dailyDir = GetDailyUsageDirWide();
    std::error_code ec;
    if (!std::filesystem::exists(dailyDir, ec)) {
        return {};
    }

    std::string sinceDate = NormalizeDateFilter(since, false);
    std::string untilDate = NormalizeDateFilter(until, true);
    // Prune month files by name before opening any of them.
    const std::string sinceYm = (sinceDate.size() >= 7 && IsValidYearMonth(sinceDate.substr(0, 7)))
                                    ? sinceDate.substr(0, 7) : "";
    const std::string untilYm = (untilDate.size() >= 7 && IsValidYearMonth(untilDate.substr(0, 7)))
                                    ? untilDate.substr(0, 7) : "";

    std::vector<std::filesystem::path> files;
    for (const auto& entry : std::filesystem::directory_iterator(dailyDir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        if (entry.path().extension() != L".jsonl") continue;
        std::string ym = WideToUtf8(entry.path().stem().wstring());
        if (!IsValidYearMonth(ym)) continue;
        if (!sinceYm.empty() && ym < sinceYm) continue;
        if (!untilYm.empty() && ym > untilYm) continue;
        files.push_back(entry.path());
    }
    std::sort(files.begin(), files.end());

    DailyUsageAggMap agg;

    std::lock_guard<std::mutex> fileLock(g_usageFileMutex);
    for (const auto& filePath : files) {
        const std::wstring widePath = filePath.wstring();
        const FileStamp stamp = GetFileStampWide(widePath);
        if (!stamp.exists) continue;

        DailyUsageAggMap* monthAgg = nullptr;
        auto cached = g_dailyMonthCache.find(widePath);
        if (cached != g_dailyMonthCache.end() && cached->second.stamp == stamp) {
            monthAgg = &cached->second.agg;
        } else {
            DailyUsageAggMap parsedAgg;
            std::ifstream in(filePath);
            if (!in) continue;
            std::string line;
            while (std::getline(in, line)) {
                if (line.empty()) continue;
                auto j = nlohmann::json::parse(line, nullptr, false);
                if (!j.is_object()) continue;
                LlmDailyUsageRecord rec;
                if (!ParseDailyUsageRecordJson(j, rec)) continue;
                AccumulateDailyUsage(parsedAgg, std::move(rec));
            }
            in.close();
            DailyMonthCacheEntry entry;
            entry.stamp = GetFileStampWide(widePath);
            entry.agg = std::move(parsedAgg);
            cached = g_dailyMonthCache.insert_or_assign(widePath, std::move(entry)).first;
            monthAgg = &cached->second.agg;
        }

        for (const auto& kv : *monthAgg) {
            const LlmDailyUsageRecord& rec = kv.second;
            if (!sinceDate.empty() && rec.date < sinceDate) continue;
            if (!untilDate.empty() && rec.date > untilDate) continue;
            AccumulateDailyUsage(agg, rec);
        }
    }

    std::vector<LlmDailyUsageRecord> result;
    result.reserve(agg.size());
    for (auto& kv : agg) {
        result.push_back(std::move(kv.second));
    }
    return result;
}

LlmUsageStatsResult QueryUsageStats(const LlmUsageStatsOptions& options) {
    LlmUsageStatsResult res;
    res.since = options.since;
    res.until = options.until;
    res.groupBy = options.groupBy;

    std::string gb = options.groupBy;
    for (char& c : gb) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

    if (!gb.empty() && gb != "day" && gb != "month" && gb != "engine" && gb != "model" && gb != "role" && gb != "date") {
        res.ok = false;
        res.error = "Invalid groupBy: '" + options.groupBy + "'. Must be one of: day, month, engine, model, role.";
        return res;
    }

    auto dailyRecords = ReadDailyUsageSummary(options.since, options.until);

    for (const auto& rec : dailyRecords) {
        res.totalInputTokens += rec.inputTokens;
        res.totalOutputTokens += rec.outputTokens;
        res.totalThinkingTokens += rec.thinkingTokens;
        res.totalCacheReadTokens += rec.cacheReadTokens;
        res.totalCacheWriteTokens += rec.cacheWriteTokens;
        res.totalTokens += rec.totalTokens;
        res.totalCostUsd += rec.costUsd;
        if (!rec.costKnown) res.costKnown = false;
        res.totalRuns += rec.runs;
        if (rec.firstEpochSec > 0 && (res.firstEpochSec == 0 || rec.firstEpochSec < res.firstEpochSec)) {
            res.firstEpochSec = rec.firstEpochSec;
        }
        if (rec.lastEpochSec > 0 && (res.lastEpochSec == 0 || rec.lastEpochSec > res.lastEpochSec)) {
            res.lastEpochSec = rec.lastEpochSec;
        }
    }

    if (gb.empty()) {
        res.records = std::move(dailyRecords);
    } else {
        std::map<std::string, LlmUsageStatsGroup> groupMap;
        for (const auto& rec : dailyRecords) {
            std::string groupKey;
            if (gb == "day" || gb == "date") {
                groupKey = rec.date;
            } else if (gb == "month") {
                groupKey = rec.date.size() >= 7 ? rec.date.substr(0, 7) : rec.date;
            } else if (gb == "engine") {
                groupKey = rec.engine.empty() ? "(unknown)" : rec.engine;
            } else if (gb == "model") {
                groupKey = rec.model.empty() ? "(unknown)" : rec.model;
            } else if (gb == "role") {
                groupKey = rec.role.empty() ? "(unknown)" : rec.role;
            }

            auto it = groupMap.find(groupKey);
            if (it == groupMap.end()) {
                LlmUsageStatsGroup g;
                g.key = groupKey;
                if (gb == "day" || gb == "date") g.date = groupKey;
                else if (gb == "month") g.month = groupKey;
                else if (gb == "engine") g.engine = groupKey;
                else if (gb == "model") g.model = groupKey;
                else if (gb == "role") g.role = groupKey;

                g.inputTokens = rec.inputTokens;
                g.outputTokens = rec.outputTokens;
                g.thinkingTokens = rec.thinkingTokens;
                g.cacheReadTokens = rec.cacheReadTokens;
                g.cacheWriteTokens = rec.cacheWriteTokens;
                g.totalTokens = rec.totalTokens;
                g.costUsd = rec.costUsd;
                g.costKnown = rec.costKnown;
                g.runs = rec.runs;
                g.firstEpochSec = rec.firstEpochSec;
                g.lastEpochSec = rec.lastEpochSec;
                groupMap.emplace(groupKey, std::move(g));
            } else {
                auto& g = it->second;
                g.inputTokens += rec.inputTokens;
                g.outputTokens += rec.outputTokens;
                g.thinkingTokens += rec.thinkingTokens;
                g.cacheReadTokens += rec.cacheReadTokens;
                g.cacheWriteTokens += rec.cacheWriteTokens;
                g.totalTokens += rec.totalTokens;
                g.costUsd += rec.costUsd;
                if (!rec.costKnown) g.costKnown = false;
                g.runs += rec.runs;
                if (rec.firstEpochSec > 0 && (g.firstEpochSec == 0 || rec.firstEpochSec < g.firstEpochSec)) {
                    g.firstEpochSec = rec.firstEpochSec;
                }
                if (rec.lastEpochSec > 0 && (g.lastEpochSec == 0 || rec.lastEpochSec > g.lastEpochSec)) {
                    g.lastEpochSec = rec.lastEpochSec;
                }
            }
        }

        res.groups.reserve(groupMap.size());
        for (auto& kv : groupMap) {
            res.groups.push_back(std::move(kv.second));
        }
    }

    return res;
}

nlohmann::json UsageStatsResultToJson(const LlmUsageStatsResult& res) {
    nlohmann::json j;
    j["ok"] = res.ok;
    if (!res.ok) {
        j["error"] = res.error;
        return j;
    }
    if (!res.since.empty()) j["since"] = res.since;
    if (!res.until.empty()) j["until"] = res.until;
    if (!res.groupBy.empty()) j["groupBy"] = res.groupBy;

    nlohmann::json totals;
    totals["inputTokens"] = res.totalInputTokens;
    totals["outputTokens"] = res.totalOutputTokens;
    totals["thinkingTokens"] = res.totalThinkingTokens;
    totals["cacheReadTokens"] = res.totalCacheReadTokens;
    totals["cacheWriteTokens"] = res.totalCacheWriteTokens;
    totals["totalTokens"] = res.totalTokens;
    totals["costUsd"] = res.totalCostUsd;
    if (!res.costKnown) totals["costKnown"] = false;
    totals["runs"] = res.totalRuns;
    totals["firstEpochSec"] = res.firstEpochSec;
    totals["lastEpochSec"] = res.lastEpochSec;
    j["totals"] = totals;

    if (!res.groups.empty() || !res.groupBy.empty()) {
        nlohmann::json groups = nlohmann::json::array();
        for (const auto& g : res.groups) {
            nlohmann::json gj;
            gj["key"] = g.key;
            if (!g.date.empty()) gj["date"] = g.date;
            if (!g.month.empty()) gj["month"] = g.month;
            if (!g.engine.empty()) gj["engine"] = g.engine;
            if (!g.model.empty()) gj["model"] = g.model;
            if (!g.role.empty()) gj["role"] = g.role;
            gj["inputTokens"] = g.inputTokens;
            gj["outputTokens"] = g.outputTokens;
            gj["thinkingTokens"] = g.thinkingTokens;
            gj["cacheReadTokens"] = g.cacheReadTokens;
            gj["cacheWriteTokens"] = g.cacheWriteTokens;
            gj["totalTokens"] = g.totalTokens;
            gj["costUsd"] = g.costUsd;
            if (!g.costKnown) gj["costKnown"] = false;
            gj["runs"] = g.runs;
            gj["firstEpochSec"] = g.firstEpochSec;
            gj["lastEpochSec"] = g.lastEpochSec;
            groups.push_back(gj);
        }
        j["groups"] = groups;
    } else {
        nlohmann::json recs = nlohmann::json::array();
        for (const auto& r : res.records) {
            recs.push_back(DailyUsageRecordToJson(r));
        }
        j["records"] = recs;
    }

    return j;
}

static std::string FormatNumberWithCommas(uint64_t val) {
    std::string s = std::to_string(val);
    int insertPos = static_cast<int>(s.length()) - 3;
    while (insertPos > 0) {
        s.insert(insertPos, ",");
        insertPos -= 3;
    }
    return s;
}

// Cost cell for the text table: "unknown" when the price is not known, never a fake $0.0000.
static std::string FormatCostCell(double costUsd, bool costKnown) {
    if (!costKnown) return "unknown";
    std::ostringstream oss;
    oss << "$" << std::fixed << std::setprecision(4) << costUsd;
    return oss.str();
}

static std::string FormatAvgPerRun(uint64_t totalTokens, uint64_t runs) {
    if (runs == 0) return "-";
    return FormatNumberWithCommas(totalTokens / runs);
}

std::string FormatUsageStatsTable(const LlmUsageStatsResult& res) {
    if (!res.ok) {
        return "Error: " + res.error + "\n";
    }
    if (res.records.empty() && res.groups.empty()) {
        return "No usage records found.\n";
    }

    std::ostringstream oss;
    oss << "LLM Usage Statistics";
    if (!res.since.empty() || !res.until.empty() || !res.groupBy.empty()) {
        oss << " (";
        bool first = true;
        if (!res.since.empty()) {
            oss << "since: " << res.since;
            first = false;
        }
        if (!res.until.empty()) {
            if (!first) oss << ", ";
            oss << "until: " << res.until;
            first = false;
        }
        if (!res.groupBy.empty()) {
            if (!first) oss << ", ";
            oss << "groupBy: " << res.groupBy;
        }
        oss << ")";
    }
    oss << "\n\n";

    if (!res.groups.empty()) {
        std::string keyHeader = "Key";
        if (res.groupBy == "day" || res.groupBy == "date") keyHeader = "Date";
        else if (res.groupBy == "month") keyHeader = "Month";
        else if (res.groupBy == "engine") keyHeader = "Engine";
        else if (res.groupBy == "model") keyHeader = "Model";
        else if (res.groupBy == "role") keyHeader = "Role";
        const bool showAvg = (res.groupBy == "role");

        oss << std::left << std::setw(16) << keyHeader
            << std::right << std::setw(8) << "Runs"
            << std::setw(14) << "Input"
            << std::setw(14) << "Output"
            << std::setw(14) << "Thinking"
            << std::setw(16) << "Total Tokens"
            << std::setw(14) << "Cost (USD)";
        if (showAvg) oss << std::setw(14) << "Avg/Run";
        oss << "\n";
        oss << std::string(showAvg ? 96 : 82, '-') << "\n";

        for (const auto& g : res.groups) {
            oss << std::left << std::setw(16) << g.key
                << std::right << std::setw(8) << g.runs
                << std::setw(14) << FormatNumberWithCommas(g.inputTokens)
                << std::setw(14) << FormatNumberWithCommas(g.outputTokens)
                << std::setw(14) << FormatNumberWithCommas(g.thinkingTokens)
                << std::setw(16) << FormatNumberWithCommas(g.totalTokens)
                << std::setw(14) << FormatCostCell(g.costUsd, g.costKnown);
            if (showAvg) oss << std::setw(14) << FormatAvgPerRun(g.totalTokens, g.runs);
            oss << "\n";
        }
        oss << std::string(showAvg ? 96 : 82, '-') << "\n";

        oss << std::left << std::setw(16) << "Total"
            << std::right << std::setw(8) << res.totalRuns
            << std::setw(14) << FormatNumberWithCommas(res.totalInputTokens)
            << std::setw(14) << FormatNumberWithCommas(res.totalOutputTokens)
            << std::setw(14) << FormatNumberWithCommas(res.totalThinkingTokens)
            << std::setw(16) << FormatNumberWithCommas(res.totalTokens)
            << std::setw(14) << FormatCostCell(res.totalCostUsd, res.costKnown);
        if (showAvg) oss << std::setw(14) << FormatAvgPerRun(res.totalTokens, res.totalRuns);
        oss << "\n";
    } else {
        oss << std::left << std::setw(12) << "Date"
            << std::setw(12) << "Engine"
            << std::setw(24) << "Model"
            << std::right << std::setw(6) << "Runs"
            << std::setw(14) << "Input"
            << std::setw(12) << "Output"
            << std::setw(14) << "Total Tokens"
            << std::setw(12) << "Cost (USD)" << "\n";
        oss << std::string(96, '-') << "\n";

        for (const auto& r : res.records) {
            oss << std::left << std::setw(12) << r.date
                << std::setw(12) << r.engine
                << std::setw(24) << r.model
                << std::right << std::setw(6) << r.runs
                << std::setw(14) << FormatNumberWithCommas(r.inputTokens)
                << std::setw(12) << FormatNumberWithCommas(r.outputTokens)
                << std::setw(14) << FormatNumberWithCommas(r.totalTokens)
                << std::setw(12) << FormatCostCell(r.costUsd, r.costKnown) << "\n";
        }
        oss << std::string(96, '-') << "\n";

        oss << std::left << std::setw(48) << "Total"
            << std::right << std::setw(6) << res.totalRuns
            << std::setw(14) << FormatNumberWithCommas(res.totalInputTokens)
            << std::setw(12) << FormatNumberWithCommas(res.totalOutputTokens)
            << std::setw(14) << FormatNumberWithCommas(res.totalTokens)
            << std::setw(12) << FormatCostCell(res.totalCostUsd, res.costKnown) << "\n";
    }

    return oss.str();
}

static std::string CsvEscapeField(const std::string& s) {
    bool needQuote = false;
    for (char c : s) {
        if (c == ',' || c == '"' || c == '\n' || c == '\r') {
            needQuote = true;
            break;
        }
    }
    if (!needQuote) return s;
    std::string out = "\"";
    for (char c : s) {
        if (c == '"') out += "\"\"";
        else out += c;
    }
    out += "\"";
    return out;
}

std::string FormatUsageStatsCsv(const LlmUsageStatsResult& res) {
    std::ostringstream oss;
    std::string gb = res.groupBy;
    for (char& c : gb) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

    if (!gb.empty() && gb != "date" && !res.groups.empty()) {
        std::string colName = (gb == "day") ? "date" : gb;
        oss << colName << ",inputTokens,outputTokens,thinkingTokens,cacheReadTokens,cacheWriteTokens,totalTokens,costUsd,costKnown,runs,firstEpochSec,lastEpochSec\n";
        for (const auto& g : res.groups) {
            oss << CsvEscapeField(g.key) << ","
                << g.inputTokens << ","
                << g.outputTokens << ","
                << g.thinkingTokens << ","
                << g.cacheReadTokens << ","
                << g.cacheWriteTokens << ","
                << g.totalTokens << ","
                << std::fixed << std::setprecision(6) << g.costUsd << ","
                << (g.costKnown ? "true" : "false") << ","
                << g.runs << ","
                << g.firstEpochSec << ","
                << g.lastEpochSec << "\n";
        }
    } else {
        oss << "date,tzOffsetMin,engine,model,inputTokens,outputTokens,thinkingTokens,cacheReadTokens,cacheWriteTokens,totalTokens,costUsd,costKnown,runs,firstEpochSec,lastEpochSec,role,cardId\n";
        for (const auto& r : res.records) {
            oss << CsvEscapeField(r.date) << ","
                << r.tzOffsetMin << ","
                << CsvEscapeField(r.engine) << ","
                << CsvEscapeField(r.model) << ","
                << r.inputTokens << ","
                << r.outputTokens << ","
                << r.thinkingTokens << ","
                << r.cacheReadTokens << ","
                << r.cacheWriteTokens << ","
                << r.totalTokens << ","
                << std::fixed << std::setprecision(6) << r.costUsd << ","
                << (r.costKnown ? "true" : "false") << ","
                << r.runs << ","
                << r.firstEpochSec << ","
                << r.lastEpochSec << ","
                << CsvEscapeField(r.role.empty() ? "(unknown)" : r.role) << ","
                << CsvEscapeField(r.cardId) << "\n";
        }
    }
    return oss.str();
}

LlmUsageCompactResult CompactDailyUsage(const std::string& yearMonth) {
    LlmUsageCompactResult result;
    std::wstring dailyDir = GetDailyUsageDirWide();
    std::error_code ec;
    if (!std::filesystem::exists(dailyDir, ec)) {
        return result;
    }

    std::vector<std::filesystem::path> targetFiles;
    if (!yearMonth.empty()) {
        if (!IsValidYearMonth(yearMonth)) {
            result.ok = false;
            result.error = "Invalid yearMonth format: '" + yearMonth + "'. Expected YYYY-MM.";
            return result;
        }
        std::filesystem::path p(GetDailyUsagePathWide(yearMonth));
        if (std::filesystem::exists(p, ec) && std::filesystem::is_regular_file(p, ec)) {
            targetFiles.push_back(p);
        } else {
            return result;
        }
    } else {
        for (const auto& entry : std::filesystem::directory_iterator(dailyDir, ec)) {
            if (!entry.is_regular_file(ec)) continue;
            if (entry.path().extension() == L".jsonl") {
                targetFiles.push_back(entry.path());
            }
        }
        std::sort(targetFiles.begin(), targetFiles.end());
    }

    // Same key as AccumulateDailyUsage: role and cardId must survive compaction.
    struct RecordKey {
        std::string date;
        std::string engine;
        std::string model;
        std::string role;
        std::string cardId;
        bool operator<(const RecordKey& o) const {
            if (date != o.date) return date < o.date;
            if (engine != o.engine) return engine < o.engine;
            if (model != o.model) return model < o.model;
            if (role != o.role) return role < o.role;
            return cardId < o.cardId;
        }
    };

    std::lock_guard<std::mutex> fileLock(g_usageFileMutex);
    for (const auto& filePath : targetFiles) {
        result.filesProcessed++;
        std::ifstream in(filePath, std::ios::binary);
        if (!in) continue;

        std::string fileData((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        in.close();

        uint64_t fileBytesBefore = static_cast<uint64_t>(fileData.size());
        std::istringstream stream(fileData);
        std::string line;
        uint64_t linesInFile = 0;
        std::map<RecordKey, LlmDailyUsageRecord> agg;

        while (std::getline(stream, line)) {
            if (line.empty()) continue;
            linesInFile++;
            auto j = nlohmann::json::parse(line, nullptr, false);
            if (!j.is_object()) continue;
            LlmDailyUsageRecord rec;
            if (!ParseDailyUsageRecordJson(j, rec)) continue;

            RecordKey key{rec.date, rec.engine, rec.model, rec.role, rec.cardId};
            auto it = agg.find(key);
            if (it == agg.end()) {
                if (rec.runs == 0) rec.runs = 1;
                agg.emplace(key, std::move(rec));
            } else {
                auto& ex = it->second;
                ex.inputTokens += rec.inputTokens;
                ex.outputTokens += rec.outputTokens;
                ex.thinkingTokens += rec.thinkingTokens;
                ex.cacheReadTokens += rec.cacheReadTokens;
                ex.cacheWriteTokens += rec.cacheWriteTokens;
                ex.totalTokens += rec.totalTokens;
                ex.costUsd += rec.costUsd;
                if (!rec.costKnown) {
                    ex.costKnown = false;
                }
                ex.runs += (rec.runs > 0 ? rec.runs : 1);
                if (rec.firstEpochSec > 0 && (ex.firstEpochSec == 0 || rec.firstEpochSec < ex.firstEpochSec)) {
                    ex.firstEpochSec = rec.firstEpochSec;
                }
                if (rec.lastEpochSec > 0 && (ex.lastEpochSec == 0 || rec.lastEpochSec > ex.lastEpochSec)) {
                    ex.lastEpochSec = rec.lastEpochSec;
                }
                if (rec.tzOffsetMin != 0 && ex.tzOffsetMin == 0) {
                    ex.tzOffsetMin = rec.tzOffsetMin;
                }
            }
        }

        result.linesBefore += linesInFile;
        result.linesAfter += agg.size();

        if (linesInFile > agg.size()) {
            std::string compactedData;
            for (const auto& kv : agg) {
                compactedData += DailyUsageRecordToJson(kv.second).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
                compactedData += "\n";
            }
            if (g_dailyUsageAppender.IsOpen() && g_dailyUsageAppender.Path() == filePath.wstring()) {
                g_dailyUsageAppender.Close();
            }
            WriteFileAtomicWide(filePath.wstring(), compactedData);
            g_dailyMonthCache.erase(filePath.wstring());
            result.filesCompacted++;
            uint64_t fileBytesAfter = static_cast<uint64_t>(compactedData.size());
            if (fileBytesBefore > fileBytesAfter) {
                result.bytesSaved += (fileBytesBefore - fileBytesAfter);
            }
        }
    }

    return result;
}

void RecordLlmUsagePoint(int64_t epochSec, const LlmUsagePoint& point) {
    g_recordCalls++;
    if (point.totalTokens == 0 && point.inputTokens == 0 && point.outputTokens == 0 &&
        point.thinkingTokens == 0 && point.cacheReadTokens == 0 && point.cacheWriteTokens == 0 &&
        point.costUsd <= 0.0) {
        return;
    }
    if (epochSec <= 0) {
        epochSec = GetNowEpochSec();
    }
    LlmUsagePoint p = point;
    p.epochSec = epochSec;
    bool persistHistory = false;
    bool persistDaily = false;
    {
        std::lock_guard<std::mutex> lock(g_usageHistoryMutex);
        LoadUsageHistoryLocked();
        g_usageHistory.push_back(p);
        int64_t cutoff = epochSec - kUsageRetentionSec;
        while (!g_usageHistory.empty() && g_usageHistory.front().epochSec < cutoff) {
            g_usageHistory.pop_front();
        }
        while (g_usageHistory.size() > kMaxUsagePoints) {
            g_usageHistory.pop_front();
        }
        persistHistory = g_usageHistoryPersist;
        persistDaily = g_dailyUsagePersist;
    }
    if (persistHistory) {
        int64_t lastPrune = g_lastUsagePruneSec.load();
        if (lastPrune == 0 || std::abs(p.epochSec - lastPrune) >= 3600) {
            g_lastUsagePruneSec.store(p.epochSec);
            // Do the prune on the reader side, not while ingesting a chunk.
            std::lock_guard<std::mutex> lock(g_deferredMaintMutex);
            if (g_pendingPruneEpoch == 0) g_pendingPruneEpoch = p.epochSec;
        }

        nlohmann::json j;
        j["epochSec"] = p.epochSec;
        j["inputTokens"] = p.inputTokens;
        j["outputTokens"] = p.outputTokens;
        j["thinkingTokens"] = p.thinkingTokens;
        j["cacheReadTokens"] = p.cacheReadTokens;
        j["cacheWriteTokens"] = p.cacheWriteTokens;
        j["totalTokens"] = p.totalTokens;
        j["costUsd"] = p.costUsd;
        j["agentType"] = p.agentType;
        j["model"] = p.model;
        if (!p.role.empty()) j["role"] = p.role;
        if (!p.cardId.empty()) j["cardId"] = p.cardId;
        std::string text = j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
        std::lock_guard<std::mutex> fileLock(g_usageFileMutex);
        std::wstring historyPath = UsageHistoryPathWide();
        if (!g_usageHistoryAppender.IsOpen() || g_usageHistoryAppender.Path() != historyPath) {
            g_usageHistoryAppender.Open(historyPath);
        }
        if (!g_usageHistoryAppender.Append(text)) {
            AppendToLogFileWide(historyPath, text);
        }
    }
    if (persistDaily) {
        std::tm local = {};
        time_t t = static_cast<time_t>(p.epochSec);
        if (!LocalTimeFromSec(&t, &local)) {
            local.tm_year = 70;
            local.tm_mon = 0;
            local.tm_mday = 1;
        }
        char dateBuf[32] = {};
        std::snprintf(dateBuf, sizeof(dateBuf), "%04d-%02d-%02d",
                      local.tm_year + 1900, local.tm_mon + 1, local.tm_mday);
        char ymBuf[16] = {};
        std::snprintf(ymBuf, sizeof(ymBuf), "%04d-%02d",
                      local.tm_year + 1900, local.tm_mon + 1);

        std::string currentYm(ymBuf);
        {
            std::lock_guard<std::mutex> lock(g_deferredMaintMutex);
            const std::wstring currentDir = GetEffectiveDataDirectoryWide();
            if (g_usageMaintenanceDir != currentDir) {
                g_usageMaintenanceDir = currentDir;
                g_pendingPruneEpoch = 0;
                g_pendingCompactMonths.clear();
                g_dailyMaintenanceChecked = false;
                g_lastRecordedYm.clear();
            }
            if (!g_dailyMaintenanceChecked) {
                g_dailyMaintenanceChecked = true;
                std::wstring dailyDir = GetDailyUsageDirWide();
                std::error_code ec;
                if (std::filesystem::exists(dailyDir, ec)) {
                    for (const auto& entry : std::filesystem::directory_iterator(dailyDir, ec)) {
                        if (entry.is_regular_file(ec) && entry.path().extension() == L".jsonl") {
                            std::string stem = WideToUtf8(entry.path().stem().wstring());
                            if (IsValidYearMonth(stem) && stem < currentYm) {
                                g_pendingCompactMonths.push_back(stem);
                            }
                        }
                    }
                }
            } else if (!g_lastRecordedYm.empty() && g_lastRecordedYm != currentYm) {
                g_pendingCompactMonths.push_back(g_lastRecordedYm);
            }
            g_lastRecordedYm = currentYm;
        }

        std::tm asLocal = local;
        std::tm asUtc = local;
        std::time_t localEpoch = std::mktime(&asLocal);
        int64_t utcEpoch = UtcTimeFromTm(&asUtc);
        int64_t offsetSec = utcEpoch - static_cast<int64_t>(localEpoch);
        int tzOffsetMin = static_cast<int>(offsetSec / 60);

        LlmDailyUsageRecord rec;
        rec.schema = "hancho.usage.day/1";
        rec.date = dateBuf;
        rec.tzOffsetMin = tzOffsetMin;
        rec.engine = p.agentType;
        rec.model = p.model;
        rec.role = p.role;
        rec.cardId = p.cardId;
        rec.inputTokens = p.inputTokens;
        rec.outputTokens = p.outputTokens;
        rec.thinkingTokens = p.thinkingTokens;
        rec.cacheReadTokens = p.cacheReadTokens;
        rec.cacheWriteTokens = p.cacheWriteTokens;
        rec.totalTokens = p.totalTokens;
        rec.costUsd = p.costUsd;
        rec.costKnown = (p.costUsd > 0.0 || (EngineReportsCost(p.agentType) && p.totalTokens == 0));
        rec.runs = 1;
        rec.firstEpochSec = p.epochSec;
        rec.lastEpochSec = p.epochSec;

        std::string dailyText = DailyUsageRecordToJson(rec).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
        std::wstring dailyDir = GetDailyUsageDirWide();
        EnsureDirectoryWide(dailyDir);
        std::wstring dailyPath = GetDailyUsagePathWide(ymBuf);
        std::lock_guard<std::mutex> fileLock(g_usageFileMutex);
        if (!g_dailyUsageAppender.IsOpen() || g_dailyUsageAppender.Path() != dailyPath) {
            g_dailyUsageAppender.Open(dailyPath);
        }
        const FileStamp preStamp = GetFileStampWide(dailyPath);
        if (!g_dailyUsageAppender.Append(dailyText)) {
            AppendToLogFileWide(dailyPath, dailyText);
        }
        const FileStamp postStamp = GetFileStampWide(dailyPath);
        auto cached = g_dailyMonthCache.find(dailyPath);
        if (cached != g_dailyMonthCache.end() && cached->second.stamp == preStamp) {
            AccumulateDailyUsage(cached->second.agg, rec);
            cached->second.stamp = postStamp;
        } else if (cached != g_dailyMonthCache.end()) {
            // The file changed behind the cache's back; force a reload on the next read.
            g_dailyMonthCache.erase(cached);
        }
    }
}

void SetUsageHistoryPersistence(bool enabled) {
    bool shouldPrune = false;
    {
        std::lock_guard<std::mutex> lock(g_usageHistoryMutex);
        const std::wstring currentPath = UsageHistoryPathWide();
        if (enabled == g_usageHistoryPersist &&
            (!enabled || (g_usageHistoryLoaded && g_usageHistoryLoadedPath == currentPath))) {
            return;
        }
        g_usageHistoryPersist = enabled;
        if (enabled) {
            // Reload from disk so the persisted file remains authoritative; any points
            // recorded in memory while persistence was off are discarded.
            g_usageHistoryLoaded = false;
            LoadUsageHistoryLocked();
            shouldPrune = true;
        }
    }
    if (shouldPrune) {
        PruneUsageHistory(kUsageDiskRetentionSec);
    }
}

bool IsUsageHistoryPersistence() {
    std::lock_guard<std::mutex> lock(g_usageHistoryMutex);
    return g_usageHistoryPersist;
}

uint64_t GetLlmUsageRecordCalls() { return g_recordCalls; }

// Event retention for every stream tracker (see llm_stream.h).
static std::atomic<int64_t> g_llmMaxEvents{kDefaultLlmMaxEvents};

int64_t ClampLlmMaxEvents(int64_t requested) {
    if (requested == -1) return -1;
    if (requested < kMinLlmMaxEvents) return kMinLlmMaxEvents;
    if (requested > kMaxLlmMaxEvents) return kMaxLlmMaxEvents;
    return requested;
}

void SetLlmMaxEvents(int64_t requested) { g_llmMaxEvents.store(ClampLlmMaxEvents(requested)); }
int64_t GetLlmMaxEvents() { return g_llmMaxEvents.load(); }
std::vector<LlmUsagePoint> GetLlmUsageHistory(int64_t sinceEpochSec) {
    std::lock_guard<std::mutex> lock(g_usageHistoryMutex);
    LoadUsageHistoryLocked();
    std::vector<LlmUsagePoint> out;
    out.reserve(g_usageHistory.size());
    for (const auto& p : g_usageHistory) {
        if (p.epochSec >= sinceEpochSec) out.push_back(p);
    }
    return out;
}

// Reads usage_history.jsonl directly for sinceEpochSec <= epochSec < untilEpochSec.
// Used for the older part of a range while the newer part comes from memory.
std::vector<LlmUsagePoint> ReadUsageHistoryFile(int64_t sinceEpochSec, int64_t untilEpochSec) {
    std::vector<LlmUsagePoint> out;
    if (untilEpochSec <= sinceEpochSec) return out;
    RunDeferredUsageMaintenance();
    std::lock_guard<std::mutex> fileLock(g_usageFileMutex);
    const std::wstring path = UsageHistoryPathWide();
    const FileStamp stamp = GetFileStampWide(path);
    if (!stamp.exists) {
        if (g_historyFileCache.path == path) g_historyFileCache = HistoryFileCache{};
        return out;
    }

    HistoryFileCache& cache = g_historyFileCache;
    if (cache.path != path || !cache.valid || stamp.sizeBytes < cache.consumedOffset) {
        // New path or the file shrank / was rewritten: start over.
        const std::wstring keepPath = path;
        cache = HistoryFileCache{};
        cache.path = keepPath;
    }

    if (!cache.valid || cache.stamp != stamp) {
        std::filesystem::path fsPath(path);
        std::ifstream f(fsPath, std::ios::binary);
        if (f) {
            f.seekg(static_cast<std::streamoff>(cache.consumedOffset), std::ios::beg);
            std::string chunk((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            f.close();
            size_t pos = 0;
            while (pos < chunk.size()) {
                size_t nl = chunk.find('\n', pos);
                if (nl == std::string::npos) break;  // incomplete trailing line: wait for more bytes
                size_t len = nl - pos;
                if (len > 0 && chunk[pos + len - 1] == '\r') --len;
                if (len > 0) {
                    auto j = nlohmann::json::parse(chunk.data() + pos, chunk.data() + pos + len, nullptr, false);
                    if (j.is_object()) {
                        LlmUsagePoint p;
                        p.epochSec = j.value("epochSec", (int64_t)0);
                        if (p.epochSec > 0) {
                            p.inputTokens = j.value("inputTokens", (uint64_t)0);
                            p.outputTokens = j.value("outputTokens", (uint64_t)0);
                            p.thinkingTokens = j.value("thinkingTokens", (uint64_t)0);
                            p.cacheReadTokens = j.value("cacheReadTokens", (uint64_t)0);
                            p.cacheWriteTokens = j.value("cacheWriteTokens", (uint64_t)0);
                            p.totalTokens = j.value("totalTokens", (uint64_t)0);
                            p.costUsd = j.value("costUsd", 0.0);
                            p.agentType = j.value("agentType", std::string());
                            p.model = j.value("model", std::string());
                            p.role = j.value("role", std::string());
                            p.cardId = j.value("cardId", std::string());
                            cache.points.push_back(std::move(p));
                        }
                    }
                }
                pos = nl + 1;
            }
            cache.consumedOffset += pos;
        }
        cache.valid = true;
        cache.stamp = GetFileStampWide(path);
    }

    out.reserve(cache.points.size());
    for (const auto& p : cache.points) {
        if (p.epochSec < sinceEpochSec || p.epochSec >= untilEpochSec) continue;
        out.push_back(p);
    }
    return out;
}

static std::string ReadAgyModelFromTranscript(const std::string& conversationId) {
    if (conversationId.empty()) return "";
    const char* home = std::getenv("USERPROFILE");
    if (!home) home = std::getenv("HOME");
    if (!home) return "";
    std::string pathStr = std::string(home) + "/.gemini/antigravity-cli/brain/" + conversationId +
                          "/.system_generated/logs/chunks/transcript/00000000.jsonl";
    std::filesystem::path path(pathStr);
#ifdef _WIN32
    const std::wstring widePath = path.wstring();
#else
    const std::wstring widePath = Utf8ToWide(path.string());
#endif
    const FileStamp current = GetFileStampWide(widePath);
    if (!current.exists) return "";

    struct AgyScanCache {
        FileStamp stamp;
        uint64_t offset = 0;
        std::string pending;
        std::string model;
        bool valid = false;
    };
    static std::mutex cacheMutex;
    static std::map<std::string, AgyScanCache> caches;
    std::lock_guard<std::mutex> lock(cacheMutex);
    AgyScanCache& cache = caches[pathStr];
    if (!cache.valid || current.sizeBytes < cache.offset) {
        cache = AgyScanCache{};
        cache.valid = true;
    }
    if (cache.stamp != current) {
        std::ifstream f(path, std::ios::binary);
        if (f) {
            f.seekg(static_cast<std::streamoff>(cache.offset), std::ios::beg);
            std::string chunk((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            if (!chunk.empty()) {
                cache.offset += chunk.size();
                cache.pending += chunk;
                size_t pos = 0;
                while (true) {
                    size_t nl = cache.pending.find('\n', pos);
                    if (nl == std::string::npos) break;
                    std::string_view line(cache.pending.data() + pos, nl - pos);
                    pos = nl + 1;
                    size_t p = line.find("Model Selection");
                    if (p == std::string_view::npos) continue;
                    size_t fromPos = line.find("from ", p);
                    if (fromPos == std::string_view::npos) continue;
                    size_t toPos = line.find(" to ", fromPos);
                    if (toPos == std::string_view::npos) continue;
                    size_t start = toPos + 4;
                    size_t end = line.find(". ", start);
                    if (end == std::string_view::npos) end = line.size();
                    std::string_view model = line.substr(start, end - start);
                    while (!model.empty() && model.back() == ' ') model.remove_suffix(1);
                    if (!model.empty()) cache.model.assign(model.data(), model.size());
                }
                if (pos > 0) cache.pending.erase(0, pos);
            }
        }
        cache.stamp = GetFileStampWide(widePath);
    }
    return cache.model;
}

// Value of "key=" up to the next space in a logfmt line (key must start the line or follow a space).
static std::string_view LogfmtValueView(std::string_view line, std::string_view key) {
    size_t pos = 0;
    while ((pos = line.find(key, pos)) != std::string_view::npos) {
        bool boundary = (pos == 0 || line[pos - 1] == ' ');
        size_t after = pos + key.size();
        if (boundary && after < line.size() && line[after] == '=') {
            size_t start = after + 1;
            size_t end = line.find_first_of(" \r\n", start);
            if (end == std::string_view::npos) end = line.size();
            std::string_view v = line.substr(start, end - start);
            if (v.size() >= 2 && v.front() == '"' && v.back() == '"') v = v.substr(1, v.size() - 2);
            return v;
        }
        pos = after;
    }
    return {};
}

std::string FindOpenCodeModelInLog(const std::string& logText, const std::string& sessionId) {
    std::string found;
    size_t start = 0;
    while (start < logText.size()) {
        size_t end = logText.find('\n', start);
        if (end == std::string::npos) end = logText.size();
        std::string_view line(logText.data() + start, end - start);
        start = end + 1;
        if (line.find("message=stream") == std::string_view::npos) continue;
        if (LogfmtValueView(line, "message") != "stream") continue;
        if (LogfmtValueView(line, "small") == "true") continue;
        if (!sessionId.empty() && LogfmtValueView(line, "session.id") != sessionId) continue;
        std::string_view model = LogfmtValueView(line, "modelID");
        if (model.empty() || model == "undefined") continue;
        std::string_view provider = LogfmtValueView(line, "providerID");
        if (provider.empty() || provider == "undefined") {
            found.assign(model.data(), model.size());
        } else {
            found.assign(provider.data(), provider.size());
            found.push_back('/');
            found.append(model.data(), model.size());
        }
    }
    return found;
}

// Reads opencode's own log incrementally and finds the model of sessionId there.
static std::string ReadOpenCodeModelFromLog(const std::string& sessionId) {
    if (sessionId.empty()) return "";
    std::filesystem::path logPath;
#ifdef _WIN32
    const wchar_t* home = _wgetenv(L"USERPROFILE");
    if (!home) return "";
    logPath = std::filesystem::path(home) / L".local" / L"share" / L"opencode" / L"log" / L"opencode.log";
    const std::wstring widePath = logPath.wstring();
#else
    const char* xdg = std::getenv("XDG_DATA_HOME");
    const char* home = std::getenv("HOME");
    if (xdg && *xdg) {
        logPath = std::filesystem::path(xdg) / "opencode" / "log" / "opencode.log";
    } else if (home) {
        logPath = std::filesystem::path(home) / ".local" / "share" / "opencode" / "log" / "opencode.log";
    } else {
        return "";
    }
    const std::wstring widePath = Utf8ToWide(logPath.string());
#endif
    const FileStamp current = GetFileStampWide(widePath);
    if (!current.exists) return "";

    struct OpenCodeScanCache {
        FileStamp stamp;
        uint64_t offset = 0;
        std::string pending;
        std::unordered_map<std::string, std::string> models;
        bool valid = false;
    };
    static std::mutex cacheMutex;
    static std::map<std::string, OpenCodeScanCache> caches;
    const std::string cacheKey = WideToUtf8(widePath);
    std::lock_guard<std::mutex> lock(cacheMutex);
    OpenCodeScanCache& cache = caches[cacheKey];
    if (!cache.valid || current.sizeBytes < cache.offset) {
        cache = OpenCodeScanCache{};
        cache.valid = true;
    }
    if (cache.stamp != current) {
        std::ifstream f(logPath, std::ios::binary);
        if (f) {
            f.seekg(static_cast<std::streamoff>(cache.offset), std::ios::beg);
            std::string chunk((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            if (!chunk.empty()) {
                cache.offset += chunk.size();
                cache.pending += chunk;
                size_t pos = 0;
                while (true) {
                    size_t nl = cache.pending.find('\n', pos);
                    if (nl == std::string::npos) break;
                    std::string_view line(cache.pending.data() + pos, nl - pos);
                    pos = nl + 1;
                    if (line.find("message=stream") == std::string_view::npos) continue;
                    if (LogfmtValueView(line, "message") != "stream") continue;
                    if (LogfmtValueView(line, "small") == "true") continue;
                    std::string_view sid = LogfmtValueView(line, "session.id");
                    std::string_view model = LogfmtValueView(line, "modelID");
                    if (sid.empty() || model.empty() || model == "undefined") continue;
                    std::string_view provider = LogfmtValueView(line, "providerID");
                    std::string full;
                    if (provider.empty() || provider == "undefined") {
                        full.assign(model.data(), model.size());
                    } else {
                        full.assign(provider.data(), provider.size());
                        full.push_back('/');
                        full.append(model.data(), model.size());
                    }
                    if (cache.models.size() >= 512) cache.models.clear();
                    cache.models[std::string(sid)] = std::move(full);
                }
                if (pos > 0) cache.pending.erase(0, pos);
            }
        }
        cache.stamp = GetFileStampWide(widePath);
    }
    auto it = cache.models.find(sessionId);
    return it == cache.models.end() ? std::string() : it->second;
}

static std::string MatchAgentKeyword(const std::string& lowerText) {
    if (WordMatches(lowerText, "claude")) return "claude";
    if (WordMatches(lowerText, "agy") || WordMatches(lowerText, "antigravity")) return "agy";
    if (WordMatches(lowerText, "opencode")) return "opencode";
    if (WordMatches(lowerText, "codex")) return "codex";
    if (WordMatches(lowerText, "aider")) return "aider";
    if (WordMatches(lowerText, "ollama")) return "ollama";
    return "";
}

// Splits a command line on whitespace, honoring double quotes.
static std::vector<std::string> SplitCommandLine(const std::string& cmd) {
    std::vector<std::string> out;
    std::string cur;
    bool inQuote = false;
    bool hasToken = false;
    for (char c : cmd) {
        if (c == '"') {
            inQuote = !inQuote;
            hasToken = true;
        } else if (!inQuote && (c == ' ' || c == '\t')) {
            if (hasToken) out.push_back(cur);
            cur.clear();
            hasToken = false;
        } else {
            cur += c;
            hasToken = true;
        }
    }
    if (hasToken) out.push_back(cur);
    return out;
}

// Launchers/shells that precede the real agent executable or script.
static bool IsLauncherToken(const std::string& lowerToken) {
    std::string base = lowerToken;
    size_t slash = base.find_last_of("\\/");
    if (slash != std::string::npos) base = base.substr(slash + 1);
    size_t dot = base.rfind('.');
    if (dot != std::string::npos) {
        std::string ext = base.substr(dot);
        if (ext == ".exe" || ext == ".cmd" || ext == ".bat") base = base.substr(0, dot);
    }
    static const char* kLaunchers[] = {
        "node", "nodejs", "npx", "npm", "pnpm", "pnpx", "yarn", "bun", "bunx", "deno",
        "cmd", "powershell", "pwsh", "bash", "sh", "wsl", "start", "call",
        "python", "python3", "py", "uv", "uvx", "pipx",
        "exec", "run", "dlx", "x", "tool",
    };
    for (const char* l : kLaunchers) {
        if (base == l) return true;
    }
    return false;
}

std::string DetectAgentType(const std::string& commandLine, const std::string& name) {
    std::string lcmd = ToLowerStr(commandLine);

    // Prefer the executable (or the script run by a launcher) so that model names in
    // later arguments, e.g. "opencode run -m anthropic/claude-sonnet-4", do not win.
    for (const std::string& tok : SplitCommandLine(lcmd)) {
        if (tok.empty() || tok[0] == '-') continue;
        // Shell switches such as "cmd /c" (but not absolute paths like "/usr/bin/claude").
        if (tok[0] == '/' && tok.find('/', 1) == std::string::npos) continue;
        if (IsLauncherToken(tok)) continue;
        std::string t = MatchAgentKeyword(tok);
        if (!t.empty()) return t;
        break;
    }

    std::string t = MatchAgentKeyword(ToLowerStr(name));
    if (!t.empty()) return t;
    return MatchAgentKeyword(lcmd);
}

namespace llm {

void ApplyLlmUsageFields(const nlohmann::json& u, LlmStreamEvent& outEvent) {
    if (!u.is_object()) return;
    uint64_t in = JsonU64(u, "input_tokens");
    if (!in) in = JsonU64(u, "prompt_tokens");
    if (!in) in = JsonU64(u, "input");
    uint64_t out = JsonU64(u, "output_tokens");
    if (!out) out = JsonU64(u, "completion_tokens");
    if (!out) out = JsonU64(u, "output");
    uint64_t total = JsonU64(u, "total_tokens");
    if (!total) total = JsonU64(u, "total");
    uint64_t cacheRead = JsonU64(u, "cache_read_input_tokens");
    if (!cacheRead) cacheRead = JsonU64(u, "cache_read_tokens");
    if (!cacheRead) cacheRead = JsonU64(u, "cache_read");
    uint64_t cacheWrite = JsonU64(u, "cache_creation_input_tokens");
    if (u.contains("cache") && u["cache"].is_object()) {
        if (!cacheRead) cacheRead = JsonU64(u["cache"], "read");
        if (!cacheWrite) cacheWrite = JsonU64(u["cache"], "write");
    }
    uint64_t thinking = JsonU64(u, "reasoning_tokens");
    if (!thinking) thinking = JsonU64(u, "thinking_tokens");
    if (!thinking) thinking = JsonU64(u, "reasoning");
    if (u.contains("completion_tokens_details") && u["completion_tokens_details"].is_object()) {
        if (!thinking) thinking = JsonU64(u["completion_tokens_details"], "reasoning_tokens");
    }
    if (u.contains("output_tokens_details") && u["output_tokens_details"].is_object()) {
        if (!thinking) thinking = JsonU64(u["output_tokens_details"], "reasoning_tokens");
        if (!thinking) thinking = JsonU64(u["output_tokens_details"], "thinking_tokens");
    }
    if (u.contains("details") && u["details"].is_object()) {
        if (!thinking) thinking = JsonU64(u["details"], "reasoning_tokens");
    }
    if (in) outEvent.inputTokens = in;
    if (out) outEvent.outputTokens = out;
    if (thinking) outEvent.thinkingTokens = thinking;
    if (cacheRead) outEvent.cacheReadTokens = cacheRead;
    if (cacheWrite) outEvent.cacheWriteTokens = cacheWrite;
    if (total) outEvent.totalTokens = total;
    else if (in || out) outEvent.totalTokens = in + out + cacheRead + cacheWrite;
    if (u.contains("cost_usd") && u["cost_usd"].is_number()) outEvent.costUsd = u["cost_usd"].get<double>();
    else if (u.contains("cost") && u["cost"].is_number()) outEvent.costUsd = u["cost"].get<double>();
    else if (u.contains("total_cost") && u["total_cost"].is_number()) outEvent.costUsd = u["total_cost"].get<double>();
}

}  // namespace llm

// Generic parser: any agent's line whose top-level fields look recognisable.
static bool ParseGenericEvent(const nlohmann::json& j, const std::string& trimmed, const std::string& defaultAgentType,
                              LlmStreamEvent& outEvent) {
    outEvent = LlmStreamEvent{};
    outEvent.rawJson = trimmed;
    outEvent.agentType = defaultAgentType.empty() ? "generic" : defaultAgentType;

    auto getStr = [&](const nlohmann::json& obj, const std::string& key) -> std::string {
        if (obj.contains(key)) {
            if (obj[key].is_string()) return obj[key].get<std::string>();
            if (obj[key].is_number() || obj[key].is_boolean()) return obj[key].dump();
        }
        return "";
    };

    // Some agents wrap the interesting payload in "part" / "properties.part".
    const nlohmann::json* partObj = nullptr;
    if (j.contains("part") && j["part"].is_object()) {
        partObj = &j["part"];
    } else if (j.contains("properties") && j["properties"].is_object() &&
               j["properties"].contains("part") && j["properties"]["part"].is_object()) {
        partObj = &j["properties"]["part"];
    } else if (j.contains("content_block") && j["content_block"].is_object()) {
        partObj = &j["content_block"];
    }
    const nlohmann::json* partState = nullptr;
    if (partObj && partObj->contains("state") && (*partObj)["state"].is_object()) {
        partState = &(*partObj)["state"];
    }

    auto getU64 = [](const nlohmann::json& obj, const char* key) -> uint64_t {
        if (obj.contains(key) && obj[key].is_number()) return obj[key].get<uint64_t>();
        return 0;
    };
    auto applyUsage = [&](const nlohmann::json& u) { llm::ApplyLlmUsageFields(u, outEvent); };

    // Usage can be top-level, nested in message/part/tokens, or under properties.
    if (j.contains("usage")) applyUsage(j["usage"]);
    if (j.contains("tokens") && j["tokens"].is_object()) applyUsage(j["tokens"]);
    if (j.contains("message") && j["message"].is_object() && j["message"].contains("usage")) {
        applyUsage(j["message"]["usage"]);
    }
    if (j.contains("properties") && j["properties"].is_object()) {
        const auto& props = j["properties"];
        if (props.contains("usage")) applyUsage(props["usage"]);
        if (props.contains("part") && props["part"].is_object()) {
            if (props["part"].contains("tokens")) applyUsage(props["part"]["tokens"]);
            if (props["part"].contains("cost") && props["part"]["cost"].is_number()) {
                outEvent.costUsd = props["part"]["cost"].get<double>();
            }
        }
    }
    if (partObj) {
        if (partObj->contains("tokens")) applyUsage((*partObj)["tokens"]);
        if (partObj->contains("cost") && (*partObj)["cost"].is_number()) {
            outEvent.costUsd = (*partObj)["cost"].get<double>();
        }
    }

    // Shared post-processing so Tool / Action / Content are populated for every event.
    auto finish = [&]() -> bool {
        if (outEvent.type == "tool_call" || outEvent.type == "tool_result") {
            if (outEvent.toolName.empty()) {
                std::string n = getStr(j, "tool");
                if (n.empty()) n = getStr(j, "name");
                if (n.empty()) n = getStr(j, "tool_name");
                if (n.empty()) n = getStr(j, "toolName");
                if (n.empty() && j.contains("step_update") && j["step_update"].is_object()) {
                    n = getStr(j["step_update"], "tool_name");
                    if (n.empty() && j["step_update"].contains("tool_info") && j["step_update"]["tool_info"].is_object()) {
                        n = getStr(j["step_update"]["tool_info"], "name");
                    }
                }
                if (n.empty() && partObj) {
                    n = getStr(*partObj, "tool");
                    if (n.empty()) n = getStr(*partObj, "name");
                    if (n.empty()) n = getStr(*partObj, "toolName");
                }
                if (!n.empty()) outEvent.toolName = n;
            }
            if (outEvent.toolInput.empty() && partState) {
                if (partState->contains("input")) {
                    outEvent.toolInput = (*partState)["input"].is_string()
                        ? (*partState)["input"].get<std::string>() : (*partState)["input"].dump();
                } else if (partState->contains("output")) {
                    outEvent.toolInput = (*partState)["output"].is_string()
                        ? (*partState)["output"].get<std::string>() : (*partState)["output"].dump();
                }
            }
        }
        if (outEvent.toolAction.empty()) {
            if (outEvent.type == "tool_call" && !outEvent.toolName.empty()) {
                outEvent.toolAction = "Calling " + outEvent.toolName;
            } else if (outEvent.type == "tool_result") {
                outEvent.toolAction = outEvent.toolName.empty() ? "Result" : ("Result: " + outEvent.toolName);
            } else if (outEvent.type == "thinking") {
                outEvent.toolAction = "Thinking";
            } else if (outEvent.type == "message") {
                outEvent.toolAction = "Message";
            }
        }
        if (outEvent.content.empty()) {
            if (!outEvent.toolInput.empty()) outEvent.content = outEvent.toolInput;
            else if (!outEvent.toolAction.empty()) outEvent.content = outEvent.toolAction;
        }
        if (outEvent.type == "usage" && outEvent.content.empty()) {
            outEvent.content = LlmEventUsageText(outEvent);
        }
        return true;
    };

    if (j.contains("agent") && j["agent"].is_string()) {
        outEvent.agentType = j["agent"].get<std::string>();
    }
    if (j.contains("model") && j["model"].is_string()) {
        outEvent.model = j["model"].get<std::string>();
    } else if (j.contains("modelId") && j["modelId"].is_string()) {
        outEvent.model = j["modelId"].get<std::string>();
    } else if (j.contains("model_name") && j["model_name"].is_string()) {
        outEvent.model = j["model_name"].get<std::string>();
    } else if (j.contains("llm") && j["llm"].is_object()) {
        if (j["llm"].contains("model") && j["llm"]["model"].is_string()) outEvent.model = j["llm"]["model"].get<std::string>();
        else if (j["llm"].contains("name") && j["llm"]["name"].is_string()) outEvent.model = j["llm"]["name"].get<std::string>();
    } else if (j.contains("metadata") && j["metadata"].is_object()) {
        if (j["metadata"].contains("model") && j["metadata"]["model"].is_string()) outEvent.model = j["metadata"]["model"].get<std::string>();
    }

    // Claude repeats the same message.usage on every content-block event of one message.
    if (j.contains("message") && j["message"].is_object()) {
        outEvent.messageId = getStr(j["message"], "id");
    }

    outEvent.sessionId = getStr(j, "session_id");
    if (outEvent.sessionId.empty()) outEvent.sessionId = getStr(j, "sessionID");
    outEvent.stopReason = getStr(j, "stop_reason");

    // Step index
    if (j.contains("step_index") && j["step_index"].is_number()) {
        outEvent.stepIndex = j["step_index"].get<int>();
    } else if (j.contains("step") && j["step"].is_number()) {
        outEvent.stepIndex = j["step"].get<int>();
    }

    // Timestamp
    outEvent.timestamp = getStr(j, "timestamp");
    if (outEvent.timestamp.empty()) outEvent.timestamp = getStr(j, "created_at");
    if (outEvent.timestamp.empty()) outEvent.timestamp = getStr(j, "time");
    if (outEvent.timestamp.empty()) outEvent.timestamp = GetCurrentTimestampStr();

    std::string rawType = getStr(j, "type");
    if (rawType.empty()) rawType = getStr(j, "event");
    if (rawType.empty()) rawType = getStr(j, "role");
    std::string lType = ToLowerStr(rawType);

    if (llm::ParseAgyLine(j, outEvent)) return finish();

    // 1. Tool Call / Tool Use (agy, OpenCode, Codex, others)
    std::string partType = partObj ? ToLowerStr(getStr(*partObj, "type")) : "";
    std::string partStatus = partState ? ToLowerStr(getStr(*partState, "status")) : "";
    bool partIsTool = (partType == "tool_use" || partType == "tool" || partType == "function_call");
    bool partToolFinished = (partStatus == "completed" || partStatus == "error" || partStatus == "failed");
    bool partIsToolUse = partIsTool && !partToolFinished;
    if (rawType == "PLANNER_RESPONSE" || j.contains("tool_calls") || partIsToolUse) {
        outEvent.type = "tool_call";
        outEvent.status = "calling_tool";
        if (j.contains("thinking") && j["thinking"].is_string()) {
            outEvent.content = j["thinking"].get<std::string>();
        }
        if (j.contains("tool_calls") && j["tool_calls"].is_array() && !j["tool_calls"].empty()) {
            const auto& tc = j["tool_calls"][0];
            if (tc.is_object()) {
                outEvent.toolName = getStr(tc, "toolName");
                if (outEvent.toolName.empty()) outEvent.toolName = getStr(tc, "name");
                if (outEvent.toolName.empty() && tc.contains("function")) {
                    outEvent.toolName = getStr(tc["function"], "name");
                }
                outEvent.toolAction = getStr(tc, "toolAction");
                if (outEvent.toolAction.empty()) outEvent.toolAction = getStr(tc, "toolSummary");
                if (outEvent.toolAction.empty()) outEvent.toolAction = getStr(tc, "action");
                if (tc.contains("parameters")) outEvent.toolInput = tc["parameters"].dump();
                else if (tc.contains("arguments")) outEvent.toolInput = tc["arguments"].dump();
                else if (tc.contains("input")) outEvent.toolInput = tc["input"].dump();
            }
        }
        if (outEvent.toolAction.empty()) outEvent.toolAction = outEvent.toolName;
        return finish();
    }

    if (lType == "tool_use" || lType == "tool_call" || lType == "call" ||
        lType == "function_call" || j.contains("tool_call")) {
        outEvent.type = "tool_call";
        outEvent.status = "calling_tool";

        const nlohmann::json* targetObj = &j;
        if (j.contains("tool_call") && j["tool_call"].is_object()) {
            targetObj = &j["tool_call"];
        }

        outEvent.toolName = getStr(*targetObj, "name");
        if (outEvent.toolName.empty()) outEvent.toolName = getStr(*targetObj, "tool");
        if (outEvent.toolName.empty()) outEvent.toolName = getStr(*targetObj, "tool_name");
        if (outEvent.toolName.empty() && targetObj->contains("function") && (*targetObj)["function"].is_object()) {
            outEvent.toolName = getStr((*targetObj)["function"], "name");
        }

        outEvent.toolAction = getStr(*targetObj, "toolAction");
        if (outEvent.toolAction.empty()) outEvent.toolAction = getStr(*targetObj, "action");
        if (outEvent.toolAction.empty()) outEvent.toolAction = getStr(*targetObj, "summary");

        if (targetObj->contains("input")) {
            outEvent.toolInput = (*targetObj)["input"].is_string() ? (*targetObj)["input"].get<std::string>() : (*targetObj)["input"].dump();
        } else if (targetObj->contains("arguments")) {
            outEvent.toolInput = (*targetObj)["arguments"].is_string() ? (*targetObj)["arguments"].get<std::string>() : (*targetObj)["arguments"].dump();
        } else if (targetObj->contains("parameters")) {
            outEvent.toolInput = (*targetObj)["parameters"].is_string() ? (*targetObj)["parameters"].get<std::string>() : (*targetObj)["parameters"].dump();
        }

        if (outEvent.toolAction.empty() && !outEvent.toolName.empty()) {
            outEvent.toolAction = "Calling " + outEvent.toolName;
        }
        return finish();
    }

    // 2. Tool Result
    if (lType == "tool_result" || lType == "function_result" || lType == "tool_response" ||
        partType == "tool_result" || (partIsTool && partToolFinished)) {
        outEvent.type = "tool_result";
        outEvent.status = "tool_result";
        outEvent.toolName = getStr(j, "name");
        if (outEvent.toolName.empty()) outEvent.toolName = getStr(j, "tool");
        if (j.contains("content")) {
            outEvent.content = j["content"].is_string() ? j["content"].get<std::string>() : j["content"].dump();
        } else if (j.contains("output")) {
            outEvent.content = j["output"].is_string() ? j["output"].get<std::string>() : j["output"].dump();
        } else if (j.contains("result")) {
            outEvent.content = j["result"].is_string() ? j["result"].get<std::string>() : j["result"].dump();
        } else if (partState && partState->contains("output")) {
            outEvent.content = (*partState)["output"].is_string()
                ? (*partState)["output"].get<std::string>() : (*partState)["output"].dump();
        }
        return finish();
    }

    // 3. Thinking / Chain-of-Thought (Claude, agy, OpenAI o1/o3/codex reasoning)
    if (lType == "thinking" || lType == "thought" || lType == "reasoning" || j.contains("thinking") || j.contains("thought")) {
        outEvent.type = "thinking";
        outEvent.status = "thinking";
        outEvent.content = getStr(j, "thinking");
        if (outEvent.content.empty()) outEvent.content = getStr(j, "thought");
        if (outEvent.content.empty()) outEvent.content = getStr(j, "reasoning");
        if (outEvent.content.empty()) outEvent.content = getStr(j, "message");
        if (outEvent.content.empty()) outEvent.content = getStr(j, "content");
        return finish();
    }

    // 4. Message / Assistant response / Delta
    if (lType == "message" || lType == "assistant" || lType == "content_block_delta" ||
        lType == "delta" || lType == "user" || lType == "user_input" || j.contains("message")) {
        outEvent.type = (lType == "user" || lType == "user_input") ? "user_input" : "message";
        outEvent.status = "generating";
        if (j.contains("delta") && j["delta"].is_object()) {
            outEvent.content = getStr(j["delta"], "content");
            if (outEvent.content.empty()) outEvent.content = getStr(j["delta"], "text");
        } else {
            outEvent.content = getStr(j, "content");
            if (outEvent.content.empty()) outEvent.content = getStr(j, "message");
            if (outEvent.content.empty()) outEvent.content = getStr(j, "text");
        }
        return finish();
    }

    // Result / Done. Checked before Status and Usage because a final result line can carry both
    // "usage" and a total cost. Claude's result line is handled in llm_stream_claude.cpp.
    if (lType == "result" || lType == "done" || lType == "finish" || lType == "completed") {
        bool isError = j.contains("is_error") && j["is_error"].is_boolean() && j["is_error"].get<bool>();
        outEvent.type = isError ? "error" : "result";
        outEvent.status = isError ? "error" : "completed";
        outEvent.content = getStr(j, "summary");
        if (outEvent.content.empty()) outEvent.content = getStr(j, "result");
        if (j.contains("total_cost_usd") && j["total_cost_usd"].is_number()) {
            outEvent.costUsd = j["total_cost_usd"].get<double>();
        }
        return finish();
    }

    // 5. Status / Progress
    if (lType == "status" || lType == "progress" || lType == "step" || lType == "step_start" || lType == "step_finish" || j.contains("status")) {
        outEvent.type = (lType.find("step") != std::string::npos) ? "step" : "status";
        std::string st = getStr(j, "status");
        if (st.empty()) st = getStr(j, "state");
        outEvent.status = st.empty() ? "running" : st;
        std::string summary = getStr(j, "summary");
        if (summary.empty()) summary = getStr(j, "action");
        if (summary.empty()) summary = getStr(j, "message");
        if (summary.empty()) summary = getStr(j, "description");
        outEvent.content = summary;
        return finish();
    }

    // 6. Cost / Usage
    if (lType == "cost" || lType == "usage" || j.contains("usage") || j.contains("total_tokens")) {
        outEvent.type = "usage";
        outEvent.status = "idle";
        const nlohmann::json* u = j.contains("usage") ? &j["usage"] : &j;
        if (u->contains("total_tokens") && (*u)["total_tokens"].is_number()) {
            outEvent.totalTokens = (*u)["total_tokens"].get<uint64_t>();
        } else if (u->contains("tokens") && (*u)["tokens"].is_number()) {
            outEvent.totalTokens = (*u)["tokens"].get<uint64_t>();
        }
        if (u->contains("cost_usd") && (*u)["cost_usd"].is_number()) {
            outEvent.costUsd = (*u)["cost_usd"].get<double>();
        }
        return finish();
    }

    // 7. Error
    if (lType == "error" || j.contains("error")) {
        outEvent.type = "error";
        outEvent.status = "error";
        if (j["error"].is_string()) {
            outEvent.content = j["error"].get<std::string>();
        } else if (j["error"].is_object()) {
            outEvent.content = getStr(j["error"], "message");
            if (outEvent.content.empty()) outEvent.content = j["error"].dump();
        }
        // 102-1: keep the structured fields the message text drops. They may sit on the error
        // object or on the line itself; a numeric or string "status" is read as the HTTP status.
        const nlohmann::json* errObj = j["error"].is_object() ? &j["error"] : nullptr;
        auto pickStatus = [&](const nlohmann::json& o) {
            if (!o.is_object()) return;
            if (outEvent.httpStatus == 0 && o.contains("status")) {
                const auto& s = o["status"];
                if (s.is_number_integer()) outEvent.httpStatus = s.get<int>();
                else if (s.is_string()) {
                    try { outEvent.httpStatus = std::stoi(s.get<std::string>()); } catch (...) {}
                }
            }
            if (outEvent.errorCode.empty()) {
                std::string c = getStr(o, "code");
                if (c.empty()) c = getStr(o, "type");
                if (!c.empty()) outEvent.errorCode = c;
            }
        };
        if (errObj) pickStatus(*errObj);
        pickStatus(j);
        outEvent.errorClass = ClassifyLlmErrorStructured(outEvent.httpStatus, outEvent.errorCode);
        return finish();
    }

    // Generic fallback for any valid JSON object
    outEvent.type = rawType.empty() ? "event" : rawType;
    outEvent.content = getStr(j, "content");
    if (outEvent.content.empty()) outEvent.content = getStr(j, "summary");
    if (outEvent.content.empty()) outEvent.content = getStr(j, "text");
    outEvent.status = "running";
    return finish();
}


std::string ClassifyLlmErrorStructured(int httpStatus, const std::string& errorCode) {
    // 102-1: the table in doc/llm-error-class-cards.md. The HTTP status wins; the code is the fallback.
    std::string code;
    code.reserve(errorCode.size());
    for (char c : errorCode) code.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));

    if (httpStatus == 401 || httpStatus == 403) return "auth_error";
    if (httpStatus == 429) return "rate_limited";
    if (httpStatus == 500 || httpStatus == 502 || httpStatus == 503 || httpStatus == 504 || httpStatus == 529) {
        return "provider_down";
    }
    if (code == "authentication_error" || code == "invalid_grant" || code == "invalid_api_key" ||
        code == "token_expired") {
        return "auth_error";
    }
    if (code == "rate_limit_error" || code == "rate_limit_exceeded" || code == "insufficient_quota" ||
        code == "quota_exceeded" || code == "billing_hard_limit_reached") {
        return "rate_limited";
    }
    if (code == "overloaded_error" || code == "server_error" || code == "service_unavailable") {
        return "provider_down";
    }
    return "";
}

bool ParseLlmStreamLine(const std::string& line, const std::string& defaultAgentType, LlmStreamEvent& outEvent) {
    std::string trimmed = TrimStr(line);
    if (trimmed.size() < 2 || trimmed.front() != '{' || trimmed.back() != '}') return false;
    nlohmann::json j = nlohmann::json::parse(trimmed, nullptr, false);
    if (!j.is_object()) return false;
    return ParseGenericEvent(j, trimmed, defaultAgentType, outEvent);
}

bool ParseLlmStreamLines(const std::string& line, const std::string& defaultAgentType, std::vector<LlmStreamEvent>& outEvents) {
    std::string trimmed = TrimStr(line);
    if (trimmed.size() < 2 || trimmed.front() != '{' || trimmed.back() != '}') return false;
    nlohmann::json j = nlohmann::json::parse(trimmed, nullptr, false);
    if (!j.is_object()) return false;

    // Per-agent splitters first. Each returns false for lines that are not its format.
    if (defaultAgentType == "claude" && llm::ParseClaudeLines(j, trimmed, defaultAgentType, outEvents)) return true;
    if (defaultAgentType == "opencode" && llm::ParseOpenCodeLines(j, trimmed, defaultAgentType, outEvents)) return true;
    if (defaultAgentType == "codex" && llm::ParseCodexLines(j, trimmed, defaultAgentType, outEvents)) return true;

    LlmStreamEvent ev;
    if (!ParseGenericEvent(j, trimmed, defaultAgentType, ev)) return false;
    outEvents.push_back(std::move(ev));
    return true;
}

std::string LlmEventUsageText(const LlmStreamEvent& ev) {
    std::ostringstream o;
    auto sep = [&]() { if (!o.str().empty()) o << " / "; };
    auto addCount = [&](const char* label, uint64_t v) {
        if (v == 0) return;
        sep();
        o << label << " " << v;
    };
    addCount("in", ev.inputTokens);
    addCount("out", ev.outputTokens);
    addCount("think", ev.thinkingTokens);
    if (ev.inputTokens == 0 && ev.outputTokens == 0 && ev.thinkingTokens == 0) addCount("tok", ev.totalTokens);
    addCount("cacheR", ev.cacheReadTokens);
    addCount("cacheW", ev.cacheWriteTokens);
    if (ev.costUsd > 0.0) {
        sep();
        char buf[32];
        snprintf(buf, sizeof(buf), "$%.4f", ev.costUsd);
        o << buf;
    }
    return o.str();
}

static std::string ActivityKindForTool(const std::string& toolName) {
    std::string n = ToLowerStr(toolName);
    auto has = [&](const char* w) { return n.find(w) != std::string::npos; };
    if (has("web") || has("fetch") || has("browser") || has("url")) return "web";
    if (n == "task" || has("agent")) return "subagent";
    if (has("todo") || has("plan")) return "plan";
    if (has("edit") || has("write") || has("patch") || has("replace") || has("create_file") || has("insert")) return "edit";
    if (has("grep") || has("glob") || has("search") || has("find") || n == "ls" || has("list_dir") || has("list_files")) return "search";
    if (has("read") || has("view") || has("open_file") || n == "cat") return "read";
    if (has("bash") || has("shell") || has("powershell") || has("command") || has("exec") || has("terminal") || n == "run") return "command";
    return "tool";
}

const nlohmann::json& ParsedLlmToolInput(const LlmStreamEvent& ev) {
    if (!ev.parsedToolInput_) {
        ev.parsedToolInput_ = std::make_shared<const nlohmann::json>(
            nlohmann::json::parse(ev.toolInput, nullptr, false));
    }
    return *ev.parsedToolInput_;
}

static std::string ActivityTargetFromInput(const std::string& kind, const std::string& input,
                                           const nlohmann::json& j) {
    if (input.empty()) return "";
    if (!j.is_object()) return input;
    static const char* const kFileKeys[] = {"file_path", "filePath", "path", "AbsolutePath", "TargetFile", "file", "filename", "notebook_path"};
    static const char* const kCommandKeys[] = {"command", "CommandLine", "cmd", "script"};
    static const char* const kSearchKeys[] = {"pattern", "query", "Query", "regex", "glob", "path", "SearchPath"};
    static const char* const kWebKeys[] = {"url", "Url", "query", "Query"};
    static const char* const kAgentKeys[] = {"description", "prompt", "subagent_type"};
    auto first = [&](const char* const* keys, size_t count) -> std::string {
        for (size_t i = 0; i < count; ++i) {
            auto it = j.find(keys[i]);
            if (it != j.end() && it->is_string() && !it->get<std::string>().empty()) return it->get<std::string>();
        }
        return "";
    };
    std::string t;
    if (kind == "plan") {
        // Claude TodoWrite: {"todos":[{"content":..,"status":"pending|in_progress|completed"}]}
        auto todos = j.find("todos");
        if (todos != j.end() && todos->is_array()) {
            int done = 0;
            std::string current;
            auto str = [](const nlohmann::json& o, const char* key) -> std::string {
                auto it = o.find(key);
                return (it != o.end() && it->is_string()) ? it->get<std::string>() : std::string();
            };
            for (const auto& td : *todos) {
                if (!td.is_object()) continue;
                std::string st = str(td, "status");
                if (st == "completed") ++done;
                else if (st == "in_progress" && current.empty()) {
                    current = str(td, "activeForm");
                    if (current.empty()) current = str(td, "content");
                }
            }
            t = std::to_string(done) + "/" + std::to_string(todos->size()) + " done";
            if (!current.empty()) t += ": " + current;
            return t;
        }
    }
    if (kind == "command") t = first(kCommandKeys, std::size(kCommandKeys));
    else if (kind == "search") t = first(kSearchKeys, std::size(kSearchKeys));
    else if (kind == "web") t = first(kWebKeys, std::size(kWebKeys));
    else if (kind == "subagent") t = first(kAgentKeys, std::size(kAgentKeys));
    else t = first(kFileKeys, std::size(kFileKeys));
    if (t.empty()) {
        for (auto it = j.begin(); it != j.end(); ++it) {
            if (it->is_string() && !it->get<std::string>().empty()) { t = it->get<std::string>(); break; }
        }
    }
    return t;
}

std::string DescribeLlmNote(const LlmStreamEvent& ev) {
    if (ev.type != "tool_call") return "";
    // A subagent's target already is its description.
    if (ActivityKindForTool(ev.toolName) == "subagent") return "";
    const auto& j = ParsedLlmToolInput(ev);
    if (!j.is_object()) return "";
    auto it = j.find("description");
    if (it == j.end() || !it->is_string()) return "";
    return it->get<std::string>();
}

bool DescribeLlmActivity(const LlmStreamEvent& ev, std::string& kind, std::string& target) {
    kind.clear();
    target.clear();
    if (ev.type == "tool_call") {
        kind = ActivityKindForTool(ev.toolName);
        target = ActivityTargetFromInput(kind, ev.toolInput, ParsedLlmToolInput(ev));
        if (kind == "tool") target = ev.toolName + (target.empty() ? "" : " " + target);
    } else if (ev.type == "tool_result") {
        kind = "waiting_model";  // the tool is done; the model works on its result
    } else if (ev.type == "thinking") {
        kind = "thinking";
        target = ev.content;
    } else if (ev.type == "message") {
        if (ev.content.empty()) return false;  // a reply with no text does not change the current activity
        kind = "replying";
        target = ev.content;
    } else if (ev.type == "error") {
        kind = "error";
        target = ev.content;
    } else if (ev.type == "result") {
        kind = "done";
    } else {
        return false;
    }
    for (char& c : target) {
        if (c == '\r' || c == '\n' || c == '\t') c = ' ';
    }
    target = Utf8Prefix(target, 300);
    return true;
}

nlohmann::json LlmSubagentsToJsonObject(const std::vector<LlmSubagentState>& subagents) {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& s : subagents) {
        nlohmann::json item;
        item["id"] = s.id;
        item["tool_use_id"] = s.toolUseId;
        item["parent_agent_id"] = s.parentAgentId;
        item["subagent_type"] = s.subagentType;
        item["description"] = s.description;
        item["status"] = s.status;
        item["started_epoch_ms"] = s.startedEpochMs;
        item["ended_epoch_ms"] = s.endedEpochMs;
        item["total_tokens"] = s.totalTokens;
        item["tool_uses"] = s.toolUses;
        item["activity"] = s.activity;
        item["activity_target"] = s.activityTarget;
        arr.push_back(item);
    }
    return arr;
}

std::string LlmSubagentsToJson(const std::vector<LlmSubagentState>& subagents) {
    return LlmSubagentsToJsonObject(subagents).dump();
}

std::string LlmEventsToJson(const std::vector<LlmStreamEvent>& events, const LlmAgentState& state) {
    nlohmann::json root;
    root["ok"] = true;
    root["engine"] = state.agentType;
    root["agent_type"] = state.agentType;
    root["model"] = state.model;
    root["status"] = state.status;
    root["current_tool"] = state.currentTool;
    root["current_tool_action"] = state.currentToolAction;
    root["activity"] = state.activity;
    root["activity_target"] = state.activityTarget;
    root["activity_since_epoch_ms"] = state.activitySinceEpochMs;
    root["last_thought"] = state.lastThought;
    root["last_message"] = state.lastMessage;
    root["step_count"] = state.stepCount;
    root["event_count"] = state.eventCount;
    root["total_tokens"] = state.totalTokens;
    root["cost_usd"] = state.costUsd;
    root["stream_file"] = state.streamFilePath;
    root["supervisor_notes"] = state.supervisorNotes;
    root["supervisor_goal"] = state.supervisorGoal;
    root["updated_at"] = state.updatedAt;
    root["session_id"] = state.sessionId;
    root["stop_reason"] = state.stopReason;
    root["cwd"] = state.cwd;
    root["tool_calls"] = state.toolCalls;
    root["tool_errors"] = state.toolErrors;
    root["tools_offered"] = state.toolsOffered;
    root["num_turns"] = state.numTurns;
    root["api_duration_ms"] = state.apiDurationMs;
    root["permission_denials"] = state.permissionDenials;
    if (!state.rateLimitType.empty()) {
        root["rate_limit"] = {{"type", state.rateLimitType}, {"status", state.rateLimitStatus},
                              {"utilization", state.rateLimitUtilization},
                              {"resets_at_epoch_sec", state.rateLimitResetsAtSec}};
    }
    if (!state.subagents.empty()) root["subagents"] = LlmSubagentsToJsonObject(state.subagents);

    nlohmann::json evArr = nlohmann::json::array();
    for (const auto& ev : events) {
        nlohmann::json item;
        item["seq"] = ev.seq;
        item["timestamp"] = ev.timestamp;
        item["type"] = ev.type;
        item["agent_type"] = ev.agentType;
        item["model"] = ev.model;
        item["tool_name"] = ev.toolName;
        item["tool_action"] = ev.toolAction;
        item["tool_input"] = ev.toolInput;
        item["content"] = ev.content;
        item["status"] = ev.status;
        item["step"] = ev.stepIndex;
        if (!ev.toolUseId.empty()) item["tool_use_id"] = ev.toolUseId;
        if (!ev.parentToolUseId.empty()) item["parent_tool_use_id"] = ev.parentToolUseId;
        if (!ev.agentId.empty()) item["agent_id"] = ev.agentId;
        if (!ev.subagentType.empty()) item["subagent_type"] = ev.subagentType;
        if (!ev.taskDescription.empty()) item["task_description"] = ev.taskDescription;
        if (!ev.taskStatus.empty()) item["task_status"] = ev.taskStatus;
        if (ev.totalTokens > 0) item["total_tokens"] = ev.totalTokens;
        if (ev.inputTokens > 0) item["input_tokens"] = ev.inputTokens;
        if (ev.outputTokens > 0) item["output_tokens"] = ev.outputTokens;
        if (ev.thinkingTokens > 0) item["thinking_tokens"] = ev.thinkingTokens;
        if (ev.cacheReadTokens > 0) item["cache_read_tokens"] = ev.cacheReadTokens;
        if (ev.cacheWriteTokens > 0) item["cache_write_tokens"] = ev.cacheWriteTokens;
        if (ev.costUsd > 0.0) item["cost_usd"] = ev.costUsd;
        std::string usageText = LlmEventUsageText(ev);
        if (!usageText.empty()) item["usage_text"] = usageText;
        evArr.push_back(item);
    }
    root["events"] = evArr;
    return root.dump();
}

std::string LlmEventsToSummary(const std::vector<LlmStreamEvent>& events, const LlmAgentState& state) {
    std::ostringstream oss;
    oss << "[Agent: " << (state.agentType.empty() ? "LLM" : state.agentType)
        << " | Status: " << state.status;
    if (!state.currentTool.empty()) {
        oss << " | Tool: " << state.currentTool;
    }
    if (!state.supervisorGoal.empty()) {
        oss << " | Goal: " << state.supervisorGoal;
    }
    oss << "]\n";

    for (const auto& ev : events) {
        std::string timeStr = ev.timestamp;
        if (timeStr.size() >= 19) timeStr = timeStr.substr(11, 8); // Extract HH:MM:SS
        oss << "[" << (timeStr.empty() ? "--:--:--" : timeStr) << "] ";

        if (ev.type == "tool_call") {
            oss << "TOOL CALL: " << ev.toolName;
            if (!ev.toolAction.empty() && ev.toolAction != ev.toolName) {
                oss << " (" << ev.toolAction << ")";
            }
        } else if (ev.type == "tool_result") {
            oss << "TOOL RESULT: " << ev.toolName;
            if (!ev.content.empty()) {
                std::string preview = Utf8Prefix(ev.content, 80);
                std::replace(preview.begin(), preview.end(), '\n', ' ');
                oss << " -> " << preview;
            }
        } else if (ev.type == "thinking") {
            std::string preview = Utf8Prefix(ev.content, 100);
            std::replace(preview.begin(), preview.end(), '\n', ' ');
            oss << "THINKING: " << preview;
        } else if (ev.type == "message") {
            std::string preview = Utf8Prefix(ev.content, 120);
            std::replace(preview.begin(), preview.end(), '\n', ' ');
            oss << "MESSAGE: " << preview;
        } else if (ev.type == "error") {
            oss << "ERROR: " << ev.content;
        } else {
            oss << ev.type << ": " << ev.content;
        }
        oss << "\n";
    }
    return oss.str();
}

LlmStreamTracker::LlmStreamTracker() = default;

struct LlmStreamTracker::AdapterProcess {
#ifdef _WIN32
    HANDLE hStdin = nullptr;
    HANDLE hStdout = nullptr;
    HANDLE hProcess = nullptr;
#else
    int stdinFd = -1;
    int stdoutFd = -1;
    long pid = -1;
#endif
    std::thread reader;
    std::atomic<bool> stop{false};
};

bool LlmStreamTracker::StartAdapterProcess() {
    if (!adapter_ || adapter_->exec.empty()) return false;

    auto ap = std::make_unique<AdapterProcess>();
#ifdef _WIN32
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE stdinRead = nullptr;
    HANDLE stdoutWrite = nullptr;
    if (!CreatePipe(&stdinRead, &ap->hStdin, &sa, 0) ||
        !CreatePipe(&ap->hStdout, &stdoutWrite, &sa, 0)) {
        if (stdinRead) CloseHandle(stdinRead);
        if (stdoutWrite) CloseHandle(stdoutWrite);
        if (ap->hStdin) CloseHandle(ap->hStdin);
        if (ap->hStdout) CloseHandle(ap->hStdout);
        return false;
    }
    SetHandleInformation(ap->hStdin, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(ap->hStdout, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = stdinRead;
    si.hStdOutput = stdoutWrite;
    si.hStdError = stdoutWrite;

    PROCESS_INFORMATION pi{};
    // npm shims such as claude.cmd need cmd.exe (see win_command.h).
    std::wstring cmd = WinCommandLineForCreate(Utf8ToWide(adapter_->exec));
    std::vector<wchar_t> cmdLine(cmd.begin(), cmd.end());
    cmdLine.push_back(L'\0');
    BOOL ok = CreateProcessW(nullptr, cmdLine.data(), nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT, nullptr, nullptr, &si, &pi);
    CloseHandle(stdinRead);
    CloseHandle(stdoutWrite);
    if (!ok) {
        CloseHandle(ap->hStdin);
        CloseHandle(ap->hStdout);
        return false;
    }
    CloseHandle(pi.hThread);
    ap->hProcess = pi.hProcess;
#else
    int inPipe[2] = {-1, -1};
    int outPipe[2] = {-1, -1};
    if (::pipe(inPipe) != 0 || ::pipe(outPipe) != 0) {
        if (inPipe[0] >= 0) { ::close(inPipe[0]); ::close(inPipe[1]); }
        if (outPipe[0] >= 0) { ::close(outPipe[0]); ::close(outPipe[1]); }
        return false;
    }
    pid_t pid = ::fork();
    if (pid < 0) {
        ::close(inPipe[0]); ::close(inPipe[1]);
        ::close(outPipe[0]); ::close(outPipe[1]);
        return false;
    }
    if (pid == 0) {
        ::dup2(inPipe[0], STDIN_FILENO);
        ::dup2(outPipe[1], STDOUT_FILENO);
        ::dup2(outPipe[1], STDERR_FILENO);
        ::close(inPipe[0]); ::close(inPipe[1]);
        ::close(outPipe[0]); ::close(outPipe[1]);
        ::execl("/bin/sh", "sh", "-c", adapter_->exec.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    ::close(inPipe[0]);
    ::close(outPipe[1]);
    ap->stdinFd = inPipe[1];
    ap->stdoutFd = outPipe[0];
    ap->pid = static_cast<long>(pid);
#endif

    AdapterProcess* raw = ap.get();
    LlmStreamTracker* self = this;
    ap->reader = std::thread([self, raw] {
        std::string buffer;
        char chunk[4096];
        while (!raw->stop.load()) {
#ifdef _WIN32
            DWORD bytesRead = 0;
            if (!ReadFile(raw->hStdout, chunk, sizeof(chunk), &bytesRead, nullptr) || bytesRead == 0) break;
            const size_t bytesReadSize = bytesRead;
#else
            ssize_t n = ::read(raw->stdoutFd, chunk, sizeof(chunk));
            if (n <= 0) break;
            const size_t bytesReadSize = static_cast<size_t>(n);
#endif
            buffer.append(chunk, bytesReadSize);
            size_t pos;
            while ((pos = buffer.find('\n')) != std::string::npos) {
                std::string line = buffer.substr(0, pos);
                buffer.erase(0, pos + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (!line.empty()) self->IngestExternalEventLine(line);
            }
            constexpr size_t kMaxAdapterBuffer = 4 * 1024 * 1024;
            if (buffer.size() > kMaxAdapterBuffer) buffer.clear();
        }
    });
    adapterProcess_ = std::move(ap);
    return true;
}

void LlmStreamTracker::StopAdapterProcess() {
    if (!adapterProcess_) return;
    AdapterProcess* ap = adapterProcess_.get();
    ap->stop = true;
#ifdef _WIN32
    if (ap->hStdin) {
        CloseHandle(ap->hStdin);
        ap->hStdin = nullptr;
    }
    if (ap->hProcess) {
        WaitForSingleObject(ap->hProcess, 500);
        DWORD code = 0;
        if (GetExitCodeProcess(ap->hProcess, &code) && code == STILL_ACTIVE) {
            TerminateProcess(ap->hProcess, 0);
            WaitForSingleObject(ap->hProcess, 1000);
        }
    }
    if (ap->reader.joinable()) {
        CancelSynchronousIo(ap->reader.native_handle());
        ap->reader.join();
    }
    if (ap->hStdout) CloseHandle(ap->hStdout);
    if (ap->hProcess) CloseHandle(ap->hProcess);
#else
    if (ap->stdinFd >= 0) {
        ::close(ap->stdinFd);
        ap->stdinFd = -1;
    }
    if (ap->pid > 0) {
        int status = 0;
        if (::waitpid(static_cast<pid_t>(ap->pid), &status, WNOHANG) == 0) {
            ::kill(static_cast<pid_t>(ap->pid), SIGTERM);
            for (int i = 0; i < 20; ++i) {
                if (::waitpid(static_cast<pid_t>(ap->pid), &status, WNOHANG) != 0) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            ::kill(static_cast<pid_t>(ap->pid), SIGKILL);
            ::waitpid(static_cast<pid_t>(ap->pid), &status, 0);
        }
    }
    if (ap->stdoutFd >= 0) {
        ::close(ap->stdoutFd);
        ap->stdoutFd = -1;
    }
    if (ap->reader.joinable()) ap->reader.join();
#endif
    adapterProcess_.reset();
}

void LlmStreamTracker::WriteAdapterLine(const std::string& line) {
    if (!adapterProcess_) return;
    std::string out = line;
    if (!out.empty() && out.back() == '\r') out.pop_back();
    out += "\n";
#ifdef _WIN32
    if (!adapterProcess_->hStdin) return;
    DWORD written = 0;
    WriteFile(adapterProcess_->hStdin, out.data(), static_cast<DWORD>(out.size()), &written, nullptr);
#else
    if (adapterProcess_->stdinFd < 0) return;
    const char* p = out.data();
    size_t left = out.size();
    while (left > 0) {
        ssize_t n = ::write(adapterProcess_->stdinFd, p, left);
        if (n < 0) {
            if (errno == EINTR) continue;
            return;
        }
        p += n;
        left -= static_cast<size_t>(n);
    }
#endif
}

LlmStreamTracker::~LlmStreamTracker() {
    StopAdapterProcess();
}

static void FlushAppenderBytes(BufferedLogAppender& appender, const std::wstring& path,
                               const std::string& bytes) {
    if (path.empty() || bytes.empty()) return;
    if (!appender.IsOpen() || appender.Path() != path) {
        appender.Open(path);
    }
    if (!appender.Append(bytes)) {
        AppendToLogFileWide(path, bytes);
    }
}

void LlmStreamTracker::SetUsageContext(const std::string& role, const std::string& cardId) {
    std::lock_guard<std::mutex> lock(mutex_);
    usageRole_ = role;
    usageCardId_ = cardId;
}

void LlmStreamTracker::Init(int processId, const std::string& agentType, const std::string& streamFilePath,
                            const std::string& supervisorNotes, const std::string& supervisorGoal,
                            const std::string& defaultModel, const std::string& jobId, int attempt) {
    std::lock_guard<std::mutex> lock(mutex_);
    processId_ = processId;
    agentType_ = agentType;
    jobId_ = jobId;
    attempt_ = attempt;
    adapter_.reset();
    if (!agentType.empty()) {
        HanchoAdapter adapter;
        std::string err;
        if (LoadHanchoAdapterFile(HanchoAdapterPathFor(agentType), adapter, err)) {
            adapter_ = std::make_shared<HanchoAdapter>(std::move(adapter));
        }
    }
    if (adapter_ && !adapter_->exec.empty()) {
        StartAdapterProcess();
    }
    {
        std::lock_guard<std::mutex> ioLock(ioMutex_);
        streamAppender_.Close();
        eventsAppender_.Close();
        pendingStreamBytes_.clear();
        pendingEventsBytes_.clear();
    }
    streamFilePath_ = streamFilePath;
    streamFilePathWide_ = Utf8ToWide(streamFilePath);
    eventsFilePathWide_ = Utf8ToWide(HanchoEventsFilePathForStream(streamFilePath));
    streamLineNo_ = 0;

    state_.agentType = agentType;
    state_.model = defaultModel;
    state_.streamFilePath = streamFilePath;
    state_.supervisorNotes = supervisorNotes;
    state_.supervisorGoal = supervisorGoal;
    state_.updatedAt = GetCurrentTimestampStr();
}

void LlmStreamTracker::UpdateSupervisorInfo(const std::string& notes, const std::string& goal) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!notes.empty()) state_.supervisorNotes = notes;
    if (!goal.empty()) state_.supervisorGoal = goal;
    state_.updatedAt = GetCurrentTimestampStr();
}

void LlmStreamTracker::IngestChunk(const char* data, size_t len) {
    if (!data || len == 0) return;
    std::vector<LlmUsagePoint> usage;
    std::vector<std::string> adapterLines;
    std::string pendingStream;
    std::string pendingEvents;
    std::wstring streamPathW;
    std::wstring eventsPathW;
    bool tier3 = false;
    bool agyProbeRequested = false;
    bool openCodeProbeRequested = false;
    std::string agyProbeConversation;
    std::string openCodeProbeSid;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        tier3 = adapter_ && !adapter_->exec.empty() && adapterProcess_ != nullptr;
        lineBuffer_.append(data, len);

        size_t start = 0;
        size_t pos = 0;
        while ((pos = lineBuffer_.find('\n', start)) != std::string::npos) {
            if (discardingLine_) {
                // Tail of an oversized line that was already dropped.
                discardingLine_ = false;
            } else if (tier3) {
                adapterLines.push_back(lineBuffer_.substr(start, pos - start));
            } else {
                ProcessLine(lineBuffer_.substr(start, pos - start));
            }
            start = pos + 1;
        }
        lineBuffer_.erase(0, start);

        // Safety guard against a runaway line without newlines. Splitting it would only
        // yield unparsable fragments, so drop it entirely up to the next newline.
        if (lineBuffer_.size() > kMaxLineBytes) {
            lineBuffer_.clear();
            discardingLine_ = true;
        }
        usage.swap(pendingUsage_);
        pendingStream.swap(pendingStreamBytes_);
        pendingEvents.swap(pendingEventsBytes_);
        streamPathW = streamFilePathWide_;
        eventsPathW = eventsFilePathWide_;
        agyProbeRequested = wantAgyModelProbe_;
        openCodeProbeRequested = wantOpenCodeModelProbe_;
        wantAgyModelProbe_ = false;
        wantOpenCodeModelProbe_ = false;
        if (agyProbeRequested) agyProbeConversation = conversationId_;
        if (openCodeProbeRequested) openCodeProbeSid = openCodeProbeSessionId_;
    }

    // File writes happen after mutex_ is released, one write per buffer.
    if (!pendingStream.empty() || !pendingEvents.empty()) {
        std::lock_guard<std::mutex> ioLock(ioMutex_);
        FlushAppenderBytes(streamAppender_, streamPathW, pendingStream);
        FlushAppenderBytes(eventsAppender_, eventsPathW, pendingEvents);
    }

    if (tier3) {
        for (const auto& line : adapterLines) WriteAdapterLine(line);
    }

    // Model log probes read files, so they run outside mutex_; re-lock briefly to apply.
    std::string foundModel;
    if (agyProbeRequested || openCodeProbeRequested) {
        std::string agyModel;
        std::string openCodeModel;
        if (agyProbeRequested && !agyProbeConversation.empty()) {
            agyModel = ReadAgyModelFromTranscript(agyProbeConversation);
        }
        if (openCodeProbeRequested && !openCodeProbeSid.empty()) {
            openCodeModel = ReadOpenCodeModelFromLog(openCodeProbeSid);
        }
        if (!agyModel.empty()) foundModel = agyModel;
        if (!openCodeModel.empty()) foundModel = openCodeModel;

        std::lock_guard<std::mutex> lock(mutex_);
        if (agyProbeRequested) {
            if (!agyModel.empty()) {
                if (state_.model.empty()) state_.model = agyModel;
                agyProbeAttempts_ = 0;
                agyProbeBackoffMs_ = 1000;
                agyProbeNotBeforeMs_ = 0;
            } else {
                agyProbeAttempts_++;
                agyProbeNotBeforeMs_ = GetNowTickMs() + agyProbeBackoffMs_;
                agyProbeBackoffMs_ = (std::min)(agyProbeBackoffMs_ * 2, kModelProbeMaxBackoffMs);
            }
        }
        if (openCodeProbeRequested) {
            if (!openCodeModel.empty()) {
                if (state_.model.empty()) state_.model = openCodeModel;
                openCodeProbeAttempts_ = 0;
                openCodeProbeBackoffMs_ = 1000;
                openCodeProbeNotBeforeMs_ = 0;
            } else {
                openCodeProbeAttempts_++;
                openCodeProbeNotBeforeMs_ = GetNowTickMs() + openCodeProbeBackoffMs_;
                openCodeProbeBackoffMs_ = (std::min)(openCodeProbeBackoffMs_ * 2, kModelProbeMaxBackoffMs);
            }
        }
    }
    if (!foundModel.empty()) {
        for (auto& pt : usage) {
            if (pt.model.empty()) pt.model = foundModel;
        }
    }

    // Recorded outside mutex_: it takes the global history lock and may do file I/O,
    // which must not block GetState()/GetEvents() callers.
    int64_t nowEpoch = GetNowEpochSec();
    for (const auto& pt : usage) RecordLlmUsagePoint(nowEpoch, pt);
}

void LlmStreamTracker::ProcessLine(const std::string& line) {
    // OpenCode does not emit the model in its JSON stream; recover it from
    // the opencode log lines that are merged into the process output.
    if (agentType_ == "opencode" && state_.model.empty()) {
        auto extractAfter = [&](const std::string& key) -> std::string {
            size_t pos = line.find(key);
            if (pos == std::string::npos) return "";
            size_t after = pos + key.size();
            while (after < line.size() && (line[after] == ' ' || line[after] == '=' || line[after] == '"')) after++;
            size_t end = after;
            while (end < line.size() && line[end] != ' ' && line[end] != '"' && line[end] != '\r' && line[end] != '\n') end++;
            std::string v = line.substr(after, end - after);
            while (!v.empty() && (v.back() == ' ' || v.back() == '"')) v.pop_back();
            return v;
        };
        // "message=stream" lines name provider and model; small=true ones are the title model.
        std::string m = FindOpenCodeModelInLog(line, "");
        if (m.empty()) m = extractAfter("llm.model=");
        if (!m.empty()) state_.model = m;
    }
    std::vector<LlmStreamEvent> parsed;
    if (adapter_) {
        if (line.empty()) return;
        if (!streamFilePathWide_.empty()) {
            std::string writeLine = line;
            if (writeLine.back() != '\n') writeLine += "\r\n";
            pendingStreamBytes_ += writeLine;
        }
        ++streamLineNo_;
        IngestAdapterLine(line, streamLineNo_);
        return;
    }
    if (!ParseLlmStreamLines(line, agentType_, parsed)) {
        return;
    }

    // Save line to persistent stream file (.jsonl) once, even when it yields several events.
    // Partial-message chunks are not saved: the complete message follows on its own line.
    bool persist = parsed.empty();
    for (const auto& ev : parsed) persist = persist || !ev.transient;
    if (persist && !streamFilePathWide_.empty()) {
        std::string writeLine = line;
        if (writeLine.empty() || writeLine.back() != '\n') writeLine += "\r\n";
        pendingStreamBytes_ += writeLine;
        ++streamLineNo_;
    }

    for (auto& ev : parsed) ApplyEvent(ev, line);
}

void LlmStreamTracker::ApplyActivity(const LlmStreamEvent& ev) {
    std::string actKind, actTarget;
    if (DescribeLlmActivity(ev, actKind, actTarget)) {
        // Streamed thinking / reply chunks continue one activity; anything else starts a new one.
        bool continues = actKind == state_.activity && (actKind == "thinking" || actKind == "replying");
        if (!continues) state_.activitySinceEpochMs = ev.recvEpochMs;
        state_.activity = actKind;
        state_.activityTarget = actTarget;
    }
}

void LlmStreamTracker::ApplyPartialEvent(LlmStreamEvent& ev) {
    ev.recvEpochMs = GetNowEpochMs();
    state_.updatedAt = GetCurrentTimestampStr();
    if (!ev.model.empty()) state_.model = ev.model;

    if (ev.type == "tool_call") {
        state_.status = "calling_tool";
        state_.currentTool = ev.toolName;
        state_.currentToolAction = ev.toolAction;
    } else if (ev.type == "thinking" || ev.type == "message") {
        // Chunks of one block accumulate; a new block starts from empty text.
        if (ev.type != partialTextType_ || ev.status == "block_start") {
            partialTextType_ = ev.type;
            partialText_.clear();
        }
        if (partialText_.size() < kMaxPartialTextBytes) partialText_ += ev.content;
        ev.content = partialText_;
        if (ev.type == "thinking") {
            state_.status = "thinking";
            if (!ev.content.empty()) state_.lastThought = Utf8Prefix(ev.content, 160);
        } else {
            state_.status = "generating";
            if (!ev.content.empty()) state_.lastMessage = Utf8Prefix(ev.content, 160);
        }
    } else {
        return;
    }
    ApplyActivity(ev);
}

LlmStreamTracker::UsageBaseline& LlmStreamTracker::MessageBaselineLocked(const std::string& messageId) {
    auto it = messageBaselines_.find(messageId);
    if (it != messageBaselines_.end()) return it->second;
    // Bounded by kMaxTrackedMessages: forget the oldest message ids first.
    while (messageBaselineOrder_.size() >= kMaxTrackedMessages) {
        messageBaselines_.erase(messageBaselineOrder_.front());
        messageBaselineOrder_.pop_front();
    }
    messageBaselineOrder_.push_back(messageId);
    return messageBaselines_[messageId];
}

LlmSubagentState& LlmStreamTracker::SubagentEntryLocked(const std::string& agentId, const std::string& toolUseId,
                                                        int64_t nowMs) {
    for (auto& sub : state_.subagents) {
        if ((!agentId.empty() && sub.id == agentId) || (!toolUseId.empty() && sub.toolUseId == toolUseId)) return sub;
    }
    // Bounded by kMaxSubagents (large): past it, the oldest finished sub-agent goes first.
    if (state_.subagents.size() >= kMaxSubagents) {
        auto finished = std::find_if(state_.subagents.begin(), state_.subagents.end(),
                                     [](const LlmSubagentState& s) { return s.status != "running"; });
        state_.subagents.erase(finished != state_.subagents.end() ? finished : state_.subagents.begin());
    }
    LlmSubagentState sub;
    sub.id = agentId.empty() ? toolUseId : agentId;
    sub.toolUseId = toolUseId;
    sub.parentAgentId = ParentAgentIdLocked(toolUseId);
    sub.startedEpochMs = nowMs;
    state_.subagents.push_back(sub);
    return state_.subagents.back();
}

bool LlmStreamTracker::AnySubagentRunningLocked() const {
    for (const auto& sub : state_.subagents) {
        if (sub.status == "running") return true;
    }
    return false;
}

void LlmStreamTracker::RecordToolUseOwnerLocked(const std::string& toolUseId, const std::string& agentId) {
    if (toolUseId.empty() || toolUseOwners_.count(toolUseId)) return;
    // Bounded by kMaxToolUseOwners: forget the oldest tool_use ids first.
    while (toolUseOwnerOrder_.size() >= kMaxToolUseOwners) {
        toolUseOwners_.erase(toolUseOwnerOrder_.front());
        toolUseOwnerOrder_.pop_front();
    }
    toolUseOwnerOrder_.push_back(toolUseId);
    toolUseOwners_[toolUseId] = agentId;
}

std::string LlmStreamTracker::ParentAgentIdLocked(const std::string& toolUseId) const {
    auto it = toolUseOwners_.find(toolUseId);
    return it == toolUseOwners_.end() ? std::string() : it->second;
}

void LlmStreamTracker::AppendNormalizedEvent(const LlmStreamEvent& ev) {
    if (eventsFilePathWide_.empty()) return;
    std::string parentAgentId;
    if (!ev.agentId.empty()) {
        const std::string& ownerToolUse = ev.parentToolUseId.empty() ? ev.toolUseId : ev.parentToolUseId;
        parentAgentId = ParentAgentIdLocked(ownerToolUse);
    }
    HanchoEventSource source;
    source.processId = processId_;
    source.jobId = jobId_;
    source.attempt = attempt_;
    nlohmann::json event = BuildHanchoEventV1(ev, source, parentAgentId, streamFilePath_, streamLineNo_);
    std::string text = event.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    text += "\r\n";
    pendingEventsBytes_ += text;
}

void LlmStreamTracker::AppendAdapterEvent(const LlmStreamEvent& ev, const std::string& kind,
                                          nlohmann::json data, uint64_t rawLine) {
    if (eventsFilePathWide_.empty() || kind.empty()) return;
    HanchoEventSource source;
    source.processId = processId_;
    source.jobId = jobId_;
    source.attempt = attempt_;
    nlohmann::json event = BuildHanchoEventObject(source, ev.agentType, ev.model, ev.sessionId,
                                                  ev.agentId, "", ev.seq, ev.recvEpochMs, kind,
                                                  std::move(data), streamFilePath_, rawLine);
    std::string text = event.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    text += "\r\n";
    pendingEventsBytes_ += text;
}

void LlmStreamTracker::IngestAdapterLine(const std::string& line, uint64_t rawLine) {
    nlohmann::json data;
    std::string kind = NormalizeHanchoAdapterLine(*adapter_, line, data);
    nlohmann::json shaped{{"kind", kind}, {"data", data}};
    LlmStreamEvent ev = LlmStreamEventFromHanchoV1(shaped);
    ev.agentType = agentType_;
    if (ev.model.empty()) ev.model = state_.model;
    if (ev.sessionId.empty()) ev.sessionId = state_.sessionId;

    if (kind == "raw") {
        ev.seq = nextSeq_++;
        ev.timestamp = GetCurrentTimestampStr();
        ev.recvEpochMs = GetNowEpochMs();
        state_.updatedAt = ev.timestamp;
        AppendAdapterEvent(ev, kind, std::move(data), rawLine);
        return;
    }

    suppressNormalizedWrite_ = true;
    ApplyEvent(ev, line);
    suppressNormalizedWrite_ = false;
    AppendAdapterEvent(ev, kind, std::move(data), rawLine);
}

void LlmStreamTracker::IngestExternalEventLine(const std::string& line) {
    std::string pendingEvents;
    std::wstring eventsPathW;
    std::vector<LlmUsagePoint> usage;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        nlohmann::json parsed = nlohmann::json::parse(line, nullptr, false);
        bool handled = false;
        if (!parsed.is_object()) {
            nlohmann::json data{{"text", line}};
            LlmStreamEvent ev;
            ev.type = "raw";
            ev.agentType = agentType_;
            ev.seq = nextSeq_++;
            ev.timestamp = GetCurrentTimestampStr();
            ev.recvEpochMs = GetNowEpochMs();
            state_.updatedAt = ev.timestamp;
            AppendAdapterEvent(ev, "raw", std::move(data), streamLineNo_);
            handled = true;
        }
        if (!handled) {
            std::string kind = parsed.value("kind", std::string());
            if (!IsHanchoEventKind(kind)) {
                nlohmann::json data{{"text", line}};
                LlmStreamEvent ev;
                ev.type = "raw";
                ev.agentType = agentType_;
                ev.seq = nextSeq_++;
                ev.timestamp = GetCurrentTimestampStr();
                ev.recvEpochMs = GetNowEpochMs();
                state_.updatedAt = ev.timestamp;
                AppendAdapterEvent(ev, "raw", std::move(data), streamLineNo_);
            } else {
                nlohmann::json data = parsed.contains("data") && parsed["data"].is_object()
                                          ? parsed["data"]
                                          : nlohmann::json::object();
                LlmStreamEvent ev = LlmStreamEventFromHanchoV1(parsed);
                ev.agentType = agentType_;
                if (ev.model.empty()) ev.model = state_.model;
                if (ev.sessionId.empty()) ev.sessionId = state_.sessionId;
                if (kind == "raw") {
                    ev.seq = nextSeq_++;
                    ev.timestamp = GetCurrentTimestampStr();
                    ev.recvEpochMs = GetNowEpochMs();
                    state_.updatedAt = ev.timestamp;
                    AppendAdapterEvent(ev, kind, std::move(data), streamLineNo_);
                } else {
                    suppressNormalizedWrite_ = true;
                    ApplyEvent(ev, line);
                    suppressNormalizedWrite_ = false;
                    AppendAdapterEvent(ev, kind, std::move(data), streamLineNo_);
                }
            }
        }
        pendingEvents.swap(pendingEventsBytes_);
        eventsPathW = eventsFilePathWide_;
        usage.swap(pendingUsage_);
    }
    if (!pendingEvents.empty()) {
        std::lock_guard<std::mutex> ioLock(ioMutex_);
        FlushAppenderBytes(eventsAppender_, eventsPathW, pendingEvents);
    }
    if (!usage.empty()) {
        int64_t nowEpoch = GetNowEpochSec();
        for (const auto& pt : usage) RecordLlmUsagePoint(nowEpoch, pt);
    }
}

void LlmStreamTracker::ApplyEvent(LlmStreamEvent& ev, const std::string& line) {
    if (ev.transient) {
        // A sub-agent's chunks do not touch the main agent's live state.
        if (ev.parentToolUseId.empty()) ApplyPartialEvent(ev);
        // Usage chunks still count below; other chunks stop here.
        if (ev.type != "usage") return;
    } else if (ev.type != "usage" && ev.parentToolUseId.empty()) {
        // A complete block replaces the chunks that led up to it.
        partialTextType_.clear();
        partialText_.clear();
    }

    ev.seq = nextSeq_++;
    if (onNormalizedEvent_) {
        onNormalizedEvent_();
    }
    ev.timestamp = GetCurrentTimestampStr();
    ev.recvEpochMs = GetNowEpochMs();
    if (ev.agentType.empty() || ev.agentType == "generic") {
        if (!agentType_.empty()) ev.agentType = agentType_;
    }

    // A sub-agent's line (Claude: parent_tool_use_id set) updates only that sub-agent's entry and
    // the token totals. Its status, activity, tool and message fields belong to the main agent.
    const bool childLine = !ev.parentToolUseId.empty();
    // The agent that issued a tool_use owns it: a sub-agent started by that tool_use is its child.
    if (ev.type == "tool_call") RecordToolUseOwnerLocked(ev.toolUseId, ev.agentId);

    // Update agent state
    state_.eventCount = static_cast<int>(events_.size()) + 1;
    state_.updatedAt = ev.timestamp;

    if (!ev.agentType.empty() && ev.agentType != "generic") {
        state_.agentType = ev.agentType;
    }
    if (ev.stepIndex > 0) {
        state_.stepCount = ev.stepIndex;
    }
    if (!childLine && !ev.model.empty()) {
        state_.model = ev.model;
    }
    // agy does not report model in stream-json; recover it from the agy transcript file.
    // The transcript is re-read at most every kAgyModelProbeIntervalMs, not on every event.
    if (ev.agentType == "agy" && state_.model.empty()) {
        if (conversationId_.empty()) {
            nlohmann::json j2 = nlohmann::json::parse(line, nullptr, false);
            if (!j2.is_discarded()) {
                if (j2.contains("conversation_id") && j2["conversation_id"].is_string()) {
                    conversationId_ = j2["conversation_id"].get<std::string>();
                } else if (j2.contains("step_update") && j2["step_update"].is_object() &&
                           j2["step_update"].contains("conversation_id") && j2["step_update"]["conversation_id"].is_string()) {
                    conversationId_ = j2["step_update"]["conversation_id"].get<std::string>();
                }
            }
        }
        uint64_t nowMs = GetNowTickMs();
        if (!conversationId_.empty() && nowMs >= agyProbeNotBeforeMs_ &&
            agyProbeAttempts_ < kModelProbeMaxAttempts &&
            (lastAgyModelProbeMs_ == 0 || nowMs - lastAgyModelProbeMs_ >= kAgyModelProbeIntervalMs)) {
            lastAgyModelProbeMs_ = nowMs;
            wantAgyModelProbe_ = true;
        }
    }
    // OpenCode run without --model (its configured default) does not name the model in its
    // JSON stream either; its own opencode.log does, per session. The actual file probe runs
    // outside mutex_ after IngestChunk unlocks.
    const bool isOpenCode = (ev.agentType == "opencode" || agentType_ == "opencode");
    if (isOpenCode && state_.model.empty()) {
        const std::string& sid = !ev.sessionId.empty() ? ev.sessionId : state_.sessionId;
        const bool hasUsage = ev.totalTokens > 0 || ev.inputTokens > 0 || ev.outputTokens > 0 || ev.costUsd > 0.0;
        uint64_t nowMs = GetNowTickMs();
        if (!sid.empty()) {
            if (lastOpenCodeProbeSid_ != sid) {
                lastOpenCodeProbeSid_ = sid;
                openCodeProbeAttempts_ = 0;
                openCodeProbeBackoffMs_ = 1000;
                openCodeProbeNotBeforeMs_ = 0;
                lastOpenCodeModelProbeMs_ = 0;
            }
            if (nowMs >= openCodeProbeNotBeforeMs_ && openCodeProbeAttempts_ < kModelProbeMaxAttempts &&
                (hasUsage || lastOpenCodeModelProbeMs_ == 0 ||
                 nowMs - lastOpenCodeModelProbeMs_ >= kOpenCodeModelProbeIntervalMs)) {
                lastOpenCodeModelProbeMs_ = nowMs;
                openCodeProbeSessionId_ = sid;
                wantOpenCodeModelProbe_ = true;
            }
        }
    }

    uint64_t eventTokens = ev.totalTokens;
    if (eventTokens == 0) eventTokens = ev.inputTokens + ev.outputTokens + ev.thinkingTokens + ev.cacheReadTokens + ev.cacheWriteTokens;
    // agy reports usage per step (each DONE agent_response carries only that step's
    // tokens), so every event is already a delta and totals are their sum.
    // OpenCode step_finish tokens are per model step too (input excludes cache reads, as in Claude).
    const bool perStepUsage = (ev.agentType == "agy" || agentType_ == "agy" ||
                               ev.agentType == "opencode" || agentType_ == "opencode");
    if (perStepUsage && (eventTokens > 0 || ev.costUsd > 0.0)) {
        state_.totalTokens += eventTokens;
        state_.costUsd += ev.costUsd;
        LlmUsagePoint pt;
        pt.inputTokens = ev.inputTokens;
        pt.outputTokens = ev.outputTokens;
        pt.thinkingTokens = ev.thinkingTokens;
        pt.cacheReadTokens = ev.cacheReadTokens;
        pt.cacheWriteTokens = ev.cacheWriteTokens;
        pt.totalTokens = eventTokens;
        pt.costUsd = ev.costUsd;
        pt.agentType = ev.agentType.empty() ? agentType_ : ev.agentType;
        pt.model = ev.model.empty() ? state_.model : ev.model;
        pt.role = usageRole_;
        pt.cardId = usageCardId_;
        pendingUsage_.push_back(std::move(pt));
    }
    // Claude reports usage per message: its assistant lines repeat the usage from the start of
    // the message, a message_delta chunk (--include-partial-messages) has the final usage, and the
    // "result" event has the run total. Count per message: each message.id keeps its own baselines
    // and only growth within a message counts. The result event then adds whatever the
    // messages did not report. Cost only comes from the result event.
    const bool perMessageUsage = !perStepUsage && (ev.agentType == "claude" || agentType_ == "claude");
    const bool countTokens = !perMessageUsage || !ev.messageId.empty();
    // Other agents' usage values are usually cumulative; keep the high-water mark so
    // totals do not double-count per-response deltas.
    if (!perStepUsage && !perMessageUsage && ev.totalTokens > state_.totalTokens) state_.totalTokens = ev.totalTokens;
    if (!perStepUsage && ev.costUsd > state_.costUsd) state_.costUsd = ev.costUsd;
    if (!perStepUsage && (((countTokens || ev.runTotal) && eventTokens > 0) || ev.costUsd > 0.0)) {
        uint64_t deltaInput = 0, deltaOutput = 0, deltaThinking = 0, deltaCacheRead = 0, deltaCacheWrite = 0, deltaTotal = 0;
        if (perMessageUsage && ev.runTotal) {
            // The run total covers the messages too; count only what they did not report.
            auto missing = [](uint64_t total, uint64_t counted) -> uint64_t { return total > counted ? total - counted : 0; };
            deltaInput = missing(ev.inputTokens, countedInput_);
            deltaOutput = missing(ev.outputTokens, countedOutput_);
            deltaThinking = missing(ev.thinkingTokens, countedThinking_);
            deltaCacheRead = missing(ev.cacheReadTokens, countedCacheRead_);
            deltaCacheWrite = missing(ev.cacheWriteTokens, countedCacheWrite_);
            // Claude's output_tokens already include its thinking tokens.
            deltaTotal = deltaInput + deltaOutput + deltaCacheRead + deltaCacheWrite;
        } else if (countTokens) {
            // Claude: the baseline of this line's message id. Others: one shared baseline.
            UsageBaseline& base = perMessageUsage ? MessageBaselineLocked(ev.messageId) : lastUsage_;
            // Within a message the usage only grows; a lower value repeats an earlier line.
            auto growth = [&](uint64_t value, uint64_t& last) -> uint64_t {
                if (value < last) {
                    if (perMessageUsage) return 0;
                    last = value;
                    return value;
                }
                uint64_t d = value - last;
                last = value;
                return d;
            };
            deltaInput = growth(ev.inputTokens, base.input);
            deltaOutput = growth(ev.outputTokens, base.output);
            deltaThinking = growth(ev.thinkingTokens, base.thinking);
            deltaCacheRead = growth(ev.cacheReadTokens, base.cacheRead);
            deltaCacheWrite = growth(ev.cacheWriteTokens, base.cacheWrite);
            // Claude's output_tokens already include its thinking tokens.
            deltaTotal = deltaInput + deltaOutput + deltaCacheRead + deltaCacheWrite + (perMessageUsage ? 0 : deltaThinking);
            if (!perMessageUsage && deltaTotal == 0 && eventTokens >= base.total) deltaTotal = eventTokens - base.total;
            base.total = eventTokens;
        }
        if (perMessageUsage) {
            state_.totalTokens += deltaTotal;
            countedInput_ += deltaInput;
            countedOutput_ += deltaOutput;
            countedThinking_ += deltaThinking;
            countedCacheRead_ += deltaCacheRead;
            countedCacheWrite_ += deltaCacheWrite;
            if (childLine && !ev.runTotal) {
                LlmSubagentState& sub = SubagentEntryLocked(ev.agentId, ev.parentToolUseId, ev.recvEpochMs);
                sub.totalTokens += deltaTotal;
            }
        }
        double deltaCost = 0.0;
        if (ev.costUsd > 0.0) {
            deltaCost = (ev.costUsd >= lastUsageCost_) ? (ev.costUsd - lastUsageCost_) : ev.costUsd;
            lastUsageCost_ = ev.costUsd;
        }
        if (deltaTotal > 0 || deltaCost > 0.0) {
            LlmUsagePoint pt;
            pt.inputTokens = deltaInput;
            pt.outputTokens = deltaOutput;
            pt.thinkingTokens = deltaThinking;
            pt.cacheReadTokens = deltaCacheRead;
            pt.cacheWriteTokens = deltaCacheWrite;
            pt.totalTokens = deltaTotal;
            pt.costUsd = deltaCost;
            pt.agentType = ev.agentType.empty() ? agentType_ : ev.agentType;
            pt.model = ev.model.empty() ? state_.model : ev.model;
            pt.role = usageRole_;
            pt.cardId = usageCardId_;
            pendingUsage_.push_back(std::move(pt));
        }
    }

    if (!ev.sessionId.empty()) state_.sessionId = ev.sessionId;
    if (!ev.stopReason.empty() && !childLine) state_.stopReason = ev.stopReason;
    if (!ev.cwd.empty()) state_.cwd = ev.cwd;
    if (ev.toolsOffered > 0) state_.toolsOffered = ev.toolsOffered;
    if (ev.numTurns > 0) state_.numTurns = ev.numTurns;
    if (ev.apiDurationMs > 0) state_.apiDurationMs = ev.apiDurationMs;
    if (ev.permissionDenials > 0) state_.permissionDenials = ev.permissionDenials;
    if (ev.type == "rate_limit") {
        state_.rateLimitType = ev.rateLimitType;
        state_.rateLimitStatus = ev.rateLimitStatus;
        state_.rateLimitUtilization = ev.rateLimitUtilization;
        state_.rateLimitResetsAtSec = ev.rateLimitResetsAtSec;
    }

    // Sub-agent lifecycle: the entry in the list. A sub-agent's own lines update its entry below.
    if (ev.type == "subagent_start") {
        LlmSubagentState& sub = SubagentEntryLocked(ev.agentId, ev.toolUseId, ev.recvEpochMs);
        sub.subagentType = ev.subagentType;
        if (!ev.taskDescription.empty()) sub.description = ev.taskDescription;
        sub.status = "running";
        sub.startedEpochMs = ev.recvEpochMs;
    } else if (ev.type == "subagent_end") {
        LlmSubagentState& sub = SubagentEntryLocked(ev.agentId, ev.toolUseId, ev.recvEpochMs);
        sub.status = ev.taskStatus.empty() ? "completed" : ev.taskStatus;
        sub.endedEpochMs = ev.recvEpochMs;
        if (ev.taskTokens > 0) sub.totalTokens = ev.taskTokens;
        if (ev.taskToolUses > 0) sub.toolUses = static_cast<int>(ev.taskToolUses);
        sub.activity.clear();
        sub.activityTarget.clear();
        // The run's result came first and was waiting for this sub-agent: the run is done now.
        if (resultPending_ && !AnySubagentRunningLocked()) {
            resultPending_ = false;
            state_.status = "completed";
            state_.activity = "done";
            state_.activityTarget.clear();
            state_.activitySinceEpochMs = ev.recvEpochMs;
        }
    }

    if (ev.type == "tool_call" && !ev.toolName.empty()) {
        state_.toolCounts[ev.toolName]++;
    }

    if (childLine) {
        // Only the sub-agent's own counts and what it is doing now.
        LlmSubagentState& sub = SubagentEntryLocked(ev.agentId, ev.parentToolUseId, ev.recvEpochMs);
        if (sub.subagentType.empty()) sub.subagentType = ev.subagentType;
        if (sub.description.empty()) sub.description = ev.taskDescription;
        if (ev.type == "tool_call") sub.toolUses++;
        std::string subKind, subTarget;
        if (DescribeLlmActivity(ev, subKind, subTarget)) {
            sub.activity = subKind;
            sub.activityTarget = subTarget;
        }
    } else {
        if (ev.type == "tool_call") {
            state_.status = "calling_tool";
            state_.currentTool = ev.toolName;
            state_.currentToolAction = ev.toolAction;
            state_.toolCalls++;
        } else if (ev.type == "tool_result") {
            state_.status = "tool_finished";
            if (ev.toolError) state_.toolErrors++;
        } else if (ev.type == "thinking") {
            state_.status = "thinking";
            if (!ev.content.empty()) {
                state_.lastThought = Utf8Prefix(ev.content, 160);
            }
        } else if (ev.type == "message") {
            state_.status = "generating";
            if (!ev.content.empty()) {
                state_.lastMessage = Utf8Prefix(ev.content, 160);
            }
        } else if (ev.type == "status") {
            if (!ev.status.empty()) state_.status = ev.status;
        } else if (ev.type == "error") {
            state_.status = "error";
            state_.lastError = ev.content;
        } else if (ev.type == "result") {
            state_.status = "completed";
        }

        ApplyActivity(ev);

        // A result can arrive while a background sub-agent still runs. The run is not done
        // until that sub-agent ends (its subagent_end then completes the run).
        if (ev.type == "result") {
            resultPending_ = AnySubagentRunningLocked();
            if (resultPending_) {
                state_.status = "running";
                state_.activity = "subagent";
                state_.activityTarget.clear();
                for (const auto& sub : state_.subagents) {
                    if (sub.status != "running") continue;
                    state_.activityTarget = sub.description;
                    state_.activitySinceEpochMs = sub.startedEpochMs;
                    break;
                }
            }
        } else if (ev.type != "subagent_start" && ev.type != "subagent_end" && !ev.transient) {
            resultPending_ = false;
        }
    }

    if (ev.transient) return;  // a usage chunk: counted above, not stored
    if (!suppressNormalizedWrite_) {
        AppendNormalizedEvent(ev);
        // If an event of another type (such as agy's "message" or "tool_result") also carried
        // usage tokens, emit a distinct normalized "usage" event so that the task-queue usage
        // reader and memory ingest can see the tokens.
        const bool hasTokens = (ev.totalTokens > 0 || ev.inputTokens > 0 || ev.outputTokens > 0 ||
                                ev.thinkingTokens > 0 || ev.cacheReadTokens > 0 || ev.cacheWriteTokens > 0 ||
                                ev.costUsd > 0.0);
        if (ev.type != "usage" && ev.type != "step" && hasTokens) {
            LlmStreamEvent usageEv = ev;
            usageEv.type = "usage";
            usageEv.content.clear();
            AppendNormalizedEvent(usageEv);
        }
    }
    try {
        events_.push_back(ev);
    } catch (const std::bad_alloc&) {
        // Out of memory while keeping every event (-1 setting). Free the older half first, then log
        // once and store the event again. Nothing is allocated before the old events are gone.
        events_.erase(events_.begin(), events_.begin() + static_cast<std::ptrdiff_t>(events_.size() / 2));
        if (!loggedAllocFailure_) {
            loggedAllocFailure_ = true;
            WriteAuditLog("llm_stream", "out of memory keeping events (retention -1): dropped the older half of "
                                        "one process's events; lower the event retention setting");
        }
        try {
            events_.push_back(ev);
        } catch (const std::bad_alloc&) {
            // Still no memory: this event is not kept, the run goes on.
        }
    }
    const int64_t maxEvents = GetLlmMaxEvents();
    if (maxEvents > 0) {
        while (events_.size() > static_cast<size_t>(maxEvents)) {
            events_.pop_front();
        }
    }
}

LlmAgentState LlmStreamTracker::GetState() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_;
}

std::vector<LlmStreamEvent> LlmStreamTracker::GetEvents(int tail, const std::string& typeFilter, uint64_t sinceSeq) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<LlmStreamEvent> out;
    if (tail > 0) {
        out.reserve(static_cast<size_t>(tail));
        for (auto it = events_.rbegin(); it != events_.rend(); ++it) {
            if (it->seq <= sinceSeq) break;
            if (!typeFilter.empty() && it->type != typeFilter) continue;
            out.push_back(*it);
            if (static_cast<int>(out.size()) >= tail) break;
        }
        std::reverse(out.begin(), out.end());
        return out;
    }
    out.reserve(events_.size());

    for (const auto& ev : events_) {
        if (ev.seq <= sinceSeq) continue;
        if (!typeFilter.empty() && ev.type != typeFilter) continue;
        out.push_back(ev);
    }
    return out;
}

std::string LlmStreamTracker::GetEventsJson(int tail, const std::string& typeFilter, uint64_t sinceSeq) const {
    auto evs = GetEvents(tail, typeFilter, sinceSeq);
    auto st = GetState();
    return LlmEventsToJson(evs, st);
}

std::string LlmStreamTracker::GetEventsSummary(int tail, const std::string& typeFilter) const {
    auto evs = GetEvents(tail, typeFilter, 0);
    auto st = GetState();
    return LlmEventsToSummary(evs, st);
}

std::string LlmStreamTracker::GetEventsRawJsonl(int tail) const {
    auto evs = GetEvents(tail, "", 0);
    std::string out;
    for (const auto& ev : evs) {
        out += ev.rawJson + "\n";
    }
    return out;
}

bool LlmStreamTracker::HasEvents() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return !events_.empty();
}

uint64_t LlmStreamTracker::EventCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<uint64_t>(events_.size());
}

void LlmStreamTracker::SetOnNormalizedEventCallback(OnNormalizedEventCallback cb) {
    std::lock_guard<std::mutex> lock(mutex_);
    onNormalizedEvent_ = std::move(cb);
}

} // namespace pc