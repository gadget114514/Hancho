#pragma once

// Stall check (doc/bt-spec.md, "stalled"). Hancho decides from its own saved state whether a
// running tree is moving. The decision is pure: the caller passes the tree view, the queue jobs
// it needs and the current time, so tests need no real waiting.

#include "taskqueue.h"

#include <cstdint>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace pc {

// Stuck work is handled once it has been stuck this long.
inline constexpr int64_t kStalledAfterMs = 60000;
// While a tree runs, its progress is looked at this often (the timer does not otherwise wake).
inline constexpr int64_t kStallCheckIntervalMs = 1000;
// Failure class delivered to the tree for stuck work (BehaviorTree::FailStalled).
inline constexpr const char* kStalledFailureClass = "stalled";
// When the tracker has not seen a stuck tree for this long (the computer slept, the core was
// busy), the wait starts again from the next observation.
inline constexpr int64_t kStallObserveGapMs = 10000;

enum class BtProgressKind {
    Progressing,      // a job runs, a timer is set, or an engine wait will wake it
    Waiting,          // a job waits for a job or lock that is really progressing
    StoppedOnPurpose, // a person paused the queue, the tree or the job at the end of the chain
    Stuck,            // none of the above: Hancho handles it once after kStalledAfterMs
    // The queue has ended a job that the tree still lists: its real outcome is delivered to the tree,
    // not judged as stuck. Timed like a stop; delivered once it has lasted kStalledAfterMs.
    Undelivered,
};

// What the tree shows now (copied from BtManager's entry, which holds the saved state).
struct BtStallTree {
    std::string id;
    std::string state;               // BehaviorTree::State()
    std::string updatedAt;           // when the tree last changed (text)
    std::string queueName;
    TaskQueueStallQueue queue;       // the tree's own queue
    int64_t nextWakeMs = 0;          // BehaviorTree::StallWakeMs(): real scheduled work only, 0 = none
    bool waitingForEngine = false;   // BehaviorTree::HasWaitingForEngine()
    std::vector<std::string> jobIds; // jobs the tree launched and has not finished
    std::string taskWaitReason;      // a `task` node waits for a task that can still move ("" = none)
    std::string taskIdleReason;      // a `task` node waits for a task that nothing can start ("" = none)
};

struct BtStallVerdict {
    BtProgressKind kind = BtProgressKind::Progressing;
    std::string reason;          // the first cause, in words
    std::string jobId;           // Stuck: the tree's own job to cancel and fail ("" when the tree has none)
    std::string stoppedBy;       // StoppedOnPurpose: who ("bt:<btId>", "user")
    int64_t stoppedSinceMs = 0;  // StoppedOnPurpose: when, epoch ms (0 = unknown)
    std::string stoppedSinceText; // StoppedOnPurpose: when, as saved text (used when no ms is known)
};

