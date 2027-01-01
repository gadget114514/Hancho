#include "triage.h"

#include "common.h"
#include "output_digest.h"
#include "worker_engines.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace pc {
namespace {

using json = nlohmann::json;

std::string String(const json& value, const char* key, const std::string& fallback = "") {
    const auto it = value.find(key);
    return it != value.end() && it->is_string() ? it->get<std::string>() : fallback;
}

bool Bool(const json& value, const char* key, bool fallback = false) {
    const auto it = value.find(key);
    return it != value.end() && it->is_boolean() ? it->get<bool>() : fallback;
}

// TaskQueueList emits snake_case; hand-built test jobs may use camelCase.
std::string JobDirectionId(const json& job) {
    std::string id = String(job, "direction_id");
    return id.empty() ? String(job, "directionId") : id;
}

std::string JobTaskId(const json& job) {
    std::string id = String(job, "task_id");
    return id.empty() ? String(job, "taskId") : id;
}

long long Number(const json& value, const char* key, long long fallback = 0) {
    const auto it = value.find(key);
    if (it == value.end() || !it->is_number()) return fallback;
    try { return it->get<long long>(); } catch (...) { return fallback; }
}

json Object(const json& value, const char* key) {
    const auto it = value.find(key);
    return it != value.end() && it->is_object() ? *it : json::object();
}

json Array(const json& value, const char* key) {
    const auto it = value.find(key);
    return it != value.end() && it->is_array() ? *it : json::array();
}

bool ParseTime(const std::string& value, std::time_t& out);

bool HasValue(const json& value) {
    if (value.is_null()) return false;
    if (value.is_string()) return !value.get<std::string>().empty();
    if (value.is_array() || value.is_object()) return !value.empty();
    return true;
}

void AddItem(json& section, const char* key, const json& value, const std::string& text) {
    if (!HasValue(value)) return;
    section.push_back({{"k", key}, {"v", value}, {"text", text}});
}

std::string Clip(std::string value, size_t maxChars = 300) {
    size_t offset = 0;
    size_t chars = 0;
    while (offset < value.size() && chars < maxChars) {
        const unsigned char c = static_cast<unsigned char>(value[offset]);
        offset += c < 0x80 ? 1 : (c & 0xe0) == 0xc0 ? 2 : (c & 0xf0) == 0xe0 ? 3 : (c & 0xf8) == 0xf0 ? 4 : 1;
        ++chars;
    }
    if (offset < value.size()) value.resize(offset);
    return value;
}

std::string TrimWhitespace(std::string value) {
    const size_t first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return "";
    const size_t last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}

// Log reads are bounded: a refresh never loads a whole log into memory. Evidence line numbers count
// from the start of the file, so the evidence read takes the head; the last-output read takes the tail.
constexpr size_t kEvidenceReadBytes = 2 * 1024 * 1024;
constexpr size_t kTailReadBytes = 128 * 1024;

// Splits text into lines (a trailing '\r' is dropped). With `dropPartialLast`, an unterminated
// last line is left out: the read stopped inside it.
std::vector<std::string> SplitLines(const std::string& text, bool dropPartialLast) {
    std::vector<std::string> lines;
    size_t start = 0;
    while (start < text.size()) {
        size_t end = text.find('\n', start);
        const bool terminated = end != std::string::npos;
        if (!terminated) {
            if (dropPartialLast) break;
            end = text.size();
        }
        std::string line = text.substr(start, end - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(std::move(line));
        if (!terminated) break;
        start = end + 1;
    }
    return lines;
}

// The first kEvidenceReadBytes of a file, as lines.
// A log holds whatever bytes the tool wrote, for example text in the system code page. Lines go into JSON,
// which accepts only UTF-8, so they are converted here (and in TailLines).
std::vector<std::string> ReadLines(const std::string& path) {
    if (path.empty()) return {};
    std::ifstream input(Utf8ToWide(path), std::ios::binary);
    if (!input) return {};
    std::string text(kEvidenceReadBytes, '\0');
    input.read(text.data(), static_cast<std::streamsize>(text.size()));
    const size_t got = static_cast<size_t>(input.gcount());
    text.resize(got);
    return SplitLines(ToValidUtf8(text), got == kEvidenceReadBytes);
}

// The lines of a log for evidence lookups, reused while the file's stamp (mtime, size) is unchanged,
// so a failed job's log is read once per change rather than once per card or per refresh.
const std::vector<std::string>& CachedEvidenceLines(const std::string& path) {
    struct Entry {
        FileStamp stamp;
        std::vector<std::string> lines;
    };
    thread_local std::unordered_map<std::string, Entry> cache;
    const FileStamp stamp = GetFileStampWide(Utf8ToWide(path));
    const auto found = cache.find(path);
    if (found != cache.end() && found->second.stamp == stamp) return found->second.lines;
    // Bounded: at most 8 logs (each up to kEvidenceReadBytes) are kept per thread.
    if (cache.size() >= 8) cache.clear();
    Entry& entry = cache[path];
    entry.stamp = stamp;
    entry.lines = ReadLines(path);
    return entry.lines;
}

// The last maxLines lines of a file, read from its end in one bounded read.
std::vector<std::string> TailLines(const std::string& path, size_t maxLines) {
    if (path.empty()) return {};
    // The bounded read may start in the middle of a line: one extra line is requested and the
    // first line of the result is then dropped when it is more than maxLines.
    std::vector<std::string> lines = SplitLines(
        ToValidUtf8(ReadFileTailLinesWide(Utf8ToWide(path), maxLines + 1, kTailReadBytes)), false);
    if (lines.size() > maxLines) lines.erase(lines.begin(), lines.end() - static_cast<std::ptrdiff_t>(maxLines));
    return lines;
}

json EvidenceAt(const std::string& path, long long lineNumber) {
    if (path.empty() || lineNumber <= 0) return json();
    const std::vector<std::string>& lines = CachedEvidenceLines(path);
    if (static_cast<size_t>(lineNumber) > lines.size()) return json();
    const size_t match = static_cast<size_t>(lineNumber - 1);
    const size_t first = match > 3 ? match - 3 : 0;
    const size_t last = std::min(lines.size(), match + 4);
    json context = json::array();
    for (size_t i = first; i < last; ++i) context.push_back(Clip(lines[i]));
    return {{"file", path}, {"line", lineNumber}, {"startLine", first + 1}, {"lines", context}};
}

// The last output lines of an attempt: the last-lines file the runner keeps is tried first, and the
// full log is read only when that file is missing or empty. Both reads are bounded to the file's end.
json TailOutput(const json& attempt) {
    std::string path = String(attempt, "last_lines_file");
    if (path.empty()) path = String(attempt, "lastLinesFile");
    auto lines = TailLines(path, 8);
    if (lines.empty()) {
        path = String(attempt, "log_file");
        if (path.empty()) path = String(attempt, "logFile");
        lines = TailLines(path, 8);
    }
    if (lines.empty()) return json();
    json output = json::array();
    for (const auto& line : lines) output.push_back(Clip(line));
    return {{"file", path}, {"lines", output}};
}

bool AttemptRange(const json& attempt, std::time_t& start, std::time_t& end) {
    return ParseTime(String(attempt, "start"), start) && ParseTime(String(attempt, "end"), end) && end >= start;
}

// One job's attempt time ranges, parsed once per list rather than once per failed job.
struct JobAttemptSpan {
    std::string id;
    std::vector<std::pair<std::time_t, std::time_t>> ranges;
};

// One span per distinct job id (the first occurrence), in list order.
std::vector<JobAttemptSpan> BuildAttemptSpans(const json& jobs) {
    std::vector<JobAttemptSpan> spans;
    std::unordered_set<std::string> seen;
    for (const auto& other : jobs) {
        const std::string id = String(other, "id");
        if (!other.is_object() || id.empty() || !seen.insert(id).second) continue;
        JobAttemptSpan span{id, {}};
        for (const auto& attempt : Array(other, "attempts")) {
            std::time_t start = 0, end = 0;
            if (AttemptRange(attempt, start, end)) span.ranges.emplace_back(start, end);
        }
        spans.push_back(std::move(span));
    }
    return spans;
}

json ConcurrencyAtFailure(const std::vector<JobAttemptSpan>& spans, const std::string& jobId, const json& attempt) {
    std::time_t failedStart = 0, failedEnd = 0;
    if (!AttemptRange(attempt, failedStart, failedEnd)) return json();
    std::vector<std::string> overlapping;
    for (const auto& span : spans) {
        if (span.id == jobId) continue;
        for (const auto& [start, end] : span.ranges) {
            if (start <= failedEnd && end >= failedStart) {
                overlapping.push_back(span.id);
                break;
            }
        }
    }
    json ids = json::array();
    for (size_t i = 0; i < std::min<size_t>(5, overlapping.size()); ++i) ids.push_back(overlapping[i]);
    return {{"count", overlapping.size()}, {"ids", ids}};
}

long long DurationSeconds(const json& attempt) {
    std::time_t start = 0, end = 0;
    return AttemptRange(attempt, start, end) ? static_cast<long long>(end - start) : -1;
}

std::string InfoText(const json& item) {
    if (item.is_string()) return item.get<std::string>();
    return item.is_object() && item.contains("text") && item["text"].is_string()
        ? item["text"].get<std::string>() : std::string();
}

json InfoValue(const json& item) {
    return item.is_object() && item.contains("v") ? item["v"] : json();
}

std::string Lower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return value;
}

bool ParseTime(const std::string& value, std::time_t& out) {
    std::tm tm{};
    std::istringstream input(value);
    input >> std::get_time(&tm, "%Y-%m-%d %H:%M:%S");
    if (input.fail()) return false;
    tm.tm_isdst = -1;
    out = std::mktime(&tm);
    return out != static_cast<std::time_t>(-1);
}

std::string FailureClass(const json& failure) {
    return Lower(String(failure, "class"));
}

json LastAttempt(const json& job) {
    const json attempts = Array(job, "attempts");
    return attempts.empty() ? json::object() : attempts.back();
}

json FailureFor(const json& job) {
    json failure = Object(job, "failure");
    if (!failure.empty()) return failure;
    return Object(LastAttempt(job), "failure");
}

std::string AttemptReason(const json& attempt) {
    return Lower(String(attempt, "reason"));
}

bool TimedOut(const json& attempt) {
    const std::string reason = AttemptReason(attempt);
    const std::string fclass = FailureClass(Object(attempt, "failure"));
    return reason == "timed_out" || reason == "idle_timed_out" || reason == "startup_timed_out" ||
           fclass == "timeout" || fclass == "startup_hang" || fclass == "idle_stall";
}

std::string Confidence(const json& failure) {
    std::string value = Lower(String(failure, "confidence", "low"));
    return value == "high" || value == "medium" || value == "low" ? value : "low";
}

json Candidate(const char* id, const char* label, const char* effect, bool safe,
               json params = json::object()) {
    return {{"id", id}, {"label", label}, {"effect", effect}, {"safe", safe},
            {"params", std::move(params)}};
}

void AddCandidate(json& candidates, const char* id, const char* label,
                  const char* effect, bool safe, json params = json::object()) {
    candidates.push_back(Candidate(id, label, effect, safe, std::move(params)));
}

bool IsFinishedJobState(const std::string& state) {
    return state == "succeeded" || state == "failed" || state == "cancelled" ||
           state == "closed" || state == "takenOver";
}

std::string LogExcerpt(const json& job) {
    json output = TailOutput(LastAttempt(job));
    if (output.is_null()) output = TailOutput(Object(FailureFor(job), "lastAttempt"));
    if (output.is_null()) return "";
    std::string text;
    for (const auto& line : Array(output, "lines")) {
        const std::string value = InfoText(line);
        if (value.empty()) continue;
        if (!text.empty()) text += "\n";
        text += value;
    }
    return Clip(text, 1200);
}

std::string PreviousFailureClass(const json& job) {
    const json attempts = Array(job, "attempts");
    if (attempts.size() < 2) return "";
    return FailureClass(Object(attempts[attempts.size() - 2], "failure"));
}

// Lookups over one job list, built once per triage build. Each per-job check used to scan the whole
// list (O(F*N)); with these maps a check is a hash lookup.
struct JobLookup {
    std::unordered_map<std::string, const json*> byId;      // first job with each id
    std::unordered_set<std::string> superseded;             // ids that some job names in "supersedes"
    // job id -> ids of the jobs that wait on it (blocked_by, or depends_on while pending/blocked).
    std::unordered_map<std::string, std::vector<std::string>> waitingOn;
    std::unordered_map<std::string, int> failedBySignature;  // name + '\x1f' + failure class -> failed jobs
    std::vector<JobAttemptSpan> spans;
};

JobLookup BuildJobLookup(const json& jobs) {
    JobLookup lookup;
    if (!jobs.is_array()) return lookup;
    for (const auto& job : jobs) {
        if (!job.is_object()) continue;
        const std::string id = String(job, "id");
        if (!id.empty()) lookup.byId.emplace(id, &job);
        const std::string supersedes = String(job, "supersedes");
        if (!supersedes.empty()) lookup.superseded.insert(supersedes);
        if (String(job, "state") == "failed") {
            ++lookup.failedBySignature[String(job, "name", id) + '\x1f' + FailureClass(FailureFor(job))];
        }
        if (id.empty()) continue;
        std::unordered_set<std::string> targets;
        const std::string blockedBy = String(job, "blocked_by");
        if (!blockedBy.empty()) targets.insert(blockedBy);
        const std::string state = String(job, "state");
        if (state == "pending" || state == "blocked") {
            for (const auto& dep : Array(job, "depends_on")) {
                const std::string depId = dep.is_string() ? dep.get<std::string>() : String(dep, "id");
                if (!depId.empty()) targets.insert(depId);
            }
        }
        for (const auto& target : targets) {
            if (target != id) lookup.waitingOn[target].push_back(id);
        }
    }
    lookup.spans = BuildAttemptSpans(jobs);
    return lookup;
}

// The job with this id, or nullptr. An empty id falls back to a scan (jobs without an id match it).
const json* FindJob(const JobLookup& lookup, const json& jobs, const std::string& id) {
    if (!id.empty()) {
        const auto it = lookup.byId.find(id);
        return it == lookup.byId.end() ? nullptr : it->second;
    }
    for (const auto& other : jobs) {
        if (String(other, "id") == id) return &other;
    }
    return nullptr;
}

json BuildJobFailureCard(const json& job, const TriageInputs& in, const JobLookup& lookup) {
    const json attempts = Array(job, "attempts");
    const json last = LastAttempt(job);
    const json failure = FailureFor(job);
    const std::string jobId = String(job, "id");
    const std::string failureClass = FailureClass(failure);
    const std::string attemptReason = AttemptReason(last);
    const std::string attemptCount = attempts.empty()
        ? std::to_string(Number(job, "attempt_count", 0))
        : std::to_string(Number(last, "n", static_cast<long long>(attempts.size())));
    const std::string key = "job:" + jobId + "#" + attemptCount;
    const long long timeoutSec = Number(job, "timeout_sec", 0);
    const long long estimateSec = Number(job, "estimate_sec", 0);
    const json idle = Object(job, "idle");
    const json resources = Object(job, "resources");
    const json conditions = Object(job, "success");
    const json activity = Object(failure, "lastActivity");

    json info = {{"intent", json::array()}, {"cause", json::array()}, {"background", json::array()},
                 {"environment", json::array()}, {"conditions", json::array()},
                 {"reason", json::array()}};
    // What the job was trying to do, before the cause: the one-line summary and the captured
    // instructions. The instructions text saves the reader from following a long task-file path.
    const std::string name = String(job, "name", jobId);
    const std::string jobSummary = String(job, "summary");
    AddItem(info["intent"], "summary", jobSummary, jobSummary);
    const json instructions = Object(job, "instructions");
    const std::string instructionsText = String(instructions, "text");
    if (!instructionsText.empty())
        AddItem(info["intent"], "instructions", Clip(instructionsText, 8000),
                "instructions: " + Clip(instructionsText, 500));
    const std::string instructionsSource = String(instructions, "source");
    if (!instructionsSource.empty())
        AddItem(info["intent"], "instructionsSource", instructionsSource,
                "instructions source: " + instructionsSource);
    const std::string failureText = failureClass.empty() ? "unknown" : failureClass;
    AddItem(info["cause"], "failureClass", {{"class", failureText}, {"confidence", Confidence(failure)}},
            "failure class: " + failureText + " (" + Confidence(failure) + " confidence)");
    const std::string summary = String(failure, "summary");
    if (!summary.empty()) AddItem(info["cause"], "summary", {{"class", failureText}, {"summary", summary}}, summary);
    const int actualExit = static_cast<int>(Number(last, "exit_code", -1));
    const int expectedExit = static_cast<int>(Number(conditions, "exit_code", 0));
    if (last.contains("exit_code") && last["exit_code"].is_number() && actualExit != expectedExit)
        AddItem(info["cause"], "exitCode", {{"actual", actualExit}, {"expected", expectedExit}},
                "exit code " + std::to_string(actualExit) + " (expected " + std::to_string(expectedExit) + ")");
    const std::string checkDetail = String(last, "check_detail", String(failure, "check_detail"));
    AddItem(info["cause"], "checkDetail", checkDetail, "success check failed: " + checkDetail);
    const std::string pattern = TriageTimeoutPattern(job);
    if (!pattern.empty()) {
        const std::string patternText = pattern == "progressing" ? "timeout pattern: progressing near timeout" :
            pattern == "stalled" ? "timeout pattern: stalled" :
            pattern == "repeated" ? "timeout pattern: repeated timeout" : "timeout pattern: unknown";
        AddItem(info["cause"], "timeoutPattern", pattern, patternText);
    }
    const json evidence = Array(failure, "evidence");
    int evidenceCount = 0;
    for (const auto& item : evidence) {
        if (evidenceCount >= 3) break;
        const std::string log = String(item, "log");
        const long long atLine = Number(item, "line", 0);
        if (!log.empty() && atLine > 0) {
            json context = EvidenceAt(log, atLine);
            if (!context.is_null()) {
                AddItem(info["cause"], "evidence", context,
                        "evidence " + log + ":" + std::to_string(atLine) + " — " +
                        context["lines"].dump());
                ++evidenceCount;
            }
        } else if (item.contains("seq") && item["seq"].is_number()) {
            AddItem(info["cause"], "eventSequence", Number(item, "seq", 0),
                    "event sequence: " + std::to_string(Number(item, "seq", 0)));
        }
    }
    json lastOutput = TailOutput(last);
    if (!lastOutput.is_null())
        AddItem(info["cause"], "lastOutput", lastOutput, "last output lines: " + lastOutput["lines"].dump());
    if (failure.contains("llmGuess") && HasValue(failure["llmGuess"]))
        AddItem(info["cause"], "llmGuess", failure["llmGuess"],
                "task queue LLM guess (reference only): " + failure["llmGuess"].dump());
    if (!activity.empty()) {
        json value = activity;
        std::string text = "last activity: " + String(activity, "activity");
        if (!String(activity, "target").empty()) text += " (" + String(activity, "target") + ")";
        const long long since = Number(activity, "sinceSec", -1);
        if (since >= 0) text += ", " + std::to_string(since) + "s ago";
        AddItem(info["cause"], "lastActivity", value, text);
    }

    AddItem(info["background"], "jobName", name, "name: " + name);
    AddItem(info["background"], "jobSummary", jobSummary, jobSummary);
    AddItem(info["background"], "command", String(job, "command"), "command: " + String(job, "command"));
    AddItem(info["background"], "queue", String(job, "taskqueue"), "queue: " + String(job, "taskqueue"));
    const json bt = Object(job, "bt");
    if (!String(bt, "id").empty()) {
        json btValue = {{"id", String(bt, "id")}};
        if (!String(bt, "node").empty()) btValue["node"] = String(bt, "node");
        AddItem(info["background"], "behaviorTree", btValue,
                "BT " + String(bt, "id") + (String(bt, "node").empty() ? "" : " / node " + String(bt, "node")));
    }
    json attemptInfo = json::object();
    const long long currentAttempt = Number(last, "n", Number(job, "attempt_count", 0));
    if (currentAttempt > 0) attemptInfo["n"] = currentAttempt;
    if (Number(job, "max_attempts") > 0) attemptInfo["maxAttempts"] = Number(job, "max_attempts");
    AddItem(info["background"], "attempt", attemptInfo,
            "attempt " + attemptCount + "/" + std::to_string(Number(job, "max_attempts", 0)));
    json origin = Object(job, "origin");
    const std::string originLabel = String(origin, "label");
    if (!originLabel.empty()) {
        AddItem(info["background"], "origin", {{"label", originLabel}}, "origin: " + originLabel);
    } else {
        const std::string client = String(origin, "client");
        const std::string folder = String(origin, "folder", String(origin, "cwd"));
        if (!client.empty() || !folder.empty()) {
            json originValue = json::object();
            if (!client.empty()) originValue["client"] = client;
            if (!folder.empty()) originValue["folder"] = folder;
            AddItem(info["background"], "origin", originValue,
                    "origin: " + (client.empty() ? "" : client) +
                    (folder.empty() ? "" : (client.empty() ? "" : " + ") + folder));
        }
    }
    json attemptHistory = json::array();
    for (const auto& attempt : attempts) {
        json value = json::object();
        const long long n = Number(attempt, "n");
        if (n > 0) value["n"] = n;
        const std::string attemptStart = String(attempt, "start");
        if (!attemptStart.empty()) value["start"] = attemptStart;
        const long long duration = DurationSeconds(attempt);
        if (duration >= 0) value["durationSec"] = duration;
        const std::string reason = String(attempt, "reason");
        if (!reason.empty()) value["reason"] = reason;
        const std::string attemptClass = FailureClass(Object(attempt, "failure"));
        if (!attemptClass.empty()) value["class"] = attemptClass;
        attemptHistory.push_back(std::move(value));
    }
    AddItem(info["background"], "attemptHistory", attemptHistory,
            "attempt history: " + attemptHistory.dump());
    json dependents = json::array();
    if (const auto waiting = lookup.waitingOn.find(jobId); waiting != lookup.waitingOn.end()) {
        for (const auto& oid : waiting->second) dependents.push_back(oid);
    }
    const long long blockingCount = static_cast<long long>(dependents.size());
    if (!dependents.empty())
        AddItem(info["background"], "blockedDependents", {{"count", dependents.size()}, {"ids", dependents}},
                "dependent blocked: " + dependents.dump());
    const std::string host = String(job, "host");
    if (!host.empty()) AddItem(info["environment"], "host", host, "host: " + host);
    else AddItem(info["environment"], "host", "local", "host: local");
    AddItem(info["environment"], "cwd", String(job, "cwd"), "cwd: " + String(job, "cwd"));
    for (const char* access : {"write", "read"}) {
        json lockNames = Array(resources, access);
        if (!lockNames.empty())
            AddItem(info["environment"], access, lockNames,
                    std::string("resources ") + access + ": " + lockNames.dump());
    }
    const std::string resourceWait = String(job, "resource_wait");
    if (!resourceWait.empty() && resourceWait != "null") {
        std::string holderId = resourceWait.substr(0, resourceWait.find(':'));
        const size_t space = holderId.find(" (queued ahead)");
        if (space != std::string::npos) holderId.resize(space);
        const json* holderJob = FindJob(lookup, in.jobs, holderId);
        const json emptyJob = json::object();
        const json& holder = holderJob ? *holderJob : emptyJob;
        std::string lockMode = "unknown";
        const size_t colon = resourceWait.find(':');
        const std::string resourceName = TrimWhitespace(colon == std::string::npos ? resourceWait : resourceWait.substr(colon + 1));
        for (const char* access : {"write", "read"}) {
            for (const auto& lock : Array(resources, access))
                if ((lock.is_string() && lock.get<std::string>() == resourceName) ||
                    (lock.is_object() && String(lock, "name") == resourceName)) lockMode = access;
        }
        json value = {{"resource", resourceWait}, {"holderId", holderId}, {"lockMode", lockMode}};
        const std::string holderState = String(holder, "state");
        if (!holderState.empty()) value["holderState"] = holderState;
        // Only the fixed start time is stored; the running seconds are computed when the card is read.
        const json holderAttempts = Array(holder, "attempts");
        if (!holderAttempts.empty()) {
            std::time_t holderStart = 0;
            if (ParseTime(String(holderAttempts.back(), "start"), holderStart))
                value["holderStartedAt"] = String(holderAttempts.back(), "start");
        }
        AddItem(info["environment"], "resourceHolder", value,
                "resource wait: " + resourceWait + " (" + holderId + ", " + lockMode + " lock" +
                (holderState.empty() ? "" : ", " + holderState) + ")");
        std::time_t queued = 0;
        if (ParseTime(String(job, "created_at"), queued))
            AddItem(info["conditions"], "waitingSince", {{"at", String(job, "created_at")}},
                    "waiting since: " + String(job, "created_at"));
    }

    if (timeoutSec > 0) AddItem(info["conditions"], "timeoutSec", timeoutSec, "timeoutSec: " + std::to_string(timeoutSec));
    const std::string startText = String(last, "start");
    const std::string endText = String(last, "end");
    long long elapsed = -1;
    elapsed = DurationSeconds(last);
    if (elapsed >= 0) AddItem(info["conditions"], "attemptDurationSec", elapsed,
                              "last attempt elapsedSec: " + std::to_string(elapsed));
    if (estimateSec > 0) AddItem(info["conditions"], "estimateSec", estimateSec,
                                 "estimateSec: " + std::to_string(estimateSec));
    if (estimateSec > 0 && elapsed >= 0) {
        std::ostringstream ratio;
        ratio << std::fixed << std::setprecision(2) << static_cast<double>(elapsed) / estimateSec;
        AddItem(info["conditions"], "elapsedEstimateRatio", static_cast<double>(elapsed) / estimateSec,
                "elapsed/estimate ratio: " + ratio.str());
    }
    if (Number(idle, "output_sec") > 0 || Number(idle, "cpu_sec") > 0)
        AddItem(info["conditions"], "idle", idle, "idle monitoring: " + idle.dump());
    if (expectedExit != 0) AddItem(info["conditions"], "successExitCode", expectedExit,
                                    "success exit code: " + std::to_string(expectedExit));
    const json filesNewer = Array(conditions, "files_newer");
    AddItem(info["conditions"], "successFilesNewer", filesNewer, "success filesNewer: " + filesNewer.dump());
    AddItem(info["conditions"], "successOutputRegex", String(conditions, "output_regex"),
            "success outputRegex: " + String(conditions, "output_regex"));
    AddItem(info["conditions"], "successTestReport", String(conditions, "test_report"),
            "success testReport: " + String(conditions, "test_report"));
    AddItem(info["conditions"], "successContentFile", String(conditions, "content_file"),
            "success content file: " + String(conditions, "content_file"));
    const long long minBytes = Number(conditions, "min_bytes");
    if (minBytes > 0) AddItem(info["conditions"], "successMinBytes", minBytes,
                              "success min bytes: " + std::to_string(minBytes));
    AddItem(info["conditions"], "successContentRegex", String(conditions, "content_regex"),
            "success content regex: " + String(conditions, "content_regex"));
    if (Bool(conditions, "engine_result"))
        AddItem(info["conditions"], "successEngineResult", true,
                "success requires a successful engine result");
    const long long maxAttempts = Number(job, "max_attempts");
    if (maxAttempts > 0) AddItem(info["conditions"], "maxAttempts", maxAttempts,
                                 "max attempts: " + std::to_string(maxAttempts));
    const long long retryDelay = Number(job, "retry_delay_sec");
    if (retryDelay > 0) AddItem(info["conditions"], "retryDelaySec", retryDelay,
                                 "retry delay: " + std::to_string(retryDelay) + "s");
    const json concurrency = ConcurrencyAtFailure(lookup.spans, jobId, last);
    if (concurrency.is_object()) {
        AddItem(info["environment"], "concurrencyAtFailure", concurrency,
                "concurrent jobs at failure: " + std::to_string(concurrency.value("count", 0)) +
                " (" + concurrency.value("ids", json::array()).dump() + ")");
    }

    AddItem(info["reason"], "attemptReason", attemptReason, "attempt reason: " + attemptReason);
    const json detail = Object(failure, "detail");
    AddItem(info["reason"], "failureRule", String(detail, "rule"), "failure rule: " + String(detail, "rule"));

    json candidates = json::array();
    AddCandidate(candidates, "retry", "Retry", "Run this job again.", true);
    AddCandidate(candidates, "retry_with_change", "Retry with changes",
                 "Retry the job with a different model or engine.", false);
    AddCandidate(candidates, "retry_raise_timeout", "Retry with a longer timeout",
                 "Double the timeout, then retry (bounded by original and queue limits).", true,
                 {{"multiplier", 2}, {"originalTimeoutSec", timeoutSec}});
    AddCandidate(candidates, "fix_spec", "Ask the supervisor to fix the specification",
                 "Launch the supervisor with this job's failure information.", false);
    AddCandidate(candidates, "cancel", "Cancel", "Cancel this job.", false);
    AddCandidate(candidates, "ignore", "Ignore", "Record that this failure needs no action.", false);

    std::string candidateId;
    std::string recConfidence = "low";
    std::string rationale;
    std::string rationaleKey = "noRecommendation";
    json rationaleParams = json::object();
    bool needsHuman = false;

    auto applyNextStepsRecommendation = [&](const std::string& defaultCandidate) {
        const json nextSteps = Array(failure, "nextSteps");
        if (!nextSteps.empty() && nextSteps[0].is_object()) {
            const std::string act = String(nextSteps[0], "action");
            const bool hasChange = nextSteps[0].contains("change") && nextSteps[0]["change"].is_object() && !nextSteps[0]["change"].empty();
            if (act == "retry" && hasChange) {
                candidateId = "retry_with_change";
                recConfidence = "high";
                needsHuman = true;
            } else if (act == "retry") {
                candidateId = "retry";
                recConfidence = "high";
            } else if (act == "fix_spec") {
                candidateId = "fix_spec";
                recConfidence = "high";
            } else {
                candidateId = "";
                recConfidence = "low";
            }
        } else {
            candidateId = defaultCandidate;
            recConfidence = (defaultCandidate == "retry_with_change" || defaultCandidate == "retry" || defaultCandidate == "fix_spec")
                ? "high" : (defaultCandidate.empty() ? "low" : "medium");
            if (candidateId == "retry_with_change") needsHuman = true;
        }
        if (candidateId.empty()) {
            rationale = "Open the log and inspect the failure before choosing retry or fix.";
            rationaleParams = json::object();
            return;
        }

        const json likelyCauses = Array(failure, "likelyCauses");
        std::string causeIds;
        for (const auto& cause : likelyCauses) {
            if (cause.is_object() && cause.contains("id") && cause["id"].is_string()) {
                if (!causeIds.empty()) causeIds += ", ";
                causeIds += cause["id"].get<std::string>();
            }
        }
        if (!causeIds.empty()) {
            rationale = "Likely causes: " + causeIds + ". Recommendation: " + candidateId + ".";
            rationaleParams = {{"causes", causeIds}};
        } else {
            if (failureClass == "startup_hang") {
                rationale = "The worker hung at startup; retry with change.";
            } else if (failureClass == "idle_stall") {
                rationale = "The worker stalled without activity; check causes or retry.";
            } else {
                rationale = "The job stopped making progress before the timeout; check causes or retry.";
            }
        }
    };

    if (failureClass == "startup_hang") {
        applyNextStepsRecommendation("retry_with_change");
        rationaleKey = "startupHang";
    } else if (failureClass != "permission_denied" &&
               (failureClass == "timeout" || attemptReason == "timed_out")) {
        if (pattern == "progressing") {
            candidateId = "retry_raise_timeout"; recConfidence = "high";
            rationale = "The job was still making progress near its timeout; retry with more time.";
            rationaleKey = "timeoutProgressing"; rationaleParams = {{"timeoutSec", timeoutSec}};
        } else if (pattern == "stalled") {
            applyNextStepsRecommendation("");
            rationaleKey = "timeoutStalled";
        } else if (pattern == "repeated") {
            rationale = "Consecutive attempts timed out; gather more information before retrying.";
            rationaleKey = "timeoutRepeated";
        } else {
            candidateId = "retry_raise_timeout";
            rationale = "Timeout progress is unknown; a longer timeout is a cautious possibility.";
            rationaleKey = "timeoutUnknown";
        }
    } else if (failureClass == "idle_stall") {
        applyNextStepsRecommendation("");
        rationaleKey = "idleStall";
    } else if (failureClass == "permission_denied") {
        // 091-7: same three recommendations as the diagnostic (fix_spec / permit request /
        // escalate). The first nextStep is fix_spec, so map it there without re-applying the
        // generic retry-oriented next-step logic.
        candidateId = "fix_spec";
        recConfidence = "high";
        needsHuman = true;
        rationale = "The worker was denied access. Rewrite the instructions to stay inside the project, "
                    "apply for a permit with `hancho-cli permit request`, or ask the user to approve it.";
        rationaleKey = "permissionDenied";
        const json steps = Array(failure, "nextSteps");
        for (const auto& step : steps) {
            if (step.is_object() && String(step, "action") == "permit_request") {
                rationale += " Proposed permit: " + step.dump() + ".";
                break;
            }
        }
    } else if (String(failure, "suggestedAction") == "retry_with_change") {
        applyNextStepsRecommendation("retry_with_change");
        rationaleKey = "retryWithChange";
    } else if (String(failure, "suggestedAction") == "retry_after") {
        candidateId = "retry"; recConfidence = "high";
        rationale = "The failure is rate-limited; retry after " + String(failure, "retryAt", "the indicated delay") + ".";
        rationaleKey = "retryAfter"; rationaleParams = {{"retryAt", String(failure, "retryAt", "the indicated delay")}};
    } else if (String(failure, "suggestedAction") == "raise_timeout") {
        candidateId = "retry_raise_timeout"; recConfidence = "high";
        rationale = "The failure classifier recommends raising the timeout.";
        rationaleKey = "raiseTimeout";
    } else if (String(failure, "suggestedAction") == "fix_spec") {
        candidateId = "fix_spec"; recConfidence = "high";
        rationale = "The failure classifier recommends correcting the job specification.";
        rationaleKey = "fixSpecification";
    } else if (String(failure, "suggestedAction") == "retry") {
        candidateId = "retry";
        // Only a transient failure (Hancho restarted under the attempt, a crash) is likely to pass on an
        // unchanged rerun. An ordinary non-zero exit or failed success check usually needs a fix first,
        // so it stays medium and is never retried automatically.
        const bool transient = failureClass == "killed" || failureClass == "crash";
        recConfidence = transient && Confidence(failure) == "high" ? "high" : "medium";
        rationale = transient
            ? "The failure looks transient; an unchanged retry is likely to pass."
            : "The failure classifier suggests a retry, but an unchanged rerun may fail the same way; check the cause first.";
        rationaleKey = transient ? "transientRetry" : "retryCheckCause";
        rationaleParams = {{"class", failureClass}};
    } else {
        rationale = "The failure does not have a safe, deterministic recommendation.";
    }
    if (failureClass == "unknown" || Confidence(failure) == "low" ||
        String(failure, "suggestedAction") == "human" ||
        String(failure, "suggestedAction") == "escalate") {
        candidateId.clear();
        recConfidence = "low";
    }
    if (String(failure, "suggestedAction") == "human" || failureClass == "auth_error" ||
        failureClass == "cancelled" || candidateId == "retry_with_change") needsHuman = true;
    if (candidateId.empty() && rationale.empty()) rationale = "No recommendation is available.";
    AddItem(info["reason"], "recommendationRationale", {{"key", rationaleKey}, {"params", rationaleParams}},
            "recommendation: " + rationale);

    bool promoteHint = false;
    if (!failureClass.empty()) {
        int sameSigFailures = 0;
        if (const auto found = lookup.failedBySignature.find(name + '\x1f' + failureClass);
            found != lookup.failedBySignature.end()) {
            sameSigFailures = found->second;
        }
        if (sameSigFailures >= 2) {
            promoteHint = true;
            AddItem(info["reason"], "promoteToInstructionsHint",
                    {{"failureClass", failureClass}, {"occurrences", sameSigFailures}},
                    "Repeated failure (" + std::to_string(sameSigFailures) +
                        "x " + failureClass + "): consider promoting a rule to instructionsFile.");
        }
    }
    const bool highImpactBlocker = (blockingCount >= 2);
    if (highImpactBlocker) {
        AddItem(info["reason"], "highImpactBlocker", blockingCount,
                "High-impact blocker: " + std::to_string(blockingCount) + " downstream jobs waiting.");
        if (!String(job, "cwd").empty()) {
            AddCandidate(candidates, "recover_workspace", "Recover from existing workspace",
                         ("Resume or fix inside existing cwd/worktree (" + String(job, "cwd") + ") rather than restarting from scratch.").c_str(),
                         false);
        }
    }

    const json btInfo = Object(job, "bt");
    json target = {{"jobId", jobId}, {"queue", String(job, "taskqueue")}, {"name", name},
                   {"originalTimeoutSec", timeoutSec}};
    if (blockingCount > 0) target["blockingCount"] = blockingCount;
    if (!String(btInfo, "id").empty()) target["btId"] = String(btInfo, "id");
    json card = {{"id", TriageCardIdFromKey(key)}, {"key", key}, {"kind", "job_failure"},
                 {"target", std::move(target)}, {"createdAt", in.now}, {"updatedAt", in.now},
                  {"state", "pending"}, {"info", std::move(info)}, {"candidates", std::move(candidates)},
                  {"recommendation", {{"source", "hancho"}, {"candidateId", candidateId},
                                      {"confidence", recConfidence}, {"rationale", rationale},
                                      {"rationaleKey", rationaleKey}, {"rationaleParams", rationaleParams}}},
                 {"advice", nullptr}, {"adviceState", "none"}, {"decision", nullptr},
                 {"flags", {{"needsHuman", needsHuman}, {"timeoutPattern", pattern},
                            {"highImpactBlocker", highImpactBlocker},
                            {"promoteToInstructionsHint", promoteHint}}}};
    return card;
}

bool IsJobInsideEscalation(const json& job, const json& failures) {
    const json bt = Object(job, "bt");
    const std::string btId = String(bt, "id");
    const std::string nodeId = String(bt, "node");
    for (const auto& failure : failures) {
        if (String(failure, "btId") != btId || btId.empty()) continue;
        const std::string failedNode = String(failure, "nodeId");
        if (failedNode == nodeId) return true;
        const json detail = Object(failure, "detail");
        for (const char* field : {"jobIds", "jobs"}) {
            const json ids = Array(detail, field);
            for (const auto& id : ids) {
                if ((id.is_string() && id.get<std::string>() == String(job, "id")) ||
                    (id.is_object() && String(id, "id") == String(job, "id"))) return true;
            }
        }
    }
    return false;
}

json BuildSimpleCard(const std::string& key, const std::string& kind,
                     const json& target, const json& info, const json& candidates,
                     const std::string& candidate, const std::string& confidence,
                     const std::string& rationale, const std::string& now) {
    const std::string rationaleKey = kind == "bt_escalation_failure" ? "btEscalationFailure" :
        kind == "process_failure" ? "processFailure" :
        kind == "timing_divergence" ? "timingDivergence" :
        kind == "resource_wait" ? "resourceWait" : "recommendation";
    return {{"id", TriageCardIdFromKey(key)}, {"key", key}, {"kind", kind},
            {"target", target}, {"createdAt", now}, {"updatedAt", now},
            {"state", "pending"}, {"info", info}, {"candidates", candidates},
            {"recommendation", {{"source", "hancho"}, {"candidateId", candidate},
                                {"confidence", confidence}, {"rationale", rationale},
                                {"rationaleKey", rationaleKey}, {"rationaleParams", json::object()}}},
            {"advice", nullptr}, {"adviceState", "none"}, {"decision", nullptr},
            {"flags", {{"needsHuman", false}, {"timeoutPattern", ""}}}};
}

// 102-10: one card per failed direction. Jobs that carry a directionId are represented by this
// card instead of a job_failure card; legacy jobs without one keep their implicit job card.
struct DirectionFailure {
    std::string id;
    std::string kind;
    std::string btId;
    std::string taskId;
    std::string title;
    bool disabled = false;
    std::vector<const json*> jobs;
    std::vector<const json*> failedJobs;
};

std::vector<DirectionFailure> CollectDirections(const TriageInputs& in) {
    const json records = in.directions.is_array() ? in.directions : json::array();
    std::unordered_map<std::string, size_t> byId;
    std::vector<DirectionFailure> dirs;
    for (const auto& record : records) {
        if (!record.is_object()) continue;
        const std::string id = String(record, "id");
        if (id.empty()) continue;
        DirectionFailure d;
        d.id = id;
        d.kind = String(record, "kind", "jobs");
        d.btId = String(record, "btId");
        d.taskId = String(record, "taskId");
        d.title = String(record, "title");
        d.disabled = !Bool(record, "triage", true) ||
                     (record.contains("closed") && record["closed"].is_object()) ||
                     !String(record, "supersededBy").empty();
        byId[id] = dirs.size();
        dirs.push_back(std::move(d));
    }
    if (!in.jobs.is_array()) return dirs;
    for (const auto& job : in.jobs) {
        if (!job.is_object() || Bool(job, "virtual")) continue;
        // The triage run's own jobs (_triage queue, triage-llm) never create direction cards: a failed
        // advice run would otherwise start another advice run, which can fail the same way.
        if (String(job, "taskqueue") == "_triage" || Lower(String(job, "name")).rfind("triage-llm", 0) == 0) continue;
        const std::string id = JobDirectionId(job);
        if (id.empty()) continue;
        auto it = byId.find(id);
        if (it == byId.end()) {
            DirectionFailure d;
            d.id = id;
            d.btId = String(Object(job, "bt"), "id");
            d.kind = d.btId.empty() ? "jobs" : "bt";
            d.taskId = JobTaskId(job);
            d.title = String(job, "summary", String(job, "name", id));
            byId[id] = dirs.size();
            dirs.push_back(std::move(d));
            it = byId.find(id);
        }
        DirectionFailure& d = dirs[it->second];
        if (!Bool(job, "triage", true)) d.disabled = true;
        if (d.btId.empty()) d.btId = String(Object(job, "bt"), "id");
        if (d.taskId.empty()) d.taskId = JobTaskId(job);
        if (d.title.empty()) d.title = String(job, "summary", String(job, "name", d.id));
        d.jobs.push_back(&job);
    }
    return dirs;
}

// direction 内の最新失敗世代を一意に表すスタンプ。
// リトライ後に再び失敗すると試行番号または終了時刻が変わるため、再オープン判定に使える。
std::string BuildDirectionFailureStamp(const DirectionFailure& dir) {
    std::vector<std::string> parts;
    parts.reserve(dir.failedJobs.size());
    for (const json* job : dir.failedJobs) {
        if (!job || !job->is_object()) continue;
        const std::string id = String(*job, "id");
        const json attempts = Array(*job, "attempts");
        const json last = LastAttempt(*job);
        const long long attemptN = attempts.empty()
            ? Number(*job, "attempt_count", 0)
            : Number(last, "n", static_cast<long long>(attempts.size()));
        const std::string endAt = String(last, "end", String(*job, "updated_at"));
        parts.push_back(id + "#" + std::to_string(attemptN) + "@" + endAt);
    }
    std::sort(parts.begin(), parts.end());
    std::string out;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) out += '|';
        out += parts[i];
    }
    return out;
}

