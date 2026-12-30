#include "routine_schedule.h"

#include "common.h"
#include "routine.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <ctime>

namespace pc {

using json = nlohmann::json;

namespace {

constexpr int kTickSeconds = 10;
// A start that is later than this was missed (sleep, Core not running, clock moved forward).
constexpr int64_t kLateGraceSeconds = 120;
constexpr int kMaxIntervalMinutes = 31 * 24 * 60;
const char* const kDayNames[7] = {"sun", "mon", "tue", "wed", "thu", "fri", "sat"};

json ErrorJson(const std::string& msg) {
    return json{{"ok", false}, {"error", msg}};
}

std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::tm LocalTm(std::time_t t) {
    std::tm local = {};
#ifdef _WIN32
    localtime_s(&local, &t);
#else
    localtime_r(&t, &local);
#endif
    return local;
}

std::string FormatLocal(int64_t epoch) {
    if (epoch <= 0) return "";
    const std::tm t = LocalTm(static_cast<std::time_t>(epoch));
    char buf[40] = {};
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d", t.tm_year + 1900, t.tm_mon + 1,
                  t.tm_mday, t.tm_hour, t.tm_min);
    return buf;
}

std::string FormatTime(int minuteOfDay) {
    char buf[16] = {};
    std::snprintf(buf, sizeof(buf), "%02d:%02d", minuteOfDay / 60, minuteOfDay % 60);
    return buf;
}

bool ParseTime(const std::string& text, int& outMinuteOfDay) {
    const size_t colon = text.find(':');
    if (colon == 0 || colon == std::string::npos || colon > 2 || text.size() != colon + 3) return false;
    for (size_t i = 0; i < text.size(); ++i) {
        if (i != colon && !std::isdigit(static_cast<unsigned char>(text[i]))) return false;
    }
    const int h = std::stoi(text.substr(0, colon));
    const int m = std::stoi(text.substr(colon + 1));
    if (h > 23 || m > 59) return false;
    outMinuteOfDay = h * 60 + m;
    return true;
}

bool ParseDays(const json& value, int& outMask) {
    if (!value.is_array()) return false;
    int mask = 0;
    for (const auto& item : value) {
        if (!item.is_string()) return false;
        const std::string day = Lower(item.get<std::string>());
        const auto it = std::find(std::begin(kDayNames), std::end(kDayNames), day);
        if (it == std::end(kDayNames)) return false;
        mask |= 1 << static_cast<int>(it - std::begin(kDayNames));
    }
    outMask = mask;
    return true;
}

// Applies the user-editable fields of `j`. Returns an error message, empty when valid.
std::string ApplyFields(const json& j, RoutineSchedule& s) {
    if (j.contains("enabled")) {
        if (!j["enabled"].is_boolean()) return "enabled must be true or false";
        s.enabled = j["enabled"].get<bool>();
    }
    if (j.contains("catchUp")) {
        if (!j["catchUp"].is_boolean()) return "catchUp must be true or false";
        s.catchUp = j["catchUp"].get<bool>();
    }
    if (j.contains("mode")) {
        if (!j["mode"].is_string()) return "mode must be interval, daily or weekly";
        s.mode = Lower(j["mode"].get<std::string>());
    }
    if (s.mode != "interval" && s.mode != "daily" && s.mode != "weekly") {
        return "mode must be interval, daily or weekly";
    }
    if (j.contains("everyMinutes")) {
        if (!j["everyMinutes"].is_number_integer()) return "everyMinutes must be an integer";
        const int64_t v = j["everyMinutes"].get<int64_t>();
        if (v < 1 || v > kMaxIntervalMinutes) {
            return "everyMinutes must be between 1 and " + std::to_string(kMaxIntervalMinutes);
        }
        s.everyMinutes = static_cast<int>(v);
    }
    if (j.contains("time") && (!j["time"].is_string() || !ParseTime(j["time"].get<std::string>(), s.minuteOfDay))) {
        return "time must be HH:MM (00:00 to 23:59)";
    }
    if (j.contains("days") && !ParseDays(j["days"], s.days)) {
        return "days must be a list of sun, mon, tue, wed, thu, fri, sat";
    }
    if (s.mode == "weekly" && s.days == 0) return "a weekly schedule needs at least one day";
    return "";
}

std::string Str(const json& j, const char* key) {
    const auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}

std::wstring StorePath() {
    return PathJoinWide(GetEffectiveDataDirectoryWide(), L"routine-schedules.json");
}

// The latest distance a valid next start can have. Anything further means the clock went back.
int64_t MaxWaitSeconds(const RoutineSchedule& s) {
    if (s.mode == "interval") return static_cast<int64_t>(s.everyMinutes) * 60;
    return (s.mode == "daily" ? 1 : 7) * 86400LL + 7200;  // slack for daylight saving changes
}

} // namespace