namespace bt_stall_detail {

inline bool IsTerminalJobState(const std::string& s) {
    return s == "succeeded" || s == "failed" || s == "cancelled" || s == "closed" || s == "takenOver";
}

inline BtStallVerdict Make(BtProgressKind kind, const std::string& reason) {
    BtStallVerdict v;
    v.kind = kind;
    v.reason = reason;
    return v;
}

// Verdict for one job, following its dependencies, its lock holder and the job it stands behind
// in the queue (first cause wins).
inline BtStallVerdict ClassifyJob(const std::string& jobId,
                                  const std::map<std::string, TaskQueueStallJob>& jobs,
                                  int64_t nowMs, std::set<std::string>& seen) {
    auto it = jobs.find(jobId);
    if (it == jobs.end() || !it->second.found) {
        return Make(BtProgressKind::Stuck, "job " + jobId + " is not in any queue");
    }
    if (!seen.insert(jobId).second) {
        return Make(BtProgressKind::Stuck, "job " + jobId + " waits for itself");
    }
    // `seen` holds the current path only, so a shared dependency is not a loop.
    struct PathGuard {
        std::set<std::string>& path;
        std::string id;
        ~PathGuard() { path.erase(id); }
    } guard{seen, jobId};
    const TaskQueueStallJob& j = it->second;
    if (IsTerminalJobState(j.state)) {
        return Make(BtProgressKind::Stuck, "job " + jobId + " already ended as " + j.state);
    }
    if (j.state == "running") {
        return Make(BtProgressKind::Progressing, "job " + jobId + " is running");
    }
    if (j.queue.paused) {
        BtStallVerdict v = Make(BtProgressKind::StoppedOnPurpose,
                                "queue " + j.taskqueue + " is paused (job " + jobId + " waits)");
        v.stoppedBy = j.queue.pausedBy.empty() ? std::string("user") : j.queue.pausedBy;
        v.stoppedSinceMs = j.queue.pausedAtMs;
        return v;
    }
    if (j.jobPaused) {
        BtStallVerdict v = Make(BtProgressKind::StoppedOnPurpose, "job " + jobId + " is paused");
        v.stoppedBy = "user";
        v.stoppedSinceText = j.updatedAt;
        return v;
    }
    if (j.state == "waitingForPermit") {
        return Make(BtProgressKind::Waiting, "job " + jobId + " waits for a permit");
    }
    if (j.state == "waitingForUser") {
        return Make(BtProgressKind::Waiting, "job " + jobId + " waits for a person");
    }
    for (const auto& dep : j.dependsOn) {
        if (dep.satisfied) continue;
        BtStallVerdict sub = ClassifyJob(dep.id, jobs, nowMs, seen);
        if (sub.kind == BtProgressKind::Progressing) {
            return Make(BtProgressKind::Waiting, "job " + jobId + " waits for job " + dep.id);
        }
        return sub;  // the deeper cause (waiting, stopped or stuck) is the first cause
    }
    if (!j.blockedBy.empty()) {
        BtStallVerdict sub = ClassifyJob(j.blockedBy, jobs, nowMs, seen);
        if (sub.kind == BtProgressKind::Progressing) {
            return Make(BtProgressKind::Waiting,
                        "job " + jobId + " waits for a lock held by job " + j.blockedBy);
        }
        return sub;
    }
    if (!j.holdReason.empty()) {
        return Make(BtProgressKind::Progressing, "job " + jobId + " waits for an engine: " + j.holdReason);
    }
    if (j.retryScheduled) {
        return Make(BtProgressKind::Progressing, "job " + jobId + " is scheduled to retry");
    }
    if (!j.waitsForJobId.empty()) {
        // The scheduler held it back behind a running job or an earlier waiter: that job's chain
        // decides, the same as a dependency.
        BtStallVerdict sub = ClassifyJob(j.waitsForJobId, jobs, nowMs, seen);
        if (sub.kind == BtProgressKind::Progressing) {
            return Make(BtProgressKind::Waiting,
                        "job " + jobId + " waits: " + (j.waitCause.empty() ? std::string("capacity") : j.waitCause) +
                            " (job " + j.waitsForJobId + ")");
        }
        return sub;
    }
    return Make(BtProgressKind::Stuck,
                "job " + jobId + " is " + (j.state.empty() ? std::string("not started") : j.state) +
                    " with no dependency, lock, hold, schedule or queue reason");
}

}  // namespace bt_stall_detail