json BuildDirectionFailureCard(const DirectionFailure& dir, const TriageInputs& in,
                               const json* repeatedBadge, const json* priorCard) {
    const std::string key = "dir:" + dir.id;
    const std::string failureStamp = BuildDirectionFailureStamp(dir);
    // The stored card for this failure generation already has each failed job's log excerpt. The stamp
    // changes with every new attempt of a failed job, so reusing the excerpts never shows an old log.
    std::unordered_map<std::string, std::string> priorExcerpts;
    if (priorCard && priorCard->is_object() &&
        String(Object(*priorCard, "target"), "failureStamp") == failureStamp) {
        for (const auto& item : Array(Object(*priorCard, "info"), "cause")) {
            if (String(item, "k") != "failedJob") continue;
            const json value = InfoValue(item);
            priorExcerpts[String(value, "id")] = String(value, "logExcerpt");
        }
    }
    json info = {{"intent", json::array()}, {"cause", json::array()}, {"background", json::array()},
                 {"environment", json::array()}, {"conditions", json::array()},
                 {"reason", json::array()}};
    AddItem(info["intent"], "summary", dir.title, dir.title);
    AddItem(info["intent"], "direction", {{"id", dir.id}, {"kind", dir.kind}},
            "direction " + dir.id + " (" + dir.kind + ")");
    AddItem(info["cause"], "failedCount", static_cast<long long>(dir.failedJobs.size()),
            "failed jobs in direction: " + std::to_string(dir.failedJobs.size()));
    json failedJobs = json::array();
    std::string queue;
    for (const json* job : dir.failedJobs) {
        const std::string jobId = String(*job, "id");
        const json failure = FailureFor(*job);
        const json last = LastAttempt(*job);
        const auto prior = priorExcerpts.find(jobId);
        json item = {{"id", jobId},
                     {"summary", String(*job, "summary")},
                     {"failureClass", FailureClass(failure)},
                     {"exitCode", last.contains("exit_code") && last["exit_code"].is_number()
                         ? last["exit_code"] : json(-1)},
                     {"logExcerpt", prior != priorExcerpts.end() ? prior->second : LogExcerpt(*job)}};
        if (queue.empty()) queue = String(*job, "taskqueue");
        AddItem(info["cause"], "failedJob", item,
                "failed job " + jobId + " (" + String(item, "failureClass") + "): " +
                String(item, "summary"));
        failedJobs.push_back(std::move(item));
    }
    AddItem(info["cause"], "failedJobs", failedJobs, "failed jobs: " + failedJobs.dump());
    if (repeatedBadge && repeatedBadge->is_object()) {
        json badge = {{"count", Number(*repeatedBadge, "failedCount", 0)},
                      {"threshold", Number(*repeatedBadge, "threshold", 3)},
                      {"lineageRoot", String(*repeatedBadge, "rootId")}};
        AddItem(info["cause"], "repeatedFailure", badge,
                "repeated lineage failures in this direction: " +
                std::to_string(Number(*repeatedBadge, "failedCount", 0)));
        AddItem(info["background"], "lineageRoot", String(*repeatedBadge, "rootId"),
                "lineage root: " + String(*repeatedBadge, "rootId"));
    }
    AddItem(info["background"], "directionKind", dir.kind, "direction kind: " + dir.kind);
    AddItem(info["background"], "directionTitle", dir.title, "title: " + dir.title);
    AddItem(info["environment"], "queue", queue, "queue: " + queue);
    AddItem(info["conditions"], "directionState", std::string("failed"), "direction state: failed");
    if (!dir.btId.empty())
        AddItem(info["background"], "behaviorTree", dir.btId, "BT: " + dir.btId);
    if (!dir.taskId.empty())
        AddItem(info["background"], "task", dir.taskId, "task: " + dir.taskId);
    AddItem(info["reason"], "directionFailure", dir.id,
            "direction " + dir.id + " ended in failure; decide whether to retry, rescue or ignore it.");

    bool anyNeedsHuman = (repeatedBadge && repeatedBadge->is_object());
    bool allTransientHigh = !dir.failedJobs.empty();
    bool allProgressingTimeout = !dir.failedJobs.empty();
    for (const json* job : dir.failedJobs) {
        const json failure = FailureFor(*job);
        const std::string cls = FailureClass(failure);
        const std::string sug = String(failure, "suggestedAction");
        const std::string conf = Confidence(failure);
        if (cls == "auth_error" || cls == "permission_denied" || cls == "cancelled" ||
            sug == "human" || sug == "escalate") {
            anyNeedsHuman = true;
        }
        const bool transient = (cls == "crash" || cls == "killed") && conf == "high";
        if (!transient) allTransientHigh = false;
        const bool progTimeout = (cls == "timeout" || AttemptReason(LastAttempt(*job)) == "timed_out") &&
                                 TriageTimeoutPattern(*job) == "progressing";
        if (!progTimeout) allProgressingTimeout = false;
    }

    std::string recCandidate;
    std::string recConfidence = "low";
    std::string recRationale = "Check the failed job(s) and choose whether to retry, rescue with changes, or ignore.";
    std::string recRationaleKey = "directionCheckCause";

    if (anyNeedsHuman) {
        recCandidate.clear();
        recConfidence = "low";
        recRationale = "One or more failures require human judgment (or repeated lineage failure).";
        recRationaleKey = "directionNeedsHuman";
    } else if (allTransientHigh) {
        recCandidate = "retry";
        recConfidence = "high";
        recRationale = "All failed jobs appear to be transient crashes; an unchanged retry is safe.";
        recRationaleKey = "directionTransientRetry";
    } else if (allProgressingTimeout) {
        recCandidate = "retry";
        recConfidence = "medium";
        recRationale = "Jobs were still progressing near timeout; review timeout settings or retry.";
        recRationaleKey = "directionTimeoutProgressing";
    }

    AddItem(info["reason"], "recommendationRationale",
            {{"key", recRationaleKey}, {"params", json::object()}},
            "recommendation: " + recRationale);

    long long maxHops = 2;
    if (in.config.is_object() && in.config.contains("triage_redo_max_hops") &&
        in.config["triage_redo_max_hops"].is_number()) {
        const long long configured = in.config["triage_redo_max_hops"].get<long long>();
        if (configured >= 0) maxHops = configured;
    }
    json retryParams = {{"directionId", dir.id}, {"failedJobIds", json::array()}};
    for (const json* job : dir.failedJobs) retryParams["failedJobIds"].push_back(String(*job, "id"));
    if (!dir.btId.empty()) retryParams["btId"] = dir.btId;
    json redoParams = {{"directionId", dir.id}, {"maxHops", maxHops}};
    if (!dir.taskId.empty()) redoParams["taskId"] = dir.taskId;
    json candidates = json::array();
    AddCandidate(candidates, "retry", "Retry direction",
                 "Retry every failed job in this direction, or retry the behavior tree.",
                 true, std::move(retryParams));
    AddCandidate(candidates, "redo", "Rescue with changes",
                 "Create a superseding direction in this task with changed instructions.",
                 false, std::move(redoParams));
    AddCandidate(candidates, "ignore", "Ignore", "Record that this direction needs no action.", false);
    AddCandidate(candidates, "ack", "Acknowledge", "Confirm that this direction was reviewed.", false);

    json target = {{"directionId", dir.id}, {"directionKind", dir.kind},
                   {"failedCount", static_cast<long long>(dir.failedJobs.size())},
                   {"failedJobIds", json::array()}, {"maxHops", maxHops}};
    for (const json* job : dir.failedJobs) target["failedJobIds"].push_back(String(*job, "id"));
    if (!dir.btId.empty()) target["btId"] = dir.btId;
    if (!dir.taskId.empty()) target["taskId"] = dir.taskId;
    if (!queue.empty()) target["queue"] = queue;
    target["failureStamp"] = failureStamp;
    if (repeatedBadge && repeatedBadge->is_object()) {
        target["repeatedFailureCount"] = Number(*repeatedBadge, "failedCount", 0);
        target["lineageRoot"] = String(*repeatedBadge, "rootId");
    }
    json flags = {{"needsHuman", anyNeedsHuman}, {"timeoutPattern", ""}, {"directionId", dir.id},
                  {"directionKind", dir.kind}};
    if (repeatedBadge && repeatedBadge->is_object())
        flags["repeatedFailure"] = {{"count", Number(*repeatedBadge, "failedCount", 0)},
                                    {"threshold", Number(*repeatedBadge, "threshold", 3)},
                                    {"lineageRoot", String(*repeatedBadge, "rootId")}};
    json card = {{"id", dir.id}, {"key", key}, {"kind", "direction_failure"},
                 {"target", std::move(target)}, {"createdAt", in.now}, {"updatedAt", in.now},
                 {"state", "pending"}, {"info", std::move(info)}, {"candidates", std::move(candidates)},
                 {"recommendation", {{"source", "hancho"}, {"candidateId", recCandidate},
                                     {"confidence", recConfidence},
                                     {"rationale", recRationale},
                                     {"rationaleKey", recRationaleKey}, {"rationaleParams", json::object()}}},
                 {"advice", nullptr}, {"adviceState", "none"}, {"decision", nullptr},
                 {"flags", std::move(flags)}};
    return card;
}