json RoutineSchedule::ToJson() const {
    json dayList = json::array();
    for (int d = 0; d < 7; ++d) {
        if (days & (1 << d)) dayList.push_back(kDayNames[d]);
    }
    return json{{"name", name}, {"cwd", cwd}, {"path", path}, {"enabled", enabled}, {"mode", mode},
                {"everyMinutes", everyMinutes}, {"time", FormatTime(minuteOfDay)}, {"days", dayList},
                {"catchUp", catchUp}, {"nextRunAt", nextRunAt}, {"taskId", taskId},
                {"lastFiredAt", lastFiredAt}, {"lastResult", lastResult}, {"lastError", lastError},
                {"lastRunId", lastRunId}, {"lastRunState", lastRunState}};
}

bool RoutineSchedule::FromJson(const json& j, RoutineSchedule& out) {
    if (!j.is_object()) return false;
    RoutineSchedule s;
    s.name = Str(j, "name");
    s.cwd = Str(j, "cwd");
    s.path = Str(j, "path");
    if (s.name.empty() || s.path.empty() || !ApplyFields(j, s).empty()) return false;
    if (j.contains("nextRunAt") && j["nextRunAt"].is_number_integer()) {
        s.nextRunAt = j["nextRunAt"].get<int64_t>();
    }
    s.taskId = Str(j, "taskId");
    s.lastFiredAt = Str(j, "lastFiredAt");
    s.lastResult = Str(j, "lastResult");
    s.lastError = Str(j, "lastError");
    s.lastRunId = Str(j, "lastRunId");
    s.lastRunState = Str(j, "lastRunState");
    out = std::move(s);
    return true;
}

int64_t ComputeNextRoutineStart(const RoutineSchedule& s, int64_t now) {
    if (s.mode == "interval") {
        const int64_t step = static_cast<int64_t>(s.everyMinutes) * 60;
        // Keep the rhythm of the previous start instead of drifting by the polling delay.
        if (s.nextRunAt > 0 && s.nextRunAt <= now) {
            return s.nextRunAt + ((now - s.nextRunAt) / step + 1) * step;
        }
        return now + step;
    }
    for (int offset = 0; offset <= 8; ++offset) {
        std::tm t = LocalTm(static_cast<std::time_t>(now));
        t.tm_mday += offset;
        t.tm_hour = s.minuteOfDay / 60;
        t.tm_min = s.minuteOfDay % 60;
        t.tm_sec = 0;
        t.tm_isdst = -1;
        const std::time_t at = std::mktime(&t);
        if (at == static_cast<std::time_t>(-1) || static_cast<int64_t>(at) <= now) continue;
        if (s.mode == "weekly" && !(s.days & (1 << t.tm_wday))) continue;
        return static_cast<int64_t>(at);
    }
    return 0;
}

bool RoutineScheduler::IsFinalRunState(const std::string& state) {
    return state == "succeeded" || state == "failed" || state == "cancelled" || state == "lost";
}

RoutineScheduler::RoutineScheduler(RunFn run, LastRunFn lastRun)
    : run_(std::move(run)), lastRun_(std::move(lastRun)) {}

RoutineScheduler::~RoutineScheduler() {
    Stop();
}

void RoutineScheduler::Start() {
    {
        std::lock_guard<std::mutex> lock(waitMutex_);
        if (!stop_) return;
        stop_ = false;
    }
    thread_ = std::thread(&RoutineScheduler::Loop, this);
}

