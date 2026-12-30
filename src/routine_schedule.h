#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "nlohmann/json.hpp"

namespace pc {

// One periodic start of a saved routine. A schedule belongs to a definition file, so a project
// routine and a data routine with the same name have separate schedules.
struct RoutineSchedule {
    std::string name;
    std::string cwd;            // absolute project root used to resolve and run the routine
    std::string path;           // definition file (the key, compared case-insensitively)
    bool enabled = true;
    std::string mode = "daily"; // "interval", "daily" or "weekly"
    int everyMinutes = 60;      // interval
    int minuteOfDay = 9 * 60;   // daily / weekly, local time
    int days = 0;               // weekly: bit 0 = Sunday ... bit 6 = Saturday
    bool catchUp = false;       // run once when the start time passed while Core or the PC was off

    // Wall-clock epoch seconds, so the due time keeps its meaning across restarts and sleep.
    int64_t nextRunAt = 0;
    std::string taskId;         // all runs of one schedule are directions of one task
    std::string lastFiredAt;
    std::string lastResult;     // "started", "skipped" (previous run active), "missed" or "error"
    std::string lastError;
    std::string lastRunId;
    std::string lastRunState;

    nlohmann::json ToJson() const;
    static bool FromJson(const nlohmann::json& j, RoutineSchedule& out);
};

// The first start strictly after `now` (epoch seconds). 0 when the schedule can never start.
int64_t ComputeNextRoutineStart(const RoutineSchedule& s, int64_t now);

class RoutineScheduler {
public:
    // Starts a routine without waiting. Returns the routine_run response.
    using RunFn = std::function<nlohmann::json(const std::string& name, const std::string& cwd,
                                               const std::string& taskId)>;
    // Returns the routine's newest run record with its live state, or null when it never ran.
    using LastRunFn = std::function<nlohmann::json(const std::string& name, const std::string& cwd)>;

    RoutineScheduler(RunFn run, LastRunFn lastRun);
    ~RoutineScheduler();

    void Start();
    void Stop();

    // Creates or updates a schedule. Fields missing from `req` keep their current value.
    nlohmann::json Set(const nlohmann::json& req, const std::string& cwd);
    nlohmann::json Remove(const std::string& name, const std::string& cwd);
    nlohmann::json List();

    // Starts what is due at `now` (epoch seconds). Called by the thread; public for tests.
    void Tick(int64_t now);

    static bool IsFinalRunState(const std::string& state);

private:
    void Loop();
    void LoadLocked();
    bool SaveLocked();
    RoutineSchedule* FindLocked(const std::string& path);

    RunFn run_;
    LastRunFn lastRun_;
    std::mutex mutex_;      // schedules_, never held while a callback runs
    std::mutex tickMutex_;  // one Tick at a time
    std::vector<RoutineSchedule> schedules_;
    bool loaded_ = false;
    std::mutex waitMutex_;
    std::condition_variable waitCv_;
    bool stop_ = true;
    std::thread thread_;
};

} // namespace pc