// An escalation card is made per failed run of an escalate node. The run is the node's start time: a retry
// with reset counters restarts the run count, so the count alone cannot tell two failures apart.
std::string EscalationKey(const std::string& btId, const std::string& nodeId, const std::string& run) {
    return "esc:" + btId + "/" + nodeId + (run.empty() ? std::string() : "#" + run);
}

// Cards made before escalations were keyed by run have no "#run" suffix.
std::string LegacyEscalationKey(const std::string& key) {
    if (key.rfind("esc:", 0) != 0) return std::string();
    const size_t hash = key.find('#');
    return hash == std::string::npos ? std::string() : key.substr(0, hash);
}

// The start time of the escalation that is failing now (empty when none is failing).
std::string CurrentEscalationRun(const json& failures, const std::string& btId, const std::string& nodeId) {
    for (const auto& failure : failures.is_array() ? failures : json::array())
        if (String(failure, "btId") == btId && String(failure, "nodeId") == nodeId) return String(failure, "startedAt");
    return std::string();
}

const json* FindCandidate(const json& card, const std::string& candidateId) {
    const auto candidates = card.find("candidates");
    if (candidates == card.end() || !candidates->is_array()) return nullptr;
    for (const auto& candidate : *candidates)
        if (String(candidate, "id") == candidateId) return &candidate;
    return nullptr;
}

