// Shared engine health registry (doc/obsoleted/HanchoExpectations.md 8.6).

#include "engine_health.h"
#include "worker_probe.h"

#include <algorithm>
#include <chrono>
#include <mutex>
#include <set>
#include <sstream>

namespace pc {
namespace engine_health {

namespace {

std::mutex g_fileMutex;
std::mutex g_inFlightMutex;
std::set<std::string> g_inFlightProbes;

std::string Timestamp(int64_t epochMs) {
    if (epochMs <= 0) return "";
    const time_t sec = static_cast<time_t>(epochMs / 1000);
    std::tm local = {};
    if (!LocalTimeFromSec(&sec, &local)) return "";
    char buf[64] = {};
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d",
                  local.tm_year + 1900, local.tm_mon + 1, local.tm_mday,
                  local.tm_hour, local.tm_min, local.tm_sec);
    return buf;
}

std::string ToLowerAscii(const std::string& s) {
    std::string out = s;
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

bool IsRateLimitedClass(const std::string& s) {
    const std::string l = ToLowerAscii(s);
    return l.find("rate") != std::string::npos || l.find("quota") != std::string::npos ||
           l.find("429") != std::string::npos || l.find("insufficient") != std::string::npos;
}

bool ParseStore(const std::string& text, Store& out, std::string& err) {
    err.clear();
    out = Store();
    if (text.empty()) return true;
    json j = json::parse(text, nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        err = "engine-health.json is not a JSON object";
        return false;
    }
    auto engines = j.find("engines");
    if (engines == j.end() || !engines->is_object()) return true;
    for (auto it = engines->begin(); it != engines->end(); ++it) {
        const std::string key = it.key();
        const size_t slash = key.find('/');
        const std::string engine = slash == std::string::npos ? key : key.substr(0, slash);
        const std::string model = slash == std::string::npos ? "" : key.substr(slash + 1);
        out.entries[key] = Entry::FromJson(it.value(), engine, model);
    }
    return true;
}

CachedJsonFile<Store>& HealthCache() {
    static CachedJsonFile<Store> cache;
    return cache;
}

bool LoadUnlocked(const std::wstring& path, Store& out, std::string& err) {
    return HealthCache().GetOrLoad(path, ParseStore, out, err);
}

bool SaveUnlocked(const std::wstring& path, const Store& store, std::string& err) {
    try {
        WriteFileAtomicWide(path, store.ToJson().dump(2) + "\n", /*durable=*/false);
        HealthCache().Update(path, store);
        return true;
    } catch (const std::exception& e) {
        err = e.what();
        return false;
    }
}

} // namespace

ScopedProbeGuard::ScopedProbeGuard(const std::string& engine, const std::string& model)
    : key_(Key(engine, model)) {
    std::lock_guard<std::mutex> lock(g_inFlightMutex);
    acquired_ = g_inFlightProbes.insert(key_).second;
}

ScopedProbeGuard::~ScopedProbeGuard() {
    if (!acquired_) return;
    std::lock_guard<std::mutex> lock(g_inFlightMutex);
    g_inFlightProbes.erase(key_);
}

bool IsProbeInFlight(const std::string& engine, const std::string& model) {
    std::lock_guard<std::mutex> lock(g_inFlightMutex);
    return g_inFlightProbes.count(Key(engine, model)) > 0;
}

int64_t NowEpochMs() {
    return static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
}

std::string Key(const std::string& engine, const std::string& model) {
    return engine + "/" + model;
}

std::wstring DefaultPath() {
    return PathJoinWide(GetEffectiveDataDirectoryWide(), L"engine-health.json");
}

std::wstring EventsPath() {
    return PathJoinWide(GetEffectiveDataDirectoryWide(), L"engine-health.events.jsonl");
}

Settings LoadSettings() {
    Settings s;
    static CachedJsonFile<json> cache;
    const std::wstring configPath =
        PathJoinWide(GetEffectiveDataDirectoryWide(), L"config.json");
    const auto parser = [](const std::string& content, json& out, std::string& outErr) -> bool {
        (void)outErr;
        out = json::object();
        if (content.empty()) return true;
        json parsed = json::parse(content, nullptr, false);
        if (!parsed.is_discarded() && parsed.is_object()) out = std::move(parsed);
        return true;
    };
    json cfg;
    std::string parseErr;
    if (!cache.GetOrLoad(configPath, parser, cfg, parseErr) || !cfg.is_object()) return s;
    auto eh = cfg.find("engine_health");
    if (eh == cfg.end() || !eh->is_object()) return s;
    auto getInt = [&](const char* key, int def) {
        auto it = eh->find(key);
        return (it != eh->end() && it->is_number()) ? it->get<int>() : def;
    };
    s.probeInitialSec = getInt("probe_initial_sec", kDefaultProbeInitialSec);
    if (s.probeInitialSec < 1) s.probeInitialSec = 1;
    s.probeMaxSec = getInt("probe_max_sec", kDefaultProbeMaxSec);
    if (s.probeMaxSec < s.probeInitialSec) s.probeMaxSec = s.probeInitialSec;
    s.recentSuccessSec = getInt("recent_success_sec", kDefaultRecentSuccessSec);
    if (s.recentSuccessSec < 1) s.recentSuccessSec = 1;
    s.probeTimeoutSec = getInt("probe_timeout_sec", 60);
    if (s.probeTimeoutSec < 1) s.probeTimeoutSec = 60;
    s.maxProbeFailures = getInt("probe_max_failures", kDefaultMaxProbeFailures);
    if (s.maxProbeFailures < 1) s.maxProbeFailures = 1;
    return s;
}

int64_t NextProbeDelayMs(const Settings& settings, int probeCount) {
    int64_t sec = settings.probeInitialSec;
    for (int i = 0; i < probeCount && sec < settings.probeMaxSec; ++i) {
        if (sec > settings.probeMaxSec / 2) { sec = settings.probeMaxSec; break; }
        sec *= 2;
    }
    if (sec > settings.probeMaxSec) sec = settings.probeMaxSec;
    return sec * 1000;
}

json Entry::ToJson() const {
    json j = {
        {"status", status},
        {"since", sinceMs},
        {"reason", reason},
        {"nextProbeAt", nextProbeAtMs},
        {"probeCount", probeCount},
        {"lastError", lastError},
        {"lastProbeFailure", lastProbeFailure},
        {"lastProbeAt", lastProbeAtMs},
        {"retryAt", retryAtMs},
        {"lastSuccessAt", lastSuccessMs},
        {"zeroEventFailures", zeroEventFailures},
    };
    return j;
}

Entry Entry::FromJson(const json& j, const std::string& engine, const std::string& model) {
    Entry e;
    e.engine = engine;
    e.model = model;
    if (!j.is_object()) return e;
    e.status = j.value("status", std::string("healthy"));
    if (e.status != "down" && e.status != "unusable") e.status = "healthy";
    e.sinceMs = j.value("since", static_cast<int64_t>(0));
    e.reason = j.value("reason", std::string());
    e.nextProbeAtMs = j.value("nextProbeAt", static_cast<int64_t>(0));
    e.probeCount = j.value("probeCount", 0);
    e.lastError = j.value("lastError", std::string());
    e.lastProbeFailure = j.value("lastProbeFailure", std::string());
    e.lastProbeAtMs = j.value("lastProbeAt", static_cast<int64_t>(0));
    e.retryAtMs = j.value("retryAt", static_cast<int64_t>(0));
    e.lastSuccessMs = j.value("lastSuccessAt", static_cast<int64_t>(0));
    e.zeroEventFailures = j.value("zeroEventFailures", 0);
    return e;
}

std::string Entry::HoldReason() const {
    std::ostringstream oss;
    if (status == "unusable") {
        oss << "engine unusable: " << Key(engine, model) << " since " << Timestamp(sinceMs)
            << " (probing stopped: reached the probe limit after " << probeCount
            << " failed probes";
        if (!lastProbeFailure.empty()) oss << "; last probe failure: " << lastProbeFailure;
        if (!reason.empty()) oss << "; initial reason: " << reason;
        oss << "; reset with 'hancho-cli agent health --reset " << Key(engine, model) << "')";
        return oss.str();
    }
    oss << "engine down: " << Key(engine, model) << " since " << Timestamp(sinceMs);
    if (!reason.empty()) oss << " (" << reason << ")";
    return oss.str();
}

json Store::ToJson() const {
    json engines = json::object();
    for (const auto& kv : entries) engines[kv.first] = kv.second.ToJson();
    return json{{"version", 1}, {"engines", engines}};
}

bool Load(const std::wstring& path, Store& out, std::string& err) {
    std::lock_guard<std::mutex> lock(g_fileMutex);
    return LoadUnlocked(path, out, err);
}

bool Save(const std::wstring& path, const Store& store, std::string& err) {
    std::lock_guard<std::mutex> lock(g_fileMutex);
    return SaveUnlocked(path, store, err);
}

Entry* Find(Store& store, const std::string& engine, const std::string& model) {
    auto it = store.entries.find(Key(engine, model));
    return it == store.entries.end() ? nullptr : &it->second;
}

const Entry* Find(const Store& store, const std::string& engine, const std::string& model) {
    auto it = store.entries.find(Key(engine, model));
    return it == store.entries.end() ? nullptr : &it->second;
}

bool IsDown(const Store& store, const std::string& engine, const std::string& model) {
    const Entry* e = Find(store, engine, model);
    return e && (e->status == "down" || e->status == "unusable");
}

bool ProbeDue(const Entry& entry, int64_t nowMs) {
    if (entry.status != "down") return false;
    if (entry.nextProbeAtMs > nowMs) return false;
    if (entry.retryAtMs > nowMs) return false;
    return true;
}

bool IsDownWorthyFailure(const std::string& failureClass) {
    const std::string l = ToLowerAscii(failureClass);
    if (l.empty()) return false;
    return l == "startup_hang" || l == "probe_failed" || l == "startup_timed_out" ||
           IsRateLimitedClass(l) || l.find("quota") != std::string::npos;
}

void EmitEvent(const std::string& type, const std::string& engine, const std::string& model,
               const std::string& reason, int64_t sinceMs, int64_t nextProbeAtMs) {
    json ev = {
        {"type", type},
        {"engine", engine},
        {"model", model},
        {"key", Key(engine, model)},
        {"reason", reason},
        {"since", sinceMs},
        {"nextProbeAt", nextProbeAtMs},
        {"timestamp", GetCurrentTimestampStr()},
    };
    AppendToLogFileWide(EventsPath(), ev.dump() + "\r\n");
}

bool MarkDown(const std::wstring& path, const std::string& engine, const std::string& model,
              const std::string& failureClass, const std::string& detail, int64_t nowMs,
              int64_t retryAtMs, const Settings& settings) {
    if (!IsDownWorthyFailure(failureClass)) return false;
    bool wasDown = false;
    int64_t sinceMs = 0;
    int64_t nextProbeAtMs = 0;
    {
        std::lock_guard<std::mutex> lock(g_fileMutex);
        Store store;
        std::string err;
        if (!LoadUnlocked(path, store, err)) return false;
        Entry& e = store.entries[Key(engine, model)];
        // An unusable terminal state is not silently revived by later job failures.
        if (e.status == "unusable") return false;
        e.engine = engine;
        e.model = model;
        wasDown = e.status == "down";
        if (!wasDown) {
            e.status = "down";
            e.sinceMs = nowMs;
            e.probeCount = 0;
            e.nextProbeAtMs = nowMs + NextProbeDelayMs(settings, 0);
        }
        e.reason = failureClass;
        e.lastError = detail.empty() ? failureClass : detail;
        if (retryAtMs > 0) e.retryAtMs = retryAtMs;
        if (e.retryAtMs > e.nextProbeAtMs) e.nextProbeAtMs = e.retryAtMs;
        sinceMs = e.sinceMs;
        nextProbeAtMs = e.nextProbeAtMs;
        if (!SaveUnlocked(path, store, err)) return false;
    }
    if (!wasDown) EmitEvent("engineDown", engine, model, failureClass, sinceMs, nextProbeAtMs);
    return true;
}

bool MarkHealthy(const std::wstring& path, const std::string& engine, const std::string& model,
                 const std::string& reason, int64_t nowMs) {
    bool wasDown = false;
    {
        std::lock_guard<std::mutex> lock(g_fileMutex);
        Store store;
        std::string err;
        if (!LoadUnlocked(path, store, err)) return false;
        Entry* e = Find(store, engine, model);
        if (!e) return true;
        wasDown = e->status == "down" || e->status == "unusable";
        e->status = "healthy";
        e->sinceMs = 0;
        e->nextProbeAtMs = 0;
        e->retryAtMs = 0;
        e->probeCount = 0;
        e->zeroEventFailures = 0;
        e->lastSuccessMs = nowMs;
        e->reason.clear();
        e->lastError.clear();
        e->lastProbeFailure.clear();
        e->lastProbeAtMs = 0;
        if (!SaveUnlocked(path, store, err)) return false;
    }
    if (wasDown) EmitEvent("engineRecovered", engine, model, reason, 0, 0);
    return true;
}

bool MarkSuccess(const std::wstring& path, const std::string& engine, const std::string& model,
                 int64_t nowMs) {
    std::lock_guard<std::mutex> lock(g_fileMutex);
    Store store;
    std::string err;
    if (!LoadUnlocked(path, store, err)) return false;
    const Entry* existing = Find(store, engine, model);
    if (existing && existing->status == "healthy" && existing->zeroEventFailures == 0 &&
        nowMs - existing->lastSuccessMs < 10000) {
        return true;
    }
    Entry& e = store.entries[Key(engine, model)];
    e.engine = engine;
    e.model = model;
    e.lastSuccessMs = nowMs;
    e.zeroEventFailures = 0;
    return SaveUnlocked(path, store, err);
}

bool RecordFailure(const std::wstring& path, const std::string& engine, const std::string& model,
                   const std::string& failureClass, const std::string& detail,
                   bool zeroEventFailure, int64_t nowMs, int64_t retryAtMs,
                   const Settings& settings) {
    const bool downWorthy = IsDownWorthyFailure(failureClass);
    bool emitDown = false;
    int64_t sinceMs = 0;
    int64_t nextProbeAtMs = 0;
    {
        std::lock_guard<std::mutex> lock(g_fileMutex);
        Store store;
        std::string err;
        if (!LoadUnlocked(path, store, err)) return false;
        const std::string key = Key(engine, model);
        bool changed = false;
        if (downWorthy) {
            Entry& e = store.entries[key];
            // An unusable terminal state is not silently revived by later job failures.
            if (e.status != "unusable") {
                e.engine = engine;
                e.model = model;
                const bool wasDown = e.status == "down";
                if (!wasDown) {
                    e.status = "down";
                    e.sinceMs = nowMs;
                    e.probeCount = 0;
                    e.nextProbeAtMs = nowMs + NextProbeDelayMs(settings, 0);
                    emitDown = true;
                }
                e.reason = failureClass;
                e.lastError = detail.empty() ? failureClass : detail;
                if (retryAtMs > 0) e.retryAtMs = retryAtMs;
                if (e.retryAtMs > e.nextProbeAtMs) e.nextProbeAtMs = e.retryAtMs;
                sinceMs = e.sinceMs;
                nextProbeAtMs = e.nextProbeAtMs;
                changed = true;
            }
        }
        if (zeroEventFailure) {
            Entry& e = store.entries[key];
            e.engine = engine;
            e.model = model;
            e.zeroEventFailures++;
            changed = true;
        }
        if (changed && !SaveUnlocked(path, store, err)) return false;
    }
    if (emitDown) EmitEvent("engineDown", engine, model, failureClass, sinceMs, nextProbeAtMs);
    return true;
}

bool RecordZeroEventFailure(const std::wstring& path, const std::string& engine,
                            const std::string& model, int64_t nowMs) {
    std::lock_guard<std::mutex> lock(g_fileMutex);
    Store store;
    std::string err;
    if (!LoadUnlocked(path, store, err)) return false;
    Entry& e = store.entries[Key(engine, model)];
    e.engine = engine;
    e.model = model;
    e.zeroEventFailures++;
    (void)nowMs;
    return SaveUnlocked(path, store, err);
}

bool RecordFailedProbe(const std::wstring& path, const std::string& engine,
                       const std::string& model, const std::string& failureClass,
                       const std::string& detail, int64_t nowMs, const Settings& settings) {
    bool becameUnusable = false;
    std::string lastProbeCls;
    int64_t sinceMs = 0;
    {
        std::lock_guard<std::mutex> lock(g_fileMutex);
        Store store;
        std::string err;
        if (!LoadUnlocked(path, store, err)) return false;
        Entry* e = Find(store, engine, model);
        if (!e || e->status != "down") return true;
        e->probeCount++;
        lastProbeCls = failureClass.empty() ? "probe_failed" : failureClass;
        if (e->reason.empty()) e->reason = lastProbeCls;
        e->lastProbeFailure = lastProbeCls;
        e->lastProbeAtMs = nowMs;
        e->lastError = detail.empty() ? lastProbeCls : detail;
        sinceMs = e->sinceMs;
        if (e->probeCount >= std::max(1, settings.maxProbeFailures)) {
            e->status = "unusable";
            e->nextProbeAtMs = 0;
            e->retryAtMs = 0;
            becameUnusable = true;
        } else {
            int64_t delayMs = NextProbeDelayMs(settings, e->probeCount);
            if (IsRateLimitedClass(e->reason) && e->retryAtMs > 0 && nowMs >= e->retryAtMs) {
                delayMs = std::min<int64_t>(delayMs, 15 * 60 * 1000);
            }
            e->nextProbeAtMs = nowMs + delayMs;
            if (e->retryAtMs > e->nextProbeAtMs) e->nextProbeAtMs = e->retryAtMs;
        }
        if (!SaveUnlocked(path, store, err)) return false;
    }
    if (becameUnusable) {
        EmitEvent("engineUnusable", engine, model,
                  "probe_limit_reached (" + lastProbeCls + ")", sinceMs, 0);
    }
    return true;
}

bool Reset(const std::wstring& path, const std::string& engine, const std::string& model,
           int64_t nowMs) {
    return MarkHealthy(path, engine, model, "manual reset", nowMs);
}

ProbeRunResult RunDueHealthProbes(const std::wstring& healthPath, int64_t nowMs,
                                  const Settings& settings) {
    ProbeRunResult result;
    Store store;
    std::string err;
    if (!Load(healthPath, store, err)) return result;
    std::vector<std::pair<std::string, std::string>> due;
    for (const auto& kv : store.entries) {
        if (ProbeDue(kv.second, nowMs)) due.push_back({kv.second.engine, kv.second.model});
    }
    if (due.empty()) return result;

    WorkerEngineRegistry registry;
    const std::wstring enginesPath = PathJoinWide(GetEffectiveDataDirectoryWide(), L"engines.json");
    if (PathExistsWide(enginesPath)) registry.LoadFromJson(ReadFileUtf8Wide(enginesPath), err);
    ProbeOptions options;
    options.timeoutSec = settings.probeTimeoutSec;
    options.noCache = true;   // health probes must not be answered from the 10-minute cache
    options.ttlSuccessSec = 0;
    options.ttlFailureSec = 0;
    for (const auto& em : due) {
        ScopedProbeGuard guard(em.first, em.second);
        if (!guard.Acquired()) continue;
        // Re-check after acquiring the in-flight guard in case another thread just finished.
        Store latest;
        std::string latestErr;
        if (Load(healthPath, latest, latestErr)) {
            const Entry* e = Find(latest, em.first, em.second);
            if (!e || !ProbeDue(*e, nowMs)) continue;
        }
        ProbeOutcome out = ProbeEngine(registry, em.first, em.second, options);
        result.probed++;
        if (out.ok) {
            if (MarkHealthy(healthPath, em.first, em.second, "probe succeeded", NowEpochMs()))
                result.recovered++;
        } else {
            const std::string cls = out.failureClass.empty() ? "probe_failed" : out.failureClass;
            if (RecordFailedProbe(healthPath, em.first, em.second, cls, out.detail, NowEpochMs(), settings))
                result.failed++;
        }
    }
    return result;
}

bool ProbeEngineIfDue(const std::wstring& healthPath, const std::string& engine,
                      const std::string& model, int64_t nowMs, const Settings& settings) {
    Store store;
    std::string err;
    if (!Load(healthPath, store, err)) return true;
    const Entry* e = Find(store, engine, model);
    if (!e || e->status != "down") return true;
    if (!ProbeDue(*e, nowMs)) return false;

    ScopedProbeGuard guard(engine, model);
    if (!guard.Acquired()) return false;

    // Re-check after acquiring the in-flight guard in case another thread just finished.
    if (!Load(healthPath, store, err)) return true;
    e = Find(store, engine, model);
    if (!e || e->status != "down") return true;
    if (!ProbeDue(*e, nowMs)) return false;

    WorkerEngineRegistry registry;
    const std::wstring enginesPath = PathJoinWide(GetEffectiveDataDirectoryWide(), L"engines.json");
    if (PathExistsWide(enginesPath)) registry.LoadFromJson(ReadFileUtf8Wide(enginesPath), err);
    ProbeOptions options;
    options.timeoutSec = settings.probeTimeoutSec;
    options.noCache = true;   // health probes must not be answered from the 10-minute cache
    options.ttlSuccessSec = 0;
    options.ttlFailureSec = 0;
    ProbeOutcome out = ProbeEngine(registry, engine, model, options);
    if (out.ok) {
        MarkHealthy(healthPath, engine, model, "probe succeeded", NowEpochMs());
        return true;
    }
    const std::string cls = out.failureClass.empty() ? "probe_failed" : out.failureClass;
    RecordFailedProbe(healthPath, engine, model, cls, out.detail, NowEpochMs(), settings);
    return false;
}

bool IsEngineDown(const std::wstring& healthPath, const std::string& engine,
                  const std::string& model) {
    Store store;
    std::string err;
    if (!Load(healthPath, store, err)) return false;
    return IsDown(store, engine, model);
}

bool HasAnyDown(const std::wstring& path) {
    Store store;
    std::string err;
    if (!Load(path, store, err)) return false;
    for (const auto& kv : store.entries) {
        if (kv.second.status == "down" || kv.second.status == "unusable") return true;
    }
    return false;
}

int64_t EarliestProbeAtMs(const std::wstring& path) {
    Store store;
    std::string err;
    if (!Load(path, store, err)) return 0;
    int64_t earliest = 0;
    for (const auto& kv : store.entries) {
        if (kv.second.status != "down") continue;
        const int64_t at = std::max(kv.second.nextProbeAtMs, kv.second.retryAtMs);
        if (earliest == 0 || at < earliest) earliest = at;
    }
    return earliest;
}

void SyncManualProbe(const std::wstring& healthPath, const std::string& engine,
                     const std::string& model, bool ok, const std::string& failureClass,
                     const std::string& detail, int64_t nowMs, const Settings& settings) {
    if (ok) {
        MarkHealthy(healthPath, engine, model, "probe succeeded (manual)", nowMs);
    } else {
        const std::string cls = failureClass.empty() ? "probe_failed" : failureClass;
        RecordFailedProbe(healthPath, engine, model, cls, detail, nowMs, settings);
    }
}

} // namespace engine_health
} // namespace pc