void RoutineScheduler::Stop() {
    {
        std::lock_guard<std::mutex> lock(waitMutex_);
        stop_ = true;
    }
    waitCv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void RoutineScheduler::Loop() {
    std::unique_lock<std::mutex> lock(waitMutex_);
    while (!waitCv_.wait_for(lock, std::chrono::seconds(kTickSeconds), [this]() { return stop_; })) {
        lock.unlock();
        try {
            Tick(static_cast<int64_t>(std::time(nullptr)));
        } catch (const std::exception& e) {
            WriteAuditLog("ROUTINE_SCHEDULE", std::string("tick failed: ") + e.what());
        }
        lock.lock();
    }
}

void RoutineScheduler::LoadLocked() {
    if (loaded_) return;
    loaded_ = true;
    const std::wstring path = StorePath();
    if (!PathExistsWide(path)) return;
    const std::string text = ReadFileUtf8Wide(path);
    const json doc = json::parse(text, nullptr, false);
    if (!doc.is_object() || !doc.contains("schedules") || !doc["schedules"].is_array()) {
        // Keep the unreadable file: the next save would overwrite it.
        WriteFileAtomicWide(path + L".bad", text);
        WriteAuditLog("ROUTINE_SCHEDULE", "routine-schedules.json is unreadable; copied to .bad");
        return;
    }
    for (const auto& item : doc["schedules"]) {
        RoutineSchedule s;
        if (RoutineSchedule::FromJson(item, s)) schedules_.push_back(std::move(s));
        else WriteAuditLog("ROUTINE_SCHEDULE", "ignored an invalid schedule: " + item.dump());
    }
}

bool RoutineScheduler::SaveLocked() {
    json list = json::array();
    for (const auto& s : schedules_) list.push_back(s.ToJson());
    const std::string text = json{{"schedules", std::move(list)}}.dump(2);
    WriteFileAtomicWide(StorePath(), text);
    if (ReadFileUtf8Wide(StorePath()) == text) return true;
    WriteAuditLog("ROUTINE_SCHEDULE", "failed to write routine-schedules.json");
    return false;
}

RoutineSchedule* RoutineScheduler::FindLocked(const std::string& path) {
    const std::string key = Lower(path);
    for (auto& s : schedules_) {
        if (Lower(s.path) == key) return &s;
    }
    return nullptr;
}

json RoutineScheduler::Set(const json& req, const std::string& cwd) {
    const std::string name = Str(req, "name");
    if (!RoutineManager::ValidName(name)) return ErrorJson("invalid routine name");
    const std::string absCwd = ResolveAbsolutePathUtf8(cwd.empty() ? "." : cwd);
    bool found = false;
    const std::string path =
        WideToUtf8(RoutineManager::DefinitionPathWide(name, "", absCwd, nullptr, &found));
    if (!found) {
        return ErrorJson(RoutineManager::HasProposal(name, absCwd)
                             ? "routine '" + name + "' is not approved yet; approve it before scheduling"
                             : "routine not found: " + name);
    }

    std::lock_guard<std::mutex> lock(mutex_);
    LoadLocked();
    const std::vector<RoutineSchedule> before = schedules_;
    RoutineSchedule* existing = FindLocked(path);
    if (!existing && !req.contains("mode")) {
        return ErrorJson("routine '" + name + "' has no schedule yet; mode is required");
    }
    RoutineSchedule s = existing ? *existing : RoutineSchedule();
    const std::string error = ApplyFields(req, s);
    if (!error.empty()) return ErrorJson(error);
    s.name = name;
    s.cwd = absCwd;
    s.path = path;
    s.nextRunAt = 0;
    if (s.enabled) s.nextRunAt = ComputeNextRoutineStart(s, static_cast<int64_t>(std::time(nullptr)));
    json out{{"ok", true}, {"schedule", s.ToJson()}};
    out["schedule"]["nextRun"] = FormatLocal(s.nextRunAt);
    if (existing) *existing = std::move(s);
    else schedules_.push_back(std::move(s));
    if (!SaveLocked()) {
        schedules_ = before;
        return ErrorJson("could not write routine-schedules.json");
    }
    WriteAuditLog("ROUTINE_SCHEDULE", "set " + out["schedule"].dump());
    return out;
}

json RoutineScheduler::Remove(const std::string& name, const std::string& cwd) {
    if (!RoutineManager::ValidName(name)) return ErrorJson("invalid routine name");
    const std::string absCwd = Lower(ResolveAbsolutePathUtf8(cwd.empty() ? "." : cwd));
    // The definition may already be gone, so both places it could have been are accepted.
    const std::string project = Lower(WideToUtf8(RoutineManager::DefinitionPathWide(name, "project", absCwd)));
    const std::string data = Lower(WideToUtf8(RoutineManager::DefinitionPathWide(name, "data", absCwd)));
    std::lock_guard<std::mutex> lock(mutex_);
    LoadLocked();
    const std::vector<RoutineSchedule> before = schedules_;
    for (const std::string& path : {project, data}) {
        const RoutineSchedule* found = FindLocked(path);
        if (!found) continue;
        schedules_.erase(schedules_.begin() + (found - schedules_.data()));
        if (!SaveLocked()) {
            schedules_ = before;
            return ErrorJson("could not write routine-schedules.json");
        }
        WriteAuditLog("ROUTINE_SCHEDULE", "removed " + name);
        return json{{"ok", true}, {"name", name}, {"removed", true}};
    }
    return ErrorJson("routine '" + name + "' has no schedule");
}

json RoutineScheduler::List() {
    std::lock_guard<std::mutex> lock(mutex_);
    LoadLocked();
    json rows = json::array();
    for (const auto& s : schedules_) {
        json row = s.ToJson();
        row["nextRun"] = s.enabled ? FormatLocal(s.nextRunAt) : std::string();
        row["definitionExists"] = PathExistsWide(Utf8ToWide(s.path));
        rows.push_back(std::move(row));
    }
    return json{{"ok", true}, {"schedules", std::move(rows)}};
}

void RoutineScheduler::Tick(int64_t now) {
    std::lock_guard<std::mutex> tickLock(tickMutex_);
    struct Due {
        RoutineSchedule schedule;
        bool start = false;
    };
    std::vector<Due> work;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        LoadLocked();
        bool changed = false;
        for (auto& s : schedules_) {
            Due due;
            if (s.enabled) {
                if (s.nextRunAt <= 0 || s.nextRunAt - now > MaxWaitSeconds(s)) {
                    s.nextRunAt = 0;
                    s.nextRunAt = ComputeNextRoutineStart(s, now);
                    changed = true;
                } else if (now >= s.nextRunAt) {
                    // Several missed starts collapse into one: only the next future start is kept.
                    const bool late = now - s.nextRunAt > kLateGraceSeconds;
                    s.nextRunAt = ComputeNextRoutineStart(s, now);
                    due.start = !late || s.catchUp;
                    if (!due.start) {
                        s.lastResult = "missed";
                        s.lastError.clear();
                        s.lastFiredAt = FormatLocal(now);
                    }
                    changed = true;
                }
            }
            if (due.start || (!s.lastRunId.empty() && !IsFinalRunState(s.lastRunState))) {
                due.schedule = s;
                work.push_back(std::move(due));
            }
        }
        // Saved before anything starts, so a crash cannot start the same occurrence twice.
        if (changed && !SaveLocked()) {
            for (auto& w : work) {
                if (!w.start) continue;
                w.start = false;
                if (RoutineSchedule* s = FindLocked(w.schedule.path)) {
                    s->lastResult = "error";
                    s->lastError = "could not write routine-schedules.json";
                }
            }
        }
    }

    for (const Due& w : work) {
        const RoutineSchedule& s = w.schedule;
        const json lastRun = lastRun_ ? lastRun_(s.name, s.cwd) : json();
        const std::string lastState = lastRun.is_object() ? Str(lastRun, "state") : std::string();
        std::string result, error, runId, taskId, runState;
        if (w.start) {
            const std::string current =
                WideToUtf8(RoutineManager::DefinitionPathWide(s.name, "", s.cwd));
            if (Lower(current) != Lower(s.path)) {
                result = "error";
                error = "another definition now has this name: " + current;
            } else if (lastRun.is_object() && !IsFinalRunState(lastState)) {
                result = "skipped";
                error = "the previous run is still active (" + lastState + ")";
            } else {
                json resp;
                try {
                    resp = run_(s.name, s.cwd, s.taskId);
                } catch (const std::exception& e) {
                    resp = ErrorJson(e.what());
                }
                if (resp.is_object() && resp.value("ok", false)) {
                    result = "started";
                    runId = Str(resp, "runId");
                    taskId = Str(resp, "taskId");
                    runState = "running";
                } else {
                    result = "error";
                    error = resp.is_object() ? Str(resp, "error") : std::string();
                    if (error.empty()) error = "the routine could not be started";
                }
            }
            WriteAuditLog("ROUTINE_SCHEDULE", "due " + s.name + " result=" + result +
                                                  (runId.empty() ? "" : " run=" + runId) +
                                                  (error.empty() ? "" : " error=" + error));
        }
        std::lock_guard<std::mutex> lock(mutex_);
        RoutineSchedule* live = FindLocked(s.path);
        if (!live) continue;  // removed meanwhile
        bool changed = false;
        if (!live->lastRunId.empty() && lastRun.is_object() && Str(lastRun, "runId") == live->lastRunId &&
            live->lastRunState != lastState) {
            live->lastRunState = lastState;
            changed = true;
        }
        if (w.start) {
            live->lastResult = result;
            live->lastError = error;
            live->lastFiredAt = FormatLocal(now);
            if (!runId.empty()) {
                live->lastRunId = runId;
                live->lastRunState = runState;
                live->taskId = taskId;
            }
            changed = true;
        } else if (lastRun.is_null() || Str(lastRun, "runId") != live->lastRunId) {
            // A newer run replaced ours as the last one; its state is in the run history.
            live->lastRunState = "lost";
            changed = true;
        }
        if (changed) SaveLocked();
    }
}

} // namespace pc