std::string WhyNot(const std::string& value) {
    return value.empty() ? "automatic action is not allowed" : value;
}

} // namespace

std::string TriageCardIdFromKey(const std::string& key) {
    uint32_t hash = 2166136261u;
    for (unsigned char c : key) {
        hash ^= c;
        hash *= 16777619u;
    }
    std::ostringstream out;
    out << 'c' << std::hex << std::nouppercase << std::setw(8) << std::setfill('0') << hash;
    return out.str();
}

std::string TriageTimeoutPattern(const nlohmann::json& job) {
    const json failure = FailureFor(job);
    const json attempts = Array(job, "attempts");
    const json last = LastAttempt(job);
    if (FailureClass(failure) == "idle_stall" || FailureClass(failure) == "startup_hang") return "stalled";
    if (FailureClass(failure) != "timeout" && AttemptReason(last) != "timed_out") return "";
    if (attempts.size() >= 2 && TimedOut(attempts[attempts.size() - 2])) return "repeated";
    const json activity = Object(failure, "lastActivity");
    long long since = Number(activity, "sinceSec", -1);
    if (since < 0) since = Number(Object(last, "failure"), "lastActivitySinceSec", -1);
    const long long timeout = Number(job, "timeout_sec", 0);
    if (since < 0) return "";
    return since <= std::max(30LL, timeout / 10) ? "progressing" : "stalled";
}