// The one decision. Running tree: any progressing sign wins; otherwise a paused queue of the tree
// stops it on purpose; otherwise the first stuck job, then the first waiting job, then the first
// stopped job. A tree with no job, no timer and no engine wait is stuck unless its queue is paused.
inline BtStallVerdict ClassifyBtProgress(const BtStallTree& tree,
                                         const std::map<std::string, TaskQueueStallJob>& jobs,
                                         int64_t nowMs) {
    using bt_stall_detail::Make;
    if (tree.state == "paused") {
        BtStallVerdict v = Make(BtProgressKind::StoppedOnPurpose, "tree " + tree.id + " is paused");
        v.stoppedBy = tree.queue.paused && !tree.queue.pausedBy.empty() ? tree.queue.pausedBy : "user";
        v.stoppedSinceMs = tree.queue.paused ? tree.queue.pausedAtMs : 0;
        v.stoppedSinceText = tree.updatedAt;
        return v;
    }
    if (tree.state != "running") {
        return Make(BtProgressKind::Progressing, "tree " + tree.id + " is not running");
    }
    if (tree.nextWakeMs > nowMs) {
        return Make(BtProgressKind::Progressing, "a node of tree " + tree.id + " has a timer");
    }
    if (tree.waitingForEngine) {
        return Make(BtProgressKind::Progressing, "tree " + tree.id + " waits for an engine");
    }

    BtStallVerdict firstStuck, firstWaiting, firstStopped, firstUndelivered;
    bool haveStuck = false, haveWaiting = false, haveStopped = false, haveUndelivered = false;
    if (!tree.taskWaitReason.empty()) {
        firstWaiting = Make(BtProgressKind::Waiting, tree.taskWaitReason);
        haveWaiting = true;
    }
    for (const std::string& jobId : tree.jobIds) {
        // The queue already ended this job, but the tree still lists it: the outcome is what is
        // missing, not progress. It is delivered after kStalledAfterMs (BtManager), never judged stuck.
        auto qj = jobs.find(jobId);
        if (qj != jobs.end() && qj->second.found && bt_stall_detail::IsTerminalJobState(qj->second.state)) {
            if (!haveUndelivered) {
                firstUndelivered = Make(BtProgressKind::Undelivered,
                                        "job " + jobId + " ended as " + qj->second.state +
                                            ", but its outcome is not delivered to tree " + tree.id);
                firstUndelivered.jobId = jobId;
                haveUndelivered = true;
            }
            continue;
        }
        std::set<std::string> seen;
        BtStallVerdict jv = bt_stall_detail::ClassifyJob(jobId, jobs, nowMs, seen);
        switch (jv.kind) {
            case BtProgressKind::Progressing:
                return jv;
            case BtProgressKind::Stuck:
                if (!haveStuck) { firstStuck = jv; firstStuck.jobId = jobId; haveStuck = true; }
                break;
            case BtProgressKind::Waiting:
                if (!haveWaiting) { firstWaiting = jv; haveWaiting = true; }
                break;
            case BtProgressKind::StoppedOnPurpose:
                if (!haveStopped) { firstStopped = jv; haveStopped = true; }
                break;
            case BtProgressKind::Undelivered:
                break;  // ClassifyJob never returns it
        }
    }
    // Delivering a finished outcome starts nothing new, so it comes before the paused-queue rule.
    if (haveUndelivered) return firstUndelivered;
    // A paused queue of this tree explains every job that does not run: nothing new starts there,
    // so the tree is stopped on purpose, whatever the jobs look like. Never escalated.
    if (tree.queue.paused) {
        BtStallVerdict v = Make(BtProgressKind::StoppedOnPurpose,
                                "queue " + tree.queueName + " is paused (tree " + tree.id + ")");
        v.stoppedBy = tree.queue.pausedBy.empty() ? std::string("user") : tree.queue.pausedBy;
        v.stoppedSinceMs = tree.queue.pausedAtMs;
        return v;
    }
    if (haveStuck) return firstStuck;
    if (haveWaiting) return firstWaiting;
    if (haveStopped) return firstStopped;
    if (!tree.taskIdleReason.empty()) return Make(BtProgressKind::Stuck, tree.taskIdleReason);

    return Make(BtProgressKind::Stuck,
                "tree " + tree.id + " is running, but no job runs and no timer or engine wait is set");
}

// Once-per-stop escalation. Observe() is called with each verdict; it returns true exactly once
// per stuck stop, when the stop has lasted `afterMs` (kStalledAfterMs by default). Any other
// verdict closes the stop. A stop starts again when the tracker has not seen the tree for more
// than kStallObserveGapMs (the computer slept), or when the stuck reason or the stuck job changes.
// The state lives in memory only, so a core restart starts the wait again.
class BtStallTracker {
public:
    bool Observe(const std::string& btId, const BtStallVerdict& verdict, int64_t nowMs,
                 int64_t afterMs = kStalledAfterMs) {
        // Stuck work and an undelivered outcome are timed the same way; anything else closes the stop.
        if (verdict.kind != BtProgressKind::Stuck && verdict.kind != BtProgressKind::Undelivered) {
            entries_.erase(btId);
            return false;
        }
        auto it = entries_.find(btId);
        const bool fresh = it == entries_.end() || nowMs < it->second.lastSeenMs ||
                           nowMs - it->second.lastSeenMs > kStallObserveGapMs ||
                           it->second.reason != verdict.reason || it->second.jobId != verdict.jobId;
        if (fresh) {
            entries_[btId] = Entry{nowMs, nowMs, false, verdict.reason, verdict.jobId};
        } else {
            it->second.lastSeenMs = nowMs;
        }
        Entry& e = entries_[btId];
        if (e.handled) return false;
        if (nowMs - e.firstSeenMs < afterMs) return false;
        e.handled = true;
        return true;
    }

    // Forgets trees that were not observed in this round (finished or no longer running).
    void Retain(const std::set<std::string>& observed) {
        for (auto it = entries_.begin(); it != entries_.end();) {
            it = observed.count(it->first) ? std::next(it) : entries_.erase(it);
        }
    }

    int64_t FirstSeenMs(const std::string& btId) const {
        auto it = entries_.find(btId);
        return it == entries_.end() ? 0 : it->second.firstSeenMs;
    }
    bool Handled(const std::string& btId) const {
        auto it = entries_.find(btId);
        return it != entries_.end() && it->second.handled;
    }
    size_t Size() const { return entries_.size(); }

private:
    struct Entry {
        int64_t firstSeenMs = 0;
        int64_t lastSeenMs = 0;
        bool handled = false;
        std::string reason;
        std::string jobId;
    };
    std::map<std::string, Entry> entries_;
};

}  // namespace pc