nlohmann::json BuildTriageCandidates(const TriageInputs& in) {
    json fresh = json::array();
    if (Lower(String(in.config, "triage_mode", "semi")) == "off") return fresh;
    // The triage run's own jobs (_triage queue, triage-llm) never produce cards, in any builder below.
    // A failed advice run that produced a card would start another advice run, and each new attempt
    // gets a new card key, so the card reopens again and again.
    json jobs = json::array();
    if (in.jobs.is_array()) {
        for (const auto& job : in.jobs) {
            if (job.is_object() && (String(job, "taskqueue") == "_triage" ||
                                    Lower(String(job, "name")).rfind("triage-llm", 0) == 0)) continue;
            jobs.push_back(job);
        }
    }
    const json btFailures = in.btFailures.is_array() ? in.btFailures : json::array();
    const json btStates = in.btStates.is_object() ? in.btStates : json::object();
    // Built once per call: the per-job checks below are lookups, not scans of the whole list.
    const JobLookup lookup = BuildJobLookup(jobs);
    const JobLookup fullLookup = BuildJobLookup(in.jobs);
    // The cards already stored, by key, for direction cards (see BuildDirectionFailureCard).
    std::unordered_map<std::string, const json*> priorByKey;
    if (in.existingCards.is_array()) {
        for (const auto& card : in.existingCards) {
            const std::string key = String(card, "key");
            if (!key.empty()) priorByKey.emplace(key, &card);
        }
    }

    auto foreachParentKey = [](const std::string& nodeKey) -> std::string {
        const size_t lb = nodeKey.find('[');
        if (lb == std::string::npos || lb == 0) return "";
        const size_t rb = nodeKey.find(']', lb + 1);
        if (rb == std::string::npos) return "";
        return nodeKey.substr(0, lb);
    };
    struct ForeachGroup {
        std::string btId;
        std::string parentKey;
        std::vector<const json*> failedJobs;
    };
    std::map<std::string, ForeachGroup> foreachGroups;

    for (const auto& job : jobs) {
        if (!job.is_object() || Bool(job, "virtual") || String(job, "taskqueue") == "_triage" ||
            String(job, "taskqueue") == "quickfix") continue;
        const std::string jobId = String(job, "id");
        if (jobId.empty()) continue;
        // The advice engine's own jobs (triage-llm) must not create cards: a failed advice run
        // would otherwise start another advice run, looping forever.
        if (jobId.find("triage-llm") != std::string::npos || Lower(String(job, "name")).rfind("triage-llm", 0) == 0) continue;
        // A job whose last attempt was killed (by a person, a dashboard button or a dropped
        // WinConsoleServer session) is not a failure to triage. Same rule as the process check.
        if (AttemptReason(LastAttempt(job)) == "killed") continue;
        const json bt = Object(job, "bt");
        const std::string btId = String(bt, "id");
        bool btFailed = true;
        if (!btId.empty()) {
            const auto state = btStates.find(btId);
            if (state != btStates.end() && state->is_string()) btFailed = state->get<std::string>() == "failed";
        }
        // 102-10: a failed job that belongs to a direction is reported on the direction's card.
        if (JobDirectionId(job).empty() &&
            String(job, "state") == "failed" && btFailed && !IsJobInsideEscalation(job, btFailures)) {
            const std::string parentKey = !btId.empty() ? foreachParentKey(String(bt, "node")) : "";
            if (!parentKey.empty()) {
                const std::string gkey = btId + ":" + parentKey;
                auto& g = foreachGroups[gkey];
                g.btId = btId;
                g.parentKey = parentKey;
                g.failedJobs.push_back(&job);
            } else {
                fresh.push_back(BuildJobFailureCard(job, in, fullLookup));
            }
        }

        const json timing = Object(job, "timing_feedback");
        const std::string accuracy = String(timing, "accuracy");
        if (accuracy == "diverged_over" || accuracy == "diverged_under") {
            const std::string key = "timing:" + jobId;
            const long long duration = Number(timing, "duration_sec", 0);
            const long long estimate = Number(timing, "estimate_sec", Number(job, "estimate_sec", 0));
            json info = {{"intent", json::array()}, {"cause", json::array()}, {"background", json::array()},
                         {"environment", json::array()}, {"conditions", json::array()},
                         {"reason", json::array()}};
            AddItem(info["intent"], "summary", String(job, "summary"), String(job, "summary"));
            AddItem(info["cause"], "timingAccuracy", accuracy, "timing accuracy: " + accuracy);
            AddItem(info["background"], "jobName", String(job, "name", jobId), "name: " + String(job, "name", jobId));
            AddItem(info["background"], "jobSummary", String(job, "summary"), String(job, "summary"));
            AddItem(info["background"], "queue", String(job, "taskqueue"), "queue: " + String(job, "taskqueue"));
            if (!String(job, "host").empty()) AddItem(info["environment"], "host", String(job, "host"), "host: " + String(job, "host"));
            else AddItem(info["environment"], "host", "local", "host: local");
            AddItem(info["environment"], "cwd", String(job, "cwd"), "cwd: " + String(job, "cwd"));
            AddItem(info["conditions"], "actualDurationSec", duration, "actual durationSec: " + std::to_string(duration));
            AddItem(info["conditions"], "estimateSec", estimate, "estimateSec: " + std::to_string(estimate));
            AddItem(info["conditions"], "ratio", timing.value("ratio", json()),
                    "ratio: " + timing.value("ratio", json()).dump());
            const double defaultThreshold = accuracy == "diverged_over" ? 2.0 : 0.33;
            const std::string thresholdKey = accuracy == "diverged_over"
                ? "audit_timing_divergence_threshold" : "audit_timing_under_threshold";
            double threshold = defaultThreshold;
            if (in.config.is_object() && in.config.contains(thresholdKey.c_str()) && in.config[thresholdKey.c_str()].is_number())
                threshold = in.config[thresholdKey.c_str()].get<double>();
            AddItem(info["conditions"], "divergenceThreshold", threshold,
                    "divergence threshold: " + std::to_string(threshold));
            const std::string jobName = String(job, "name", jobId);
            int affected = 0;
            for (const auto& candidate : jobs) {
                const std::string state = String(candidate, "state");
                if (String(candidate, "taskqueue") == String(job, "taskqueue") &&
                    String(candidate, "name").rfind(jobName, 0) == 0 && state != "succeeded" &&
                    state != "failed" && state != "cancelled" && state != "takenOver") ++affected;
            }
            AddItem(info["conditions"], "recalibrateCount", affected,
                    "unfinished same-name jobs recalibrate would change: " + std::to_string(affected));
            AddItem(info["reason"], "timingAdvice", String(timing, "advice"), String(timing, "advice"));
            json candidates = json::array();
            AddCandidate(candidates, "recalibrate", "Recalibrate estimates",
                         "Update estimates of unfinished similar jobs using this actual duration.", true,
                         {{"actualDurationSec", duration}, {"name", String(job, "name")},
                          {"queue", String(job, "taskqueue")}});
            AddCandidate(candidates, "ignore", "Ignore", "Record that this divergence needs no action.", false);
            fresh.push_back(BuildSimpleCard(key, "timing_divergence",
                {{"jobId", jobId}, {"queue", String(job, "taskqueue")},
                 {"name", String(job, "name", jobId)}, {"actualDurationSec", duration}},
                info, candidates, "recalibrate", "medium",
                "Use the measured duration to recalibrate unfinished jobs of the same kind and queue.", in.now));
        }

        const std::string resourceWait = String(job, "resource_wait");
        if (!resourceWait.empty() && resourceWait != "null") {
            const std::string key = "res:" + jobId + "=" + resourceWait;
            json info = {{"intent", json::array()}, {"cause", json::array()}, {"background", json::array()},
                         {"environment", json::array()}, {"conditions", json::array()},
                         {"reason", json::array()}};
            AddItem(info["intent"], "summary", String(job, "summary"), String(job, "summary"));
            AddItem(info["cause"], "resourceWait", resourceWait, "waiting for resource: " + resourceWait);
            AddItem(info["background"], "jobName", String(job, "name", jobId), "name: " + String(job, "name", jobId));
            AddItem(info["background"], "jobSummary", String(job, "summary"), String(job, "summary"));
            AddItem(info["background"], "queue", String(job, "taskqueue"), "queue: " + String(job, "taskqueue"));
            const std::string host = String(job, "host");
            AddItem(info["environment"], "host", host.empty() ? json("local") : json(host), "host: " + (host.empty() ? "local" : host));
            AddItem(info["environment"], "cwd", String(job, "cwd"), "cwd: " + String(job, "cwd"));
            std::string holderId = resourceWait.substr(0, resourceWait.find(':'));
            const size_t queuedMark = holderId.find(" (queued ahead)");
            if (queuedMark != std::string::npos) holderId.resize(queuedMark);
            const json* holderJob = FindJob(lookup, jobs, holderId);
            const json emptyJob = json::object();
            const json& holder = holderJob ? *holderJob : emptyJob;
            const std::string holderState = String(holder, "state");
            std::string lockMode = "unknown";
            const std::string resourceName = TrimWhitespace(resourceWait.find(':') == std::string::npos ? resourceWait : resourceWait.substr(resourceWait.find(':') + 1));
            for (const char* mode : {"write", "read"}) for (const auto& lock : Array(Object(job, "resources"), mode))
                if (lock.is_string() && lock.get<std::string>() == resourceName) lockMode = mode;
            json holderValue = {{"lockMode", lockMode}, {"resource", resourceWait}};
            if (!holderId.empty()) holderValue["jobId"] = holderId;
            if (!holderState.empty()) holderValue["state"] = holderState;
            const json holderAttempts = Array(holder, "attempts");
            if (!holderAttempts.empty()) {
                // The start time is stored; runningSec is computed when the card is read.
                std::time_t started = 0;
                if (ParseTime(String(holderAttempts.back(), "start"), started))
                    holderValue["holderStartedAt"] = String(holderAttempts.back(), "start");
            }
            AddItem(info["environment"], "resourceHolder", holderValue,
                    "holder job " + holderId + (holderState.empty() ? "" : " [" + holderState + "]") + " (" + lockMode + " lock)");
            std::time_t created = 0;
            if (ParseTime(String(job, "created_at"), created)) {
                AddItem(info["conditions"], "waitingSince", {{"at", String(job, "created_at")}},
                        "waiting since " + String(job, "created_at"));
            }
            AddItem(info["reason"], "resourceConflict", {{"lockMode", lockMode}, {"resource", resourceWait}},
                    lockMode == "write" ? "A write lock conflicts with another lock." :
                    lockMode == "read" ? "A read lock is waiting for a conflicting write lock." :
                    "The job is waiting for a resource lock.");
            json candidates = json::array();
            AddCandidate(candidates, "wait", "Wait", "Record the wait and let resource scheduling continue.", true);
            AddCandidate(candidates, "fix_spec", "Ask the supervisor to fix the specification", "Launch the supervisor with this wait information.", false);
            AddCandidate(candidates, "ignore", "Ignore", "Record that this wait needs no action.", false);
            fresh.push_back(BuildSimpleCard(key, "resource_wait",
                {{"jobId", jobId}, {"queue", String(job, "taskqueue")},
                 {"name", String(job, "name", jobId)}, {"resourceWait", resourceWait}},
                info, candidates, "wait", "medium", "Let the resource scheduler continue while recording the wait.", in.now));
        }
    }

    for (const auto& [gkey, g] : foreachGroups) {
        (void)gkey;
        if (g.failedJobs.empty()) continue;
        const std::string key = "foreach:" + g.btId + ":" + g.parentKey;
        json info = {{"intent", json::array()}, {"cause", json::array()}, {"background", json::array()},
                     {"environment", json::array()}, {"conditions", json::array()},
                     {"reason", json::array()}};
        AddItem(info["intent"], "btForeach", {{"btId", g.btId}, {"node", g.parentKey}},
                "BT " + g.btId + " forEach " + g.parentKey);
        AddItem(info["cause"], "failedCount", static_cast<long long>(g.failedJobs.size()),
                "failed items in forEach: " + std::to_string(g.failedJobs.size()));
        json failedItems = json::array();
        std::string repLog;
        for (const json* jptr : g.failedJobs) {
            const json& fj = *jptr;
            const json last = LastAttempt(fj);
            const std::string lf = String(last, "log_file");
            if (repLog.empty() && !lf.empty()) repLog = lf;
            failedItems.push_back({
                {"jobId", String(fj, "id")},
                {"node", String(Object(fj, "bt"), "node")},
                {"failureClass", FailureClass(FailureFor(fj))},
                {"summary", String(fj, "summary")},
                {"logFile", lf}
            });
        }
        AddItem(info["cause"], "failedItems", failedItems, "failed items: " + failedItems.dump());
        if (!repLog.empty()) {
            AddItem(info["environment"], "representativeLog", repLog, "representative log: " + repLog);
        }
        json candidates = json::array();
        AddCandidate(candidates, "bt_retry", "Retry failed forEach items",
                     ("Run bt retry --id " + g.btId + " --from " + g.parentKey + " (succeeded items are skipped).").c_str(), true);
        AddCandidate(candidates, "bt_cancel", "Cancel BT", "Cancel the remaining behavior tree.", false);
        fresh.push_back(BuildSimpleCard(
            key, "bt_foreach_failure",
            {{"btId", g.btId}, {"nodeId", g.parentKey}, {"node", g.parentKey},
             {"failedCount", static_cast<long long>(g.failedJobs.size())}},
            info, candidates, "bt_retry", "high",
            "Retry only failed items in forEach '" + g.parentKey + "' via bt retry.", in.now));
    }

    // 100-8: Detect repeated failures along a job lineage (default threshold 3, configurable via
    // `lineage_repeat_failures`) and emit one human-escalation card per lineage.
    long long repeatThreshold = 3;
    if (in.config.is_object() && in.config.contains("lineage_repeat_failures") &&
        in.config["lineage_repeat_failures"].is_number()) {
        const long long configured = in.config["lineage_repeat_failures"].get<long long>();
        if (configured >= 1) repeatThreshold = configured;
    }
    std::unordered_map<std::string, const json*> jobById;
    std::vector<std::string> jobOrder;
    for (const auto& job : jobs) {
        if (!job.is_object() || Bool(job, "virtual") || String(job, "taskqueue") == "_triage") continue;
        const std::string jobId = String(job, "id");
        if (jobId.empty()) continue;
        if (jobById.emplace(jobId, &job).second) jobOrder.push_back(jobId);
    }
    auto lineageRootOf = [&](const std::string& startId) {
        std::string cur = startId;
        std::unordered_set<std::string> seen;
        while (!cur.empty() && seen.insert(cur).second) {
            const auto it = jobById.find(cur);
            if (it == jobById.end()) break;
            const std::string prev = String(*(it->second), "supersedes");
            if (prev.empty() || jobById.find(prev) == jobById.end()) break;
            cur = prev;
        }
        return cur;
    };
    std::unordered_map<std::string, std::vector<const json*>> lineages;
    std::vector<std::string> rootOrder;
    for (const std::string& jobId : jobOrder) {
        const std::string rootId = lineageRootOf(jobId);
        if (rootId.empty()) continue;
        auto [it, inserted] = lineages.emplace(rootId, std::vector<const json*>{});
        if (inserted) rootOrder.push_back(rootId);
        it->second.push_back(jobById[jobId]);
    }
    std::unordered_map<std::string, json> repeatedByDirection;
    for (const std::string& rootId : rootOrder) {
        const auto& chain = lineages[rootId];
        long long failedCount = 0;
        const json* latestFailed = nullptr;
        const json* latestJob = chain.back();
        json lineageJobIds = json::array();
        for (const json* j : chain) {
            lineageJobIds.push_back(String(*j, "id"));
            if (String(*j, "state") == "failed") {
                ++failedCount;
                latestFailed = j;
            }
        }
        if (failedCount < repeatThreshold || !latestFailed) continue;
        if (const auto rootIt = jobById.find(rootId); rootIt != jobById.end()) {
            const json* cur = rootIt->second;
            std::unordered_set<std::string> seen;
            while (cur && seen.insert(String(*cur, "id")).second) {
                const std::string nextId = String(*cur, "superseded_by");
                if (nextId.empty()) break;
                const auto nextIt = jobById.find(nextId);
                if (nextIt == jobById.end()) break;
                cur = nextIt->second;
            }
            if (cur) latestJob = cur;
        }
        const std::string targetJobId = String(*latestJob, "id", String(*latestFailed, "id"));
        const std::string targetDirectionId = JobDirectionId(*latestJob);
        // 102-10 / 100-8: a repeated lineage is a badge on the latest job's direction card, not
        // an extra card. Legacy jobs without directionId keep the standalone escalation card.
        if (!targetDirectionId.empty()) {
            repeatedByDirection[targetDirectionId] = {
                {"failedCount", failedCount}, {"threshold", repeatThreshold}, {"rootId", rootId}};
            continue;
        }
        const std::string taskId = String(*latestJob, "task_id");
        const std::string key = "lineage:" + rootId;
        json info = {{"intent", json::array()}, {"cause", json::array()}, {"background", json::array()},
                     {"environment", json::array()}, {"conditions", json::array()},
                     {"reason", json::array()}};
        AddItem(info["intent"], "summary", String(*latestJob, "summary"), String(*latestJob, "summary"));
        AddItem(info["cause"], "lineageRepeatedFailure",
                {{"failedCount", failedCount}, {"threshold", repeatThreshold}, {"rootId", rootId}},
                "failed " + std::to_string(failedCount) + " times in lineage " + rootId);
        AddItem(info["background"], "lineageRoot", rootId, "lineage root: " + rootId);
        AddItem(info["background"], "lineageJobs", lineageJobIds, "lineage jobs: " + lineageJobIds.dump());
        AddItem(info["background"], "jobName", String(*latestJob, "name", targetJobId),
                "name: " + String(*latestJob, "name", targetJobId));
        AddItem(info["background"], "queue", String(*latestJob, "taskqueue"),
                "queue: " + String(*latestJob, "taskqueue"));
        AddItem(info["conditions"], "failedCount", failedCount,
                "failed jobs in lineage: " + std::to_string(failedCount));
        AddItem(info["conditions"], "lineageThreshold", repeatThreshold,
                "threshold: " + std::to_string(repeatThreshold));
        const std::string rationale =
            "The same lineage has failed repeatedly; a human should inspect the pattern and decide.";
        AddItem(info["reason"], "recommendationRationale",
                {{"key", "lineageRepeatedFailure"},
                 {"params", {{"failedCount", failedCount}, {"threshold", repeatThreshold}}}},
                "recommendation: " + rationale);

        json candidates = json::array();
        AddCandidate(candidates, "ignore", "Ignore", "Record that this failure needs no action.", false);
        AddCandidate(candidates, "cancel", "Cancel", "Cancel this job.", false);

        json target = {{"jobId", targetJobId},
                       {"lineageRoot", rootId},
                       {"queue", String(*latestJob, "taskqueue")},
                       {"name", String(*latestJob, "name", targetJobId)},
                       {"failedCount", failedCount},
                       {"threshold", repeatThreshold}};
        if (!taskId.empty()) target["taskId"] = taskId;

        json card = BuildSimpleCard(key, "lineage_repeated_failure", target, info, candidates,
                                    "", "low", rationale, in.now);
        card["recommendation"]["rationaleKey"] = "lineageRepeatedFailure";
        card["recommendation"]["rationaleParams"] = {{"failedCount", failedCount}, {"threshold", repeatThreshold}};
        card["flags"]["needsHuman"] = true;
        fresh.push_back(std::move(card));
    }

    // 102-10: build at most one card per failed direction. A BT direction is only reported when
    // the tree itself ended in `failed`; intermediate fix-loop, retry and escalation failures
    // are left to the tree. A jobs direction is reported once all its jobs have finished.
    const std::vector<DirectionFailure> directions = CollectDirections(in);
    std::unordered_set<std::string> directionBtIds;
    for (const auto& dir : directions) {
        if (!dir.btId.empty()) directionBtIds.insert(dir.btId);
        if (dir.disabled) continue;
        bool finished = false;
        if (dir.kind == "bt" || (!dir.btId.empty() && !btStates.empty())) {
            const std::string treeState = String(btStates, dir.btId.c_str());
            finished = treeState == "failed";
        } else {
            finished = !dir.jobs.empty();
            for (const json* job : dir.jobs) {
                if (lookup.superseded.count(String(*job, "id"))) continue;
                if (!IsFinishedJobState(String(*job, "state"))) { finished = false; break; }
            }
        }
        if (!finished) continue;
        DirectionFailure ready = dir;
        for (const json* job : dir.jobs) {
            if (String(*job, "state") != "failed" || lookup.superseded.count(String(*job, "id"))) continue;
            // quickfix jobs are the triage LLM's own one-line fixes. Their failure is reported back to that
            // LLM through its run; a card per failed quickfix starts another run, which issues another quickfix.
            if (String(*job, "taskqueue") == "quickfix") continue;
            ready.failedJobs.push_back(job);
        }
        if (ready.failedJobs.empty()) continue;
        const json* badge = nullptr;
        auto badgeIt = repeatedByDirection.find(dir.id);
        if (badgeIt != repeatedByDirection.end()) badge = &badgeIt->second;
        const json* prior = nullptr;
        if (const auto priorIt = priorByKey.find("dir:" + dir.id); priorIt != priorByKey.end()) prior = priorIt->second;
        fresh.push_back(BuildDirectionFailureCard(ready, in, badge, prior));
    }

    for (const auto& failure : btFailures) {
        if (!failure.is_object()) continue;
        const std::string btId = String(failure, "btId");
        const std::string nodeId = String(failure, "nodeId");
        if (btId.empty() || nodeId.empty()) continue;
        // A tree with a direction is represented by its direction card; intermediate escalation
        // failures are not separate triage decisions (102-10).
        if (directionBtIds.count(btId)) continue;
        const std::string run = String(failure, "startedAt");
        const std::string key = EscalationKey(btId, nodeId, run);
        const std::string detail = String(failure, "detail", "escalation failed");
        json info = {{"intent", json::array()}, {"cause", json::array()}, {"background", json::array()},
                     {"environment", json::array()}, {"conditions", json::array()},
                     {"reason", json::array()}};
        AddItem(info["intent"], "treeIntent", String(failure, "treeIntent"), String(failure, "treeIntent"));
        AddItem(info["cause"], "escalationFailure", detail, "behavior tree escalation failed: " + detail);
        AddItem(info["background"], "treeId", btId, "BT: " + btId);
        AddItem(info["background"], "treeName", String(failure, "treeName"), "tree: " + String(failure, "treeName"));
        AddItem(info["background"], "treeState", String(failure, "treeState"), "tree state: " + String(failure, "treeState"));
        AddItem(info["background"], "nodeId", nodeId, "node: " + nodeId);
        AddItem(info["background"], "question", String(failure, "question"), "question: " + String(failure, "question"));
        AddItem(info["background"], "options", Array(failure, "options"), "options: " + Array(failure, "options").dump());
        AddItem(info["background"], "guidance", String(failure, "guidance"), "guidance: " + String(failure, "guidance"));
        AddItem(info["background"], "relatedJobs", Array(failure, "jobs"), "related jobs: " + Array(failure, "jobs").dump());
        AddItem(info["environment"], "queue", String(failure, "queue"), "queue: " + String(failure, "queue"));
        if (Number(failure, "timeoutSec") > 0)
            AddItem(info["conditions"], "escalationTimeoutSec", Number(failure, "timeoutSec"),
                    "escalation timeout: " + std::to_string(Number(failure, "timeoutSec")) + "s");
        AddItem(info["reason"], "treeFailureReason", detail, detail);
        json candidates = json::array();
        AddCandidate(candidates, "bt_retry", "Retry behavior tree", "Retry the failed escalation node.", true);
        AddCandidate(candidates, "bt_resume", "Resume with an answer", "Supply an answer to the escalation.", false);
        AddCandidate(candidates, "bt_cancel", "Cancel behavior tree", "Cancel this behavior tree.", false);
        AddCandidate(candidates, "fix_spec", "Ask the supervisor to fix the specification", "Launch the supervisor with the failure information.", false);
        AddCandidate(candidates, "ignore", "Ignore", "Record that this failure needs no action.", false);
        fresh.push_back(BuildSimpleCard(key, "bt_escalation_failure",
            {{"btId", btId}, {"nodeId", nodeId}, {"treeName", String(failure, "treeName")}, {"startedAt", run}},
            info, candidates, "", "low",
            "A human should inspect the failed decision request.", in.now));
    }
    return fresh;
}

nlohmann::json BuildProcessTriageCandidates(const nlohmann::json& processes) {
    json fresh = json::array();
    if (!processes.is_array()) return fresh;
    for (const auto& process : processes) {
        if (!process.is_object()) continue;
        const std::string name = String(process, "name");
        if (Lower(name).rfind("triage-llm", 0) == 0) continue;
        if (!String(process, "job_key").empty() || Number(process, "job_id", 0) > 0 ||
            Number(process, "attempt", 0) > 0) continue;
        const std::string state = Lower(String(process, "state"));
        // "killed" means someone stopped the process on purpose (kill command, dashboard button,
        // closing a supervisor terminal); that needs no decision, so only Hancho-detected ends count.
        if (state != "failed" && state != "timed_out" && state != "idle_timed_out" && state != "startup_timed_out") continue;
        const std::string id = process.contains("id") && process["id"].is_string()
            ? process["id"].get<std::string>()
            : (process.contains("id") && process["id"].is_number()
                ? std::to_string(Number(process, "id", 0)) : std::string());
        const std::string started = String(process, "start_time");
        if (id.empty() || started.empty()) continue;
        const std::string key = "proc:" + id + "@" + started;
        const std::string command = String(process, "command");
        const std::string cwd = String(process, "cwd");
        std::string mode = String(process, "mode", "pipe");
        if (mode == "conpty") mode = "pty";
        const long long elapsedMs = Number(process, "elapsed_ms", 0);
        const long long timeoutSec = Number(process, "timeout_sec", 0);
        const long long idleTimeoutSec = Number(process, "idle_timeout_sec", 0);
        json info = {{"intent", json::array()}, {"cause", json::array()}, {"background", json::array()},
                     {"environment", json::array()}, {"conditions", json::array()},
                     {"reason", json::array()}};
        AddItem(info["intent"], "command", command, "command: " + command);
        AddItem(info["cause"], "endState", state, "state: " + state);
        if (process.contains("exit_code") && process["exit_code"].is_number() && Number(process, "exit_code", -1) >= 0)
            AddItem(info["cause"], "exitCode", Number(process, "exit_code", -1),
                    "exit code: " + std::to_string(Number(process, "exit_code", -1)));
        AddItem(info["background"], "processName", name, "name: " + name);
        AddItem(info["background"], "command", command, "command: " + command);
        AddItem(info["background"], "startedAt", started, "started at: " + started);
        AddItem(info["environment"], "cwd", cwd, "cwd: " + cwd);
        AddItem(info["environment"], "mode", mode, "mode: " + mode);
        if (timeoutSec > 0) AddItem(info["conditions"], "timeoutSec", timeoutSec, "timeoutSec: " + std::to_string(timeoutSec));
        if (idleTimeoutSec > 0) AddItem(info["conditions"], "idleTimeoutSec", idleTimeoutSec,
                                        "idleTimeoutSec: " + std::to_string(idleTimeoutSec));
        if (elapsedMs > 0) AddItem(info["conditions"], "durationSec", elapsedMs / 1000,
                                   "elapsedSec: " + std::to_string(elapsedMs / 1000));
        AddItem(info["reason"], "processEndReason", state, "process ended in state " + state);
        const std::string log = String(process, "log_file");
        if (!log.empty()) {
            const auto lines = TailLines(log, 8);
            if (!lines.empty()) {
                json tail = json::array();
                for (const auto& line : lines) tail.push_back(Clip(line));
                AddItem(info["cause"], "lastOutput", {{"file", log}, {"lines", tail}},
                        "last log lines: " + tail.dump());
            }
            AddItem(info["cause"], "logFile", log, "log: " + log);
        }
        json candidates = json::array();
        AddCandidate(candidates, "restart", "Restart", "Start the same command again with the same name and working directory.", false);
        AddCandidate(candidates, "ack", "Acknowledge", "Record that this process failure was reviewed.", false);
        fresh.push_back(BuildSimpleCard(key, "process_failure",
            {{"processId", id}, {"name", name}, {"command", command}, {"cwd", cwd},
             {"mode", mode}, {"timeoutSec", timeoutSec}, {"idleTimeoutSec", idleTimeoutSec}},
            info, candidates, "", "low", "Hancho cannot determine whether a plain process should be restarted.",
            String(process, "start_time")));
    }
    return fresh;
}

nlohmann::json BuildRoutineStaleFailureCard(const std::string& name, const std::string& runId,
                                            const nlohmann::json& diff,
                                            const nlohmann::json& failedNodes,
                                            const std::string& now) {
    const std::string key = "routine-stale:" + name + ":" + runId;
    json info = {{"intent", json::array()}, {"cause", json::array()}, {"background", json::array()},
                 {"environment", json::array()}, {"conditions", json::array()},
                 {"reason", json::array()}};
    AddItem(info["summary"], "routineFailure", name + " was stale and failed",
            "Routine '" + name + "' ran while its inputs were stale and failed; review the input diff and update the definition.");
    AddItem(info["intent"], "routineName", name, "routine: " + name);
    AddItem(info["cause"], "routineState", std::string("stale"),
            "the routine run started while its inputs were stale");
    AddItem(info["background"], "runId", runId, "run: " + runId);
    AddItem(info["conditions"], "inputDiff", diff, "input diff: " + diff.dump());
    AddItem(info["conditions"], "failedNodes", failedNodes, "failed nodes: " + failedNodes.dump());
    AddItem(info["reason"], "staleFailure", name + " was stale and the run failed",
            "routine '" + name + "' was stale and the run " + runId + " failed");
    json candidates = json::array();
    AddCandidate(candidates, "update_routine", "Update routine",
                 "Compare `routine show` with the input diff and let the LLM update it with `routine save --reason`.",
                 true, {{"name", name}, {"runId", runId}});
    AddCandidate(candidates, "retry", "Retry", "Run the same routine again without changing it.",
                 false, {{"name", name}});
    json card = BuildSimpleCard(key, "routine_stale_failure",
                                {{"routine", name}, {"runId", runId}}, info, candidates,
                                "update_routine", "medium",
                                "The routine was stale when it failed; its definition should be reviewed and saved again.",
                                now);
    card["persistent"] = true;
    return card;
}

std::vector<std::string> MergeTriageCards(nlohmann::json& store,
                                          nlohmann::json fresh,
                                          const std::string& now,
                                          bool* changed) {
    bool dirty = false;
    if (!store.is_object()) { store = json::object(); dirty = true; }
    if (String(store, "schema").empty()) { store["schema"] = "hancho.triage/1"; dirty = true; }
    if (!store.contains("cards") || !store["cards"].is_array()) { store["cards"] = json::array(); dirty = true; }
    if (!store.contains("autoRetries") || !store["autoRetries"].is_array()) { store["autoRetries"] = json::array(); dirty = true; }

    json& cards = store["cards"];
    // Card position by key (the first card with each key), so a fresh card is found without a scan.
    std::unordered_map<std::string, size_t> indexByKey;
    for (size_t i = 0; i < cards.size(); ++i) indexByKey.emplace(String(cards[i], "key"), i);
    // A pending or ignored escalation card from before runs were keyed adopts the first run that fails after
    // the upgrade, so one failure does not get two cards. Cards that were acted on do not adopt: a new run
    // after them is a new failure.
    if (fresh.is_array()) {
        for (auto& candidate : fresh) {
            const std::string key = String(candidate, "key");
            const std::string legacy = LegacyEscalationKey(key);
            if (legacy.empty()) continue;
            if (indexByKey.count(key)) continue;
            const std::string run = String(Object(candidate, "target"), "startedAt");
            const auto adoptable = std::find_if(cards.begin(), cards.end(), [&](const json& card) {
                const std::string state = String(card, "state");
                const std::string cardRun = String(Object(card, "target"), "startedAt");
                return String(card, "key") == legacy && (state == "pending" || state == "ignored") &&
                       (cardRun.empty() || cardRun == run);
            });
            if (adoptable == cards.end()) continue;
            // Record the run on the adopted card so a later re-failure is seen as a new run.
            if (!(*adoptable)["target"].is_object()) (*adoptable)["target"] = json::object();
            (*adoptable)["target"]["startedAt"] = run;
            dirty = true;
            candidate["key"] = legacy;
            candidate["id"] = TriageCardIdFromKey(legacy);
        }
    }
    std::unordered_set<std::string> keys;
    if (fresh.is_array()) {
        for (const auto& card : fresh) {
            if (!card.is_object()) continue;
            const std::string key = String(card, "key");
            if (!key.empty()) keys.insert(key);
        }
    }
    for (auto& card : cards) {
        if (!card.is_object() || String(card, "state") != "pending") continue;
        if (Bool(card, "persistent")) continue;
        const std::string key = String(card, "key");
        if (!key.empty() && keys.find(key) == keys.end()) {
            card["state"] = "resolved";
            card["updatedAt"] = now;
            dirty = true;
        }
    }

    std::vector<std::string> added;
    if (fresh.is_array()) {
        for (const auto& candidate : fresh) {
            if (!candidate.is_object()) continue;
            const std::string key = String(candidate, "key");
            if (key.empty()) continue;
            const auto foundIt = indexByKey.find(key);
            auto found = foundIt == indexByKey.end() ? cards.end() : cards.begin() + static_cast<std::ptrdiff_t>(foundIt->second);
            if (found == cards.end()) {
                json item = candidate;
                item["state"] = "pending";
                item["updatedAt"] = now;
                indexByKey.emplace(key, cards.size());
                cards.push_back(std::move(item));
                dirty = true;
                added.push_back(String(candidate, "id", TriageCardIdFromKey(key)));
            } else if (String(*found, "state") == "resolved" &&
                       String(*found, "resolvedReason") == "kind_disabled") {
                json item = candidate;
                item["state"] = "pending";
                item["updatedAt"] = now;
                item.erase("resolvedReason");
                *found = std::move(item);
                dirty = true;
                added.push_back(String(candidate, "id", TriageCardIdFromKey(key)));
            } else if (String(*found, "state") == "pending") {
                const json advice = Object(*found, "advice");
                const json decision = Object(*found, "decision");
                const json handoff = Object(*found, "handoff");
                const json manual = Object(*found, "manual");
                const json outcome = Object(*found, "outcome");
                const json previousCardId = (*found).value("previousCardId", json());
                const json lifecycle = (*found).value("lifecycle", json());
                const std::string adviceState = String(*found, "adviceState", "none");
                const std::string createdAt = String(*found, "createdAt", String(candidate, "createdAt", now));
                // The LLM summary is the first thing the person reads, so lift it into the
                // information table as a top-level "summary" section while the card is pending.
                json candidateInfo = Object(candidate, "info");
                const std::string adviceSummary = String(advice, "summary");
                if (!adviceSummary.empty()) {
                    if (!candidateInfo.is_object()) candidateInfo = json::object();
                    candidateInfo["summary"] = json::array(
                        {json{{"k", "summary"}, {"v", adviceSummary}, {"text", adviceSummary}}});
                }
                // Leave the card untouched (and its updatedAt stable) when nothing Hancho derives has changed.
                if (Object(*found, "info") == candidateInfo &&
                    (*found).value("candidates", json()) == candidate.value("candidates", json()) &&
                    Object(*found, "recommendation") == Object(candidate, "recommendation") &&
                    Object(*found, "flags") == Object(candidate, "flags")) {
                    continue;
                }
                *found = candidate;
                (*found)["info"] = std::move(candidateInfo);
                (*found)["createdAt"] = createdAt;
                (*found)["updatedAt"] = now;
                (*found)["advice"] = advice.empty() ? json(nullptr) : advice;
                (*found)["adviceState"] = adviceState;
                (*found)["decision"] = decision.empty() ? json(nullptr) : decision;
                if (!handoff.empty()) (*found)["handoff"] = handoff;
                if (!manual.empty()) (*found)["manual"] = manual;
                if (!outcome.empty()) (*found)["outcome"] = outcome;
                if (!previousCardId.is_null()) (*found)["previousCardId"] = previousCardId;
                if (!lifecycle.is_null()) (*found)["lifecycle"] = lifecycle;
                dirty = true;
            } else if (String(*found, "kind") == "direction_failure" &&
                       String(*found, "state") == "acted") {
                const std::string oldStamp = String(Object(*found, "target"), "failureStamp");
                const std::string newStamp = String(Object(candidate, "target"), "failureStamp");
                const json prevDecision = Object(*found, "decision");
                const std::string decidedStamp = String(prevDecision, "failureStamp", oldStamp);
                // 前回の判断時点より新しい失敗が発生した → カードを再オープンして人間が再判断できるようにする
                if (!newStamp.empty() && newStamp != decidedStamp) {
                    json history = Array(*found, "decisionHistory");
                    if (!prevDecision.empty()) {
                        json entry = prevDecision;
                        const json prevOutcome = Object(*found, "outcome");
                        if (!prevOutcome.empty()) entry["outcome"] = prevOutcome;
                        history.push_back(std::move(entry));
                        while (history.size() > 10) history.erase(history.begin());
                    }
                    const std::string createdAt = String(*found, "createdAt", now);
                    *found = candidate;
                    (*found)["createdAt"] = createdAt;
                    (*found)["updatedAt"] = now;
                    (*found)["state"] = "pending";
                    (*found)["lifecycle"] = "pending";
                    (*found)["decision"] = nullptr;
                    (*found)["advice"] = nullptr;
                    (*found)["adviceState"] = "none";
                    (*found).erase("outcome");
                    (*found).erase("handoff");
                    (*found).erase("manual");
                    if (!history.empty()) (*found)["decisionHistory"] = std::move(history);
                    dirty = true;
                    added.push_back(String(*found, "id"));
                }
            }
        }
    }

    while (cards.size() > 200) {
        auto oldestDone = cards.end();
        for (auto it = cards.begin(); it != cards.end(); ++it) {
            const std::string state = String(*it, "state");
            const std::string kind = String(*it, "kind");
            const json outcome = Object(*it, "outcome");
            const bool tracksOutcome = kind == "job_failure" || kind == "bt_escalation_failure" ||
                                       kind == "direction_failure";
            const bool done = String(*it, "lifecycle") == "done" || state == "ignored" ||
                (outcome.is_object() && Bool(outcome, "complete")) ||
                (!tracksOutcome && (state == "acted" || state == "resolved"));
            if (done && (oldestDone == cards.end() ||
                          String(*it, "createdAt") < String(*oldestDone, "createdAt"))) oldestDone = it;
        }
        // Open cards are never discarded to enforce the soft cap. If there are no closed
        // cards to evict, retain the additional open card until one can be safely removed.
        if (oldestDone == cards.end()) break;
        cards.erase(oldestDone);
        dirty = true;
    }
    if (changed) *changed = dirty;
    return added;
}

bool ApplyTriageKindSettings(nlohmann::json& store, nlohmann::json& fresh,
                             const nlohmann::json& config, const std::string& now) {
    const json kinds = Object(config, "triage_kinds");
    auto enabled = [&](const std::string& kind) {
        const auto it = kinds.find(kind);
        if (it == kinds.end() || !it->is_boolean())
            return kind != "resource_wait" && kind != "timing_divergence";
        return it->get<bool>();
    };
    if (fresh.is_array()) {
        fresh.erase(std::remove_if(fresh.begin(), fresh.end(), [&](const json& card) {
            return !enabled(String(card, "kind"));
        }), fresh.end());
    }
    if (!store.is_object() || !store.contains("cards") || !store["cards"].is_array()) return false;
    bool dirty = false;
    for (auto& card : store["cards"]) {
        if (String(card, "state") != "pending" || Bool(card, "persistent") ||
            enabled(String(card, "kind"))) continue;
        card["state"] = "resolved";
        card["resolvedReason"] = "kind_disabled";
        card["updatedAt"] = now;
        dirty = true;
    }
    return dirty;
}

bool CardHasLiveElapsed(const json& card) {
    for (const auto& section : Object(card, "info")) {
        if (!section.is_array()) continue;
        for (const auto& item : section) {
            if (!item.is_object()) continue;
            const std::string k = String(item, "k");
            const json v = InfoValue(item);
            if (!v.is_object()) continue;
            if (k == "waitingSince" && v.contains("at")) return true;
            if (k == "resourceHolder" && v.contains("holderStartedAt")) return true;
        }
    }
    return false;
}

void ApplyLiveElapsed(json& card, std::time_t now) {
    if (!card.is_object() || !card.contains("info") || !card["info"].is_object()) return;
    const std::string kind = String(card, "kind");
    for (auto& section : card["info"]) {
        if (!section.is_array()) continue;
        for (auto& item : section) {
            if (!item.is_object() || !item.contains("v") || !item["v"].is_object()) continue;
            json& v = item["v"];
            const std::string k = String(item, "k");
            if (k == "waitingSince" && v.contains("at")) {
                std::time_t queued = 0;
                if (ParseTime(String(v, "at"), queued))
                    v["elapsedSec"] = std::max<long long>(0, static_cast<long long>(now - queued));
            } else if (k == "resourceHolder" && v.contains("holderStartedAt")) {
                std::time_t started = 0;
                if (ParseTime(String(v, "holderStartedAt"), started))
                    v[kind == "resource_wait" ? "runningSec" : "holderRunningSec"] =
                        std::max<long long>(0, static_cast<long long>(now - started));
            }
        }
    }
}

bool TriageNeedsLlm(const nlohmann::json& card, const std::string& mode,
                    const std::string& llmMode) {
    if (Lower(mode) == "auto") return true;
    if (Lower(llmMode) == "manual" || Lower(llmMode) == "always") return true;
    if (Lower(llmMode) != "uncertain") return false;
    // 単発プロセス失敗・見積もり乖離・リソース待ちは、uncertain モードでは自動で LLM に送らない。
    const std::string kind = String(card, "kind");
    if (kind == "process_failure" || kind == "timing_divergence" || kind == "resource_wait") {
        return false;
    }
    const json info = Object(card, "info");
    // The summary is what the person reads first, so in "uncertain" mode a card without one is
    // worth a single LLM call: the same call also returns the advice. Once it is recorded the
    // card stops being uncertain for this reason.
    if (Array(info, "summary").empty()) return true;
    if (Lower(String(Object(card, "recommendation"), "confidence", "low")) == "low") return true;
    const json flags = Object(card, "flags");
    const json background = Array(info, "background");
    std::string currentClass;
    for (const auto& item : Array(info, "cause")) {
        if (item.is_object() && String(item, "k") == "failureClass") {
            currentClass = String(InfoValue(item), "class");
            break;
        }
        const std::string text = InfoText(item);
        const std::string prefix = "failure class: ";
        if (text.rfind(prefix, 0) == 0) {
            const size_t end = text.find(" (", prefix.size());
            currentClass = text.substr(prefix.size(), end == std::string::npos ? std::string::npos : end - prefix.size());
            break;
        }
    }
    bool timedOut = currentClass == "timeout" || currentClass == "startup_hang" || currentClass == "idle_stall";
    for (const auto& item : Array(info, "reason")) {
        if (item.is_object() && String(item, "k") == "attemptReason") {
            const std::string r = InfoValue(item);
            if (r == "timed_out" || r == "idle_timed_out" || r == "startup_timed_out") timedOut = true;
        }
        const std::string text = InfoText(item);
        if (text == "attempt reason: timed_out" || text == "attempt reason: idle_timed_out" || text == "attempt reason: startup_timed_out") timedOut = true;
    }
    const std::string pattern = String(flags, "timeoutPattern");
    if (timedOut && (pattern == "repeated" || pattern.empty())) return true;
    for (const auto& line : background) {
        if (line.is_object() && String(line, "k") == "attemptHistory") {
            const json history = InfoValue(line);
            if (history.is_array() && history.size() > 1) {
                for (size_t i = 0; i + 1 < history.size(); ++i)
                    if (String(history[i], "class") == currentClass && !currentClass.empty()) return true;
            }
        }
        const std::string value = InfoText(line);
        if (value.rfind("previous attempt classes: ", 0) == 0) {
            const std::string previous = value.substr(26);
            if (!currentClass.empty() && previous.find(currentClass) != std::string::npos) return true;
        }
    }
    return false;
}

std::string TriageAutoChoice(const nlohmann::json& store, const nlohmann::json& card,
                             const std::string& mode, std::string& outBy,
                             std::string& outWhyNot) {
    outBy.clear();
    outWhyNot.clear();
    const std::string normalizedMode = Lower(mode);
    if (normalizedMode != "semi" && normalizedMode != "auto") {
        outWhyNot = "manual mode never executes automatically";
        return "";
    }
    if (String(card, "state") != "pending") { outWhyNot = "card is not pending"; return ""; }
    if (Bool(Object(card, "flags"), "needsHuman")) { outWhyNot = "card requires human judgment"; return ""; }
    const json advice = Object(card, "advice");
    if (String(card, "adviceState") == "failed" || String(advice, "error").size() > 0) {
        outWhyNot = "LLM advice failed"; return "";
    }
    if (!advice.empty() && Lower(String(advice, "confidence")) == "low") {
        outWhyNot = "LLM advice confidence is low"; return "";
    }

    std::string candidateId;
    if (normalizedMode == "semi") {
        const json recommendation = Object(card, "recommendation");
        if (Lower(String(recommendation, "confidence")) != "high") {
            outWhyNot = "Hancho recommendation is not high confidence"; return "";
        }
        candidateId = String(recommendation, "candidateId");
        outBy = "hancho-auto";
    } else {
        if (advice.empty()) { outWhyNot = "LLM advice is not available"; return ""; }
        const std::string confidence = Lower(String(advice, "confidence"));
        if (confidence != "high" && confidence != "medium") {
            outWhyNot = "LLM advice confidence is not high or medium"; return "";
        }
        candidateId = String(advice, "candidateId");
        outBy = "llm-auto";
    }
    const json* candidate = FindCandidate(card, candidateId);
    if (!candidate) { outBy.clear(); outWhyNot = "candidate is not on this card"; return ""; }
    if (!Bool(*candidate, "safe")) { outBy.clear(); outWhyNot = "candidate is not marked safe"; return ""; }
    if (candidateId == "retry" || candidateId == "retry_raise_timeout") {
        const json target = Object(card, "target");
        const json info = Object(card, "info");
        std::string failureClass;
        for (const auto& line : Array(info, "cause")) {
            if (line.is_object() && String(line, "k") == "failureClass") {
                failureClass = String(InfoValue(line), "class");
                break;
            }
            const std::string text = InfoText(line);
            const std::string prefix = "failure class: ";
            if (text.rfind(prefix, 0) == 0) {
                const size_t end = text.find(' ', prefix.size());
                failureClass = text.substr(prefix.size(), end == std::string::npos ? std::string::npos : end - prefix.size());
                break;
            }
        }
        const std::string retryKey = String(target, "jobId").empty()
            ? String(target, "directionId") + "|" + failureClass
            : String(target, "jobId") + "|" + failureClass;
        const json retries = Array(store, "autoRetries");
        for (const auto& retry : retries) {
            if (retry.is_string() && retry.get<std::string>() == retryKey) {
                outBy.clear(); outWhyNot = "the one automatic retry for this job and failure class was already used";
                return "";
            }
        }
    }
    return candidateId;
}

namespace {

// Attach mechanical digests of referenced logs when they exceed the default budget.
// Used ONLY when building LLM packets; stored triage cards and UI keep full logs.
json BuildTriageCardLogDigests(const json& card) {
    json logDigests = json::object();
    std::unordered_set<std::string> seenLogPaths;
    auto tryAddPath = [&](const std::string& path) {
        if (path.empty() || logDigests.size() >= 3 || !seenLogPaths.insert(path).second) return;
        const std::string content = StripAnsiCodes(ReadFileUtf8Wide(Utf8ToWide(path)));
        if (content.size() > kDefaultOutputDigestBudget) {
            OutputDigestOptions opts;
            opts.budgetBytes = kDefaultOutputDigestBudget;
            opts.hintCommand = "hancho-cli logs --id <id> --lines A-B (file: " + path + ")";
            logDigests[path] = BuildOutputDigest(content, opts).text;
        }
    };
    const json info = Object(card, "info");
    for (const auto& item : Array(info, "cause")) {
        if (!item.is_object()) continue;
        const std::string key = String(item, "k", String(item, "type"));
        const json val = item.contains("v") ? item["v"] : item.value("value", json());
        if (key == "logFile" && val.is_string()) {
            tryAddPath(val.get<std::string>());
        } else if ((key == "evidence" || key == "lastOutput") && val.is_object()) {
            tryAddPath(String(val, "file"));
        } else if (key == "failedItems" && val.is_array()) {
            for (const auto& fi : val) if (fi.is_object()) tryAddPath(String(fi, "logFile"));
        }
    }
    for (const auto& item : Array(info, "environment")) {
        if (!item.is_object()) continue;
        if (String(item, "k") == "representativeLog" && item.contains("v") && item["v"].is_string()) {
            tryAddPath(item["v"].get<std::string>());
        }
    }
    return logDigests;
}

} // namespace

std::string BuildTriageAdvicePacket(const nlohmann::json& storedCard, const std::string& language) {
    // Elapsed times are read now, not as they were when the card was stored.
    json card = storedCard;
    ApplyLiveElapsed(card, std::time(nullptr));
    json packet = {{"schema", "hancho.triage-advice/1"},
                   {"language", language.empty() ? "en" : language},
                   {"card", {{"id", String(card, "id")}, {"key", String(card, "key")},
                              {"kind", String(card, "kind")}, {"target", Object(card, "target")},
                              {"info", Object(card, "info")}}},
                   {"candidates", json::array()},
                   {"recommendation", Object(card, "recommendation")}};
    for (const auto& candidate : Array(card, "candidates")) {
        packet["candidates"].push_back({{"id", String(candidate, "id")},
                                        {"label", String(candidate, "label")},
                                        {"effect", String(candidate, "effect")},
                                        {"safe", Bool(candidate, "safe")}});
    }
    json logDigests = BuildTriageCardLogDigests(card);
    if (!logDigests.empty()) {
        packet["logDigests"] = std::move(logDigests);
    }
    std::ostringstream out;
    out << "# Hancho triage advice\n\n"
        << "Read the card information and choose exactly one listed candidate id. Reply with a JSON object matching the required schema.\n\n"
        << "Do not run any command or edit any file. Only read the listed log files if needed. Choose exactly one candidate id, explain why in 2-4 sentences, and state what the human should watch out for. "
        << "Write rationale, caution, infoNeeded and summary in the language given by the \"language\" field (for example ja = Japanese); keep candidateId and confidence exactly as specified.\n\n"
        << "The summary is what the person reads first. Make it self-contained: state what the target was trying to "
           "do, what happened (including the relevant failure detail), the likely cause, and what the person should "
           "decide. Do not merely point at a file path; write the substance into the summary so it can be judged "
           "without opening anything.\n\n"
        << "```json\n" << packet.dump(2) << "\n```\n";
    return out.str();
}

namespace {

long long TriageCardAttempt(const json& card) {
    const std::string key = String(card, "key");
    const size_t hash = key.rfind('#');
    if (hash == std::string::npos) return 0;
    try { return std::stoll(key.substr(hash + 1)); } catch (...) { return 0; }
}

json TriageOutcomeForJob(const json& card, const json& job, const std::string& cardState) {
    const std::string jobId = String(job, "id");
    const long long cardAttempt = TriageCardAttempt(card);
    const json attempts = Array(job, "attempts");
    const long long attemptsCount = static_cast<long long>(attempts.size());
    const long long currentAttempt = attempts.empty()
        ? Number(job, "attempt_count", attemptsCount)
        : Number(attempts.back(), "n", attemptsCount);
    const std::string jobState = String(job, "state");
    if (jobState == "cancelled")
        return {{"state", "cancelled"}, {"detail", "the job was cancelled"}};
    // A person closed the job (taskqueue close): it is finished, so it reports as cancelled.
    if (jobState == "closed")
        return {{"state", "cancelled"}, {"detail", "the job was closed"}};
    // The supervisor took the job over: it is handled, never left in "awaiting decision".
    if (jobState == "takenOver")
        return {{"state", "succeeded"}, {"detail", "the job was taken over by the supervisor"}};
    if (jobState == "running" || jobState == "waiting" || jobState == "pending" || jobState == "blocked")
        return {{"state", "rerunning"}, {"detail", "attempt " + std::to_string(currentAttempt) + " " + jobState}};
    if (currentAttempt <= cardAttempt) {
        if (cardState == "acted")
            return {{"state", "not_rerun"}, {"detail", "no attempt ran after the decision"}};
        return nullptr;
    }
    if (jobState == "succeeded")
        return {{"state", "succeeded"}, {"detail", "attempt " + std::to_string(currentAttempt) + " succeeded"}};
    if (jobState == "failed")
        return {{"state", "failed_again"}, {"detail", "attempt " + std::to_string(currentAttempt) + " failed"},
                {"nextKey", "job:" + jobId + "#" + std::to_string(currentAttempt)}};
    return {{"state", "rerunning"}, {"detail", jobState}};
}

// Jobs downstream of jobId (direct and indirect dependents): the branch its outcome leads to.
json TriageBranch(const std::string& jobId, const TriageJobIndex& index) {
    std::vector<std::string> frontier = {jobId};
    std::unordered_set<std::string> seen = {jobId};
    json list = json::array();
    int succeeded = 0, running = 0, failed = 0, blocked = 0, cancelled = 0;
    while (!frontier.empty()) {
        const std::string current = frontier.back();
        frontier.pop_back();
        const auto dependents = index.dependents.find(current);
        if (dependents == index.dependents.end()) continue;
        for (const json* jobPtr : dependents->second) {
            const json& job = *jobPtr;
            const std::string id = String(job, "id");
            if (id.empty() || seen.count(id)) continue;
            seen.insert(id);
            frontier.push_back(id);
            // A closed job is finished (a person closed it), so it counts as a closed dependent.
            std::string state = String(job, "state");
            if (state == "closed") state = "cancelled";
            if (state == "succeeded") ++succeeded;
            else if (state == "failed") ++failed;
            else if (state == "blocked") ++blocked;
            else if (state == "cancelled") ++cancelled;
            else ++running;  // running, waiting, pending, planned
            json item = {{"id", id}, {"state", state}};
            if (state == "failed") {
                const json attempts = Array(job, "attempts");
                const long long attempt = attempts.empty()
                    ? Number(job, "attempt_count", 0)
                    : Number(attempts.back(), "n", static_cast<long long>(attempts.size()));
                item["key"] = "job:" + id + "#" + std::to_string(attempt);
            }
            list.push_back(std::move(item));
        }
    }
    const int total = static_cast<int>(list.size());
    // Failed dependents are reported here; the manager checks their own cards before closing this branch.
    return {{"total", total}, {"succeeded", succeeded}, {"running", running}, {"failed", failed},
            {"blocked", blocked}, {"cancelled", cancelled}, {"jobs", list},
            {"done", running == 0 && blocked == 0 && failed == 0}};
}

} // namespace

nlohmann::json TriageOutcome(const nlohmann::json& card, const nlohmann::json& jobs,
                             const nlohmann::json& btStates, const nlohmann::json& btFailures) {
    return TriageOutcome(card, BuildTriageJobIndex(jobs), btStates, btFailures);
}

TriageJobIndex BuildTriageJobIndex(const nlohmann::json& jobs) {
    TriageJobIndex index;
    if (!jobs.is_array()) return index;
    for (const auto& job : jobs) {
        if (!job.is_object()) continue;
        const std::string id = String(job, "id");
        if (!id.empty()) index.byId.emplace(id, &job);
    }
    for (const auto& job : jobs) {
        if (!job.is_object() || String(job, "id").empty()) continue;
        std::unordered_set<std::string> targets;
        for (const auto& dep : Array(job, "depends_on")) {
            const std::string depId = dep.is_string() ? dep.get<std::string>() : String(dep, "id");
            if (!depId.empty() && targets.insert(depId).second) index.dependents[depId].push_back(&job);
        }
    }
    return index;
}

nlohmann::json TriageOutcome(const nlohmann::json& card, const TriageJobIndex& index,
                             const nlohmann::json& btStates, const nlohmann::json& btFailures) {
    const json target = Object(card, "target");
    const std::string jobId = String(target, "jobId");
    const std::string kind = String(card, "kind");
    const std::string state = String(card, "state");
    const json handoff = Object(card, "handoff");
    const json manual = Object(card, "manual");
    // Only follow what someone acted on: a decision other than ignore, a natural resolution, or a card
    // being handled (batch supervisor or by hand) that has not been decided yet.
    if (state == "ignored") return nullptr;
    if (state == "pending" && handoff.empty() && manual.empty()) return nullptr;

    // BT escalation: the tree is the lifecycle.
    if (kind == "bt_escalation_failure") {
        const std::string btId = String(target, "btId");
        const std::string treeState = btStates.is_object() ? String(btStates, btId.c_str()) : std::string();
        json out = {{"bt", {{"id", btId}, {"state", treeState}}}};
        if (treeState.empty()) { out["state"] = "gone"; out["detail"] = "the behavior tree no longer exists"; out["complete"] = true; }
        else if (treeState == "succeeded") { out["state"] = "succeeded"; out["detail"] = "tree succeeded"; out["complete"] = true; }
        else if (treeState == "cancelled") { out["state"] = "cancelled"; out["detail"] = "tree cancelled"; out["complete"] = true; }
        else if (treeState == "failed") {
            if (state != "acted") return nullptr;
            // The same escalation failing under a newer run means a retry ran and failed again: the
            // successor card (keyed by that run) carries on. Otherwise nothing ran after the decision.
            const std::string nodeId = String(target, "nodeId");
            const std::string currentRun = CurrentEscalationRun(btFailures, btId, nodeId);
            if (!currentRun.empty() && currentRun != String(target, "startedAt")) {
                out["state"] = "failed_again";
                out["detail"] = "the escalation failed again";
                out["nextKey"] = EscalationKey(btId, nodeId, currentRun);
            } else {
                out["state"] = "not_rerun";
                out["detail"] = "tree failed";
            }
            out["complete"] = false;
        } else { out["state"] = "rerunning"; out["detail"] = "tree " + treeState; out["complete"] = false; }
        return out;
    }

    if (kind == "direction_failure") {
        const std::string dirId = String(target, "directionId");
        if (dirId.empty()) return nullptr;
        const std::string dirKind = String(target, "directionKind");
        json out = {{"direction", {{"id", dirId}, {"kind", dirKind}}}};
        const std::string decidedAt = String(Object(card, "decision"), "at");
        auto failedAgainSinceDecision = [&]() {
            if (decidedAt.empty()) return false;
            for (const auto& tracked : Array(target, "failedJobIds")) {
                const std::string id = tracked.is_string() ? tracked.get<std::string>() : std::string();
                if (id.empty()) continue;
                const auto hit = index.byId.find(id);
                if (hit == index.byId.end()) continue;
                const json& candidate = *hit->second;
                const std::string endAt = String(LastAttempt(candidate), "end",
                                                 String(candidate, "updated_at"));
                if (!endAt.empty() && endAt > decidedAt) return true;
            }
            return false;
        };
        if (!String(target, "btId").empty()) {
            const std::string btId = String(target, "btId");
            const std::string treeState = btStates.is_object() ? String(btStates, btId.c_str()) : std::string();
            out["bt"] = {{"id", btId}, {"state", treeState}};
            if (treeState.empty()) {
                out["state"] = "gone"; out["detail"] = "the behavior tree no longer exists";
                out["complete"] = true;
            } else if (treeState == "succeeded" || treeState == "cancelled") {
                out["state"] = treeState; out["detail"] = "tree " + treeState; out["complete"] = true;
            } else if (treeState == "failed") {
                if (state != "acted") return nullptr;
                if (failedAgainSinceDecision()) {
                    out["state"] = "failed_again";
                    out["detail"] = "the direction failed again";
                } else {
                    out["state"] = "not_rerun";
                    out["detail"] = "no rerun ran after the decision";
                }
                out["complete"] = false;
            } else {
                out["state"] = "rerunning"; out["detail"] = "tree " + treeState; out["complete"] = false;
            }
            out["direction"]["state"] = treeState;
            return out;
        }
        int failed = 0, running = 0, done = 0;
        for (const auto& tracked : Array(target, "failedJobIds")) {
            const std::string id = tracked.is_string() ? tracked.get<std::string>() : std::string();
            if (id.empty()) continue;
            const auto hit = index.byId.find(id);
            if (hit == index.byId.end()) { ++done; continue; }
            const json& trackedJob = *hit->second;
            const std::string js = String(trackedJob, "state");
            if (js == "failed") ++failed;
            else if (IsFinishedJobState(js)) ++done;
            else ++running;
        }
        out["direction"]["state"] = failed > 0 ? "failed" : running > 0 ? "running" : "succeeded";
        if (failed > 0) {
            if (state != "acted") return nullptr;
            if (failedAgainSinceDecision()) {
                out["state"] = "failed_again";
                out["detail"] = "the direction failed again";
            } else {
                out["state"] = "not_rerun";
                out["detail"] = "no rerun ran after the decision";
            }
            out["complete"] = false;
        } else if (running > 0) {
            out["state"] = "rerunning"; out["detail"] = "failed jobs are running again";
            out["complete"] = false;
        } else {
            out["state"] = "succeeded"; out["detail"] = "all failed jobs finished";
            out["complete"] = true;
        }
        json branch = {{"total", failed + running + done}, {"failed", failed}, {"running", running},
                       {"succeeded", done}, {"jobs", json::array()}, {"done", failed == 0 && running == 0}};
        out["branch"] = std::move(branch);
        return out;
    }

    if (jobId.empty() || kind != "job_failure") return nullptr;
    json job;
    if (const auto hit = index.byId.find(jobId); hit != index.byId.end()) job = *hit->second;
    if (!job.is_object() || job.empty())
        return {{"state", "gone"}, {"detail", "the job no longer exists"}, {"complete", true}};
    json out = TriageOutcomeForJob(card, job, state);
    if (out.is_null()) return out;
    const json branch = TriageBranch(jobId, index);
    if (branch["total"].get<int>() > 0) out["branch"] = branch;
    const json bt = Object(job, "bt");
    if (!bt.empty()) {
        const std::string btId = String(bt, "id");
        out["bt"] = {{"id", btId}, {"state", btStates.is_object() ? String(btStates, btId.c_str()) : std::string()}};
    }
    const std::string outState = String(out, "state");
    const bool terminal = outState == "succeeded" || outState == "cancelled" || outState == "gone";
    // The tree the job belongs to must have finished too (succeeded, cancelled or removed). A tree
    // that is still running, waiting for an answer, paused or failed keeps the card open.
    const std::string btState = out.contains("bt") ? String(out["bt"], "state") : std::string();
    const bool treeFinished = btState.empty() || btState == "succeeded" || btState == "cancelled";
    out["complete"] = terminal && branch["done"].get<bool>() && treeFinished;
    return out;
}

std::string BuildTriageHandoffInstructions(const nlohmann::json& cards, const std::string& cli,
                                           const std::string& language, bool interactive) {
    json list = json::array();
    for (const auto& storedCard : cards.is_array() ? cards : json::array()) {
        // Elapsed times are read now, not as they were when the card was stored.
        json card = storedCard;
        ApplyLiveElapsed(card, std::time(nullptr));
        json candidates = json::array();
        for (const auto& candidate : Array(card, "candidates")) {
            candidates.push_back({{"id", String(candidate, "id")}, {"label", String(candidate, "label")},
                                  {"effect", String(candidate, "effect")}});
        }
        json cardEntry = {{"id", String(card, "id")}, {"kind", String(card, "kind")},
                          {"target", Object(card, "target")}, {"info", Object(card, "info")},
                          {"candidates", std::move(candidates)},
                          {"recommendation", Object(card, "recommendation")},
                          {"llmAdvice", card.contains("advice") ? card["advice"] : json(nullptr)}};
        json logDigests = BuildTriageCardLogDigests(card);
        if (!logDigests.empty()) {
            cardEntry["logDigests"] = std::move(logDigests);
        }
        list.push_back(std::move(cardEntry));
    }
    std::ostringstream out;
    out << "# Hancho triage hand-off\n\n";
    if (interactive) {
        out << "You are helping a person handle the Hancho triage card(s) below, in a conversation. Explain what "
               "you find, propose the candidate you would choose, and act once the person agrees.\n\n";
    } else {
        out << "You are the supervisor. A person handed you the pending triage cards below. Work through every "
               "card, then exit. You run non-interactively: nobody will answer questions.\n\n";
    }
    out
        << "For each card:\n"
        << "1. Read its information (summary, intent, cause, background, environment, conditions, reason). Read the listed log "
           "files when you need more detail. `" << cli << " triage show <id>` prints the current card and "
           "`" << cli << " taskqueue why <jobId>` the failure diagnosis.\n"
        << "2. Choose exactly one candidate id from that card.\n"
        << "3. If the job's command, configuration or source has to change first (candidate `fix_spec`), make the "
           "smallest fix in the job's working directory, then choose the candidate that reruns it (usually `retry` "
           "or `retry_raise_timeout`). For a tiny one-file edit (a literal replacement), use `" << cli
        << " quickfix --file <path> --find <text> --replace <text> [--check <regex>]` or the MCP `quickfix` tool "
           "instead of starting a coding agent: it runs as a short task-queue job and verifies the edit. Do not "
           "change the model or provider; if that seems necessary, leave the card pending for a person.\n"
        << "4. Record the decision with `" << cli << " triage decide <id> <candidateId> --reason \"<one or two "
           "sentences>\"` (add `--multiplier <1.5-4>` for retry_raise_timeout). The decide command performs the "
           "action (retry, cancel, ...); do not run it a second way.\n"
        << "5. `ignore` and `cancel` need a clear reason. If you cannot decide a card safely, leave it pending and "
           "say why in your final message.\n\n"
        << "Do not start unrelated work, do not commit, and do not change files outside what a fix needs. Write the "
           "reasons and notes in the language \"" << (language.empty() ? "en" : language) << "\" (ja = Japanese).\n\n";
    if (!interactive) {
        out << "Before you exit, write a JSON object to the file named by the PC_TRIAGE_RESULT_FILE environment "
               "variable, one entry per card, so the person sees what happened on each card:\n"
            << "```json\n{\"cards\": [{\"id\": \"<card id>\", \"outcome\": \"decided\" | \"left_pending\", "
               "\"note\": \"<what you did, or why you left it pending and what the person should decide>\"}]}\n```\n\n";
    }
    out
        << "```json\n" << list.dump(2) << "\n```\n";
    return out.str();
}

const char* TriageAdviceOutputSchema() {
    return R"({"type":"object","required":["candidateId","confidence","rationale"],"properties":{"summary":{"type":"string"},"candidateId":{"type":"string"},"confidence":{"type":"string"},"rationale":{"type":"string"},"caution":{"type":"string"},"infoNeeded":{"type":"string"}}})";
}

bool ParseTriageAdvice(const std::string& resultJson, const nlohmann::json& card,
                       nlohmann::json& outAdvice, std::string& err) {
    err.clear();
    if (!ValidateOutput(resultJson, TriageAdviceOutputSchema(), err)) return false;
    json parsed = json::parse(resultJson, nullptr, false);
    if (!parsed.is_object()) { err = "LLM result is not a JSON object"; return false; }
    const std::string candidateId = String(parsed, "candidateId");
    if (!FindCandidate(card, candidateId)) { err = "candidateId is not present on this card"; return false; }
    const std::string confidence = Lower(String(parsed, "confidence"));
    if (confidence != "high" && confidence != "medium" && confidence != "low") {
        err = "confidence must be high, medium, or low"; return false;
    }
    // summary is only a display label, so a reply without it still counts: use the rationale instead.
    std::string summary = String(parsed, "summary");
    const std::string rationale = String(parsed, "rationale");
    if (summary.empty() && rationale.size() > 120) {
        size_t cut = 120;  // do not split a UTF-8 sequence
        while (cut > 0 && (static_cast<unsigned char>(rationale[cut]) & 0xC0) == 0x80) --cut;
        summary = rationale.substr(0, cut);
    } else if (summary.empty()) {
        summary = rationale;
    }
    outAdvice = {{"source", "llm"}, {"summary", summary},
                 {"candidateId", candidateId}, {"confidence", confidence},
                 {"rationale", rationale}, {"caution", String(parsed, "caution")},
                 {"infoNeeded", String(parsed, "infoNeeded")}, {"jobId", ""}, {"at", ""}};
    return true;
}

} // namespace pc
