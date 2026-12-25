// Checks the rules in doc/core-invariants.md (R1..R11) against the real managers.
//
// The step commands write what really happened to truth.txt, so the rules compare Hancho's
// view with the facts instead of comparing one Hancho view with another.

#include "bt_integration_smoke_common.h"

#include <algorithm>
#include <fstream>
#include <functional>
#include <map>
#include <random>
#include <set>
#include <sstream>
#include <vector>

using namespace bt_int_test;

namespace {

int64_t NowMs() { return static_cast<int64_t>(GetTickCount64()); }

struct CardCtx {
    std::string number;
    std::string dirId;
    std::string btId;
    std::wstring cwd;
    bool closedByHand = false;
    bool paused = false;       // the last pause/unpause that returned ok
    int startsAtPause = 0;     // starts seen shortly after the pause
    int64_t pausedAt = 0;
    int64_t effectSince = 0;   // R5: a retry/resume returned ok at this time
    int effectStarts = 0;
    std::string effectOp;
    int64_t endedSince = 0;    // R4: the card has been shown as ended since this time
    int linesAtEnd = -1;       // R4: lines in truth.txt shortly after the end
};

bool IsTerminal(const std::string& s) {
    return s == "succeeded" || s == "failed" || s == "cancelled" || s == "closed";
}

class World {
public:
    World(const std::wstring& root, const std::string& name) : name_(name), root_(root) {
        CreateDirectoryW(root_.c_str(), nullptr);
        SetDataDirectoryOverride(root_);
        const std::wstring bat = root_ + L"\\step.bat";
        WriteFileAtomicWide(bat,
            "@echo off\r\n"
            "echo start %1 >>truth.txt\r\n"
            // The step and its children hold this file open, so a second copy of the same step
            // cannot open it while the first one is alive.
            "set RC=\r\n"
            "9>run_%1.lock (call :main %1)\r\n"
            "if not defined RC echo %1 >>twice.txt\r\n"
            "if not defined RC exit /b 1\r\n"
            "exit /b %RC%\r\n"
            ":main\r\n"
            "set P=ok\r\n"
            "if exist plan_%1.txt set /p P=<plan_%1.txt\r\n"
            "if \"%P%\"==\"slow\" ping -n 3 127.0.0.1 >nul\r\n"
            "if \"%P%\"==\"late\" ping -n 6 127.0.0.1 >nul\r\n"
            "if \"%P%\"==\"hang\" ping -n 60 127.0.0.1 >nul\r\n"
            "if \"%P%\"==\"fail\" goto bad\r\n"
            "echo ok %1 >>truth.txt\r\n"
            "echo step %1 done\r\n"
            "set RC=0\r\n"
            "exit /b 0\r\n"
            ":bad\r\n"
            "echo fail %1 >>truth.txt\r\n"
            "echo step %1 failed\r\n"
            "set RC=1\r\n"
            "exit /b 0\r\n");
        step_ = QuoteCommandArg(WideToUtf8(bat));
        const json engines = {
            {"default", "test-worker"},
            {"engines", {{"test-worker", {
                {"command", step_ + " impl --model {model} --prompt {prompt}"},
                {"models", json::array({"test-m1"})},
                {"defaultModel", "test-m1"}}}}}};
        WriteFileAtomicWide(root_ + L"\\engines.json", engines.dump(2));
        h_ = std::make_unique<TestHarness>();
    }

    ~World() {
        for (auto& c : cards_) h_->btm->Cancel(c.btId);
        h_.reset();
    }

    void Setup() {
        std::string err;
        const json t = json::parse(h_->tqm.TaskCreate("Invariants " + name_, "check", "", "", err,
                                                      json{{"escalateFallback", {{"afterSec", 300}}}}.dump()),
                                   nullptr, false);
        taskId_ = t.value("id", std::string());
        AddCard("a", {});
        AddCard("b", {"a"});
        if (taskId_.empty() || cards_[0].dirId.empty() || cards_[1].dirId.empty())
            Violation("SETUP", "could not create the task and cards: " + err);
    }

    void Plan(int card, const std::string& step, const std::string& what) {
        Log("plan " + cards_[card].number + "." + step + "=" + what);
        WriteFileAtomicWide(cards_[card].cwd + L"\\plan_" + Utf8ToWide(step) + L".txt", what + "\r\n");
    }

    // Shortens one step's limit, as a supervisor does with `bt update`.
    void Limit(int card, const std::string& step, int sec) {
        const bool ok = Ok(h_->btm->Update(cards_[card].btId, step, json{{"timeoutSec", sec}}.dump()));
        Log("limit " + cards_[card].number + "." + step + "=" + std::to_string(sec) + (ok ? "" : " (refused)"));
    }

    void Run(int card) {
        ForgetEnd(cards_[card]);
        const std::string r = h_->btm->CardRun(taskId_, cards_[card].number, false, 1, false);
        Log("run " + cards_[card].number + Result(r));
    }

    void Pause(int card, bool on) {
        CardCtx& c = cards_[card];
        NoteFirstDone();
        ForgetEnd(c);
        const std::string r = h_->btm->Pause(c.btId, on);
        Log(std::string(on ? "pause " : "unpause ") + c.number + Result(r));
        if (!Ok(r)) return;
        c.paused = on;
        c.pausedAt = NowMs();
        c.startsAtPause = -1;
        if (on) c.effectSince = 0;
        else Expect(c, "unpause");
    }

    void Retry(int card, const std::string& from) {
        CardCtx& c = cards_[card];
        NoteFirstDone();
        ForgetEnd(c);
        const std::string r = h_->btm->Retry(c.btId, from);
        Log("retry " + c.number + " from " + from + Result(r));
        if (!Ok(r)) return;
        c.paused = false;
        Expect(c, "retry");
    }

    void PauseQueue(int card, bool on) {
        std::string err;
        const std::string q = QueueName(cards_[card]);
        const std::string r = q.empty() ? "" : h_->tqm.TaskQueuePause(q, on, err);
        Log(std::string(on ? "queue-pause " : "queue-resume ") + cards_[card].number + Result(r));
    }

    void Cancel(int card) {
        NoteFirstDone();
        const std::string r = h_->btm->Cancel(cards_[card].btId);
        Log("cancel " + cards_[card].number + Result(r));
        if (Ok(r)) { cards_[card].paused = false; cards_[card].effectSince = 0; }
    }

    // `direction close`: the IPC server only calls DirectionClose, so this does the same.
    void Close(int card) {
        std::string err;
        const std::string r = h_->tqm.DirectionClose(cards_[card].dirId, "succeeded", "checked by hand", err,
                                                     nullptr, taskId_);
        Log("close " + cards_[card].number + Result(r));
        if (Ok(r)) { cards_[card].closedByHand = true; firstDone_ = firstDone_ || card == 0; }
    }

    void Restart() {
        std::vector<std::string> before;
        for (auto& c : cards_) before.push_back(CardState(c));
        Log("restart");
        h_.reset();
        h_ = std::make_unique<TestHarness>();
        for (size_t i = 0; i < cards_.size(); ++i) {
            const std::string after = CardState(cards_[i]);
            if ((before[i] == "paused" || IsTerminal(before[i])) && after != before[i])
                Violation("R8", "card " + cards_[i].number + " was " + before[i] + ", is " + after +
                                    " after the restart");
            // A job lost with the core is not a step the pause let through.
            cards_[i].startsAtPause = -1;
            cards_[i].pausedAt = NowMs();
            cards_[i].effectSince = 0;
        }
        since_.clear();
    }

    // Lets time pass while every rule is checked. Stops at the first violation.
    void Watch(int ms) {
        const int64_t end = NowMs() + ms;
        while (NowMs() < end && !failed_) {
            CheckRules();
            Sleep(200);
        }
    }

    // Watches until the card reaches the state, or the time is over.
    bool WaitFor(int card, const std::function<bool(const std::string&)>& want, int ms) {
        const int64_t end = NowMs() + ms;
        while (NowMs() < end && !failed_) {
            if (want(CardState(cards_[card]))) return true;
            CheckRules();
            Sleep(100);
        }
        return want(CardState(cards_[card]));
    }

    bool WaitStep(int card, const std::string& line, int ms, int times = 1) {
        const int64_t end = NowMs() + ms;
        while (NowMs() < end && !failed_) {
            if (Count(cards_[card], line) >= times) return true;
            CheckRules();
            Sleep(100);
        }
        return false;
    }

    // The scenario only checks something when this point is reached.
    void Need(bool reached, const std::string& what) {
        if (!reached) Violation("SETUP", "the scenario did not reach: " + what);
    }

    int Lines(int card, const std::string& line) const { return Count(cards_[card], line); }

    bool failed() const { return failed_; }
    std::string StateOf(int card) { return CardState(cards_[card]); }
    void Violation(const std::string& rule, const std::string& what) {
        if (failed_) return;
        failed_ = true;
        ++g_failures;
        std::printf("VIOLATION %s [%s]: %s\n  operations:", rule.c_str(), name_.c_str(), what.c_str());
        for (const auto& l : log_) std::printf(" | %s", l.c_str());
        std::printf("\n");
        for (auto& c : cards_) {
            std::printf("  card %s: state=%s tree=%s truth=[%s]\n", c.number.c_str(), CardState(c).c_str(),
                        TreeState(c).c_str(), Truth(c).c_str());
            for (const auto& j : Jobs(c))
                std::printf("    job %s state=%s reason=%s\n", j.value("id", std::string()).c_str(),
                            j.value("state", std::string()).c_str(), HoldReason(j).c_str());
        }
        std::fflush(stdout);
    }

private:
    void AddCard(const std::string& number, const std::vector<std::string>& after) {
        CardCtx c;
        c.number = number;
        c.cwd = root_ + L"\\work_" + Utf8ToWide(number);
        CreateDirectoryW(c.cwd.c_str(), nullptr);
        const json params = {{"build", step_ + " build"},
                             {"test", step_ + " test"},
                             {"cwd", WideToUtf8(c.cwd)},
                             {"engines", json::array({{{"engine", "test-worker"}, {"model", "test-m1"}}})}};
        std::string err;
        const json r = json::parse(h_->tqm.CardAdd(taskId_, number, "Card " + number, "Do " + number, after,
                                                   "card", params.dump(), "", err),
                                   nullptr, false);
        if (r.is_object()) c.dirId = r.value("directionId", std::string());
        c.btId = "card-" + taskId_ + "-" + number;
        cards_.push_back(c);
    }

    static bool Ok(const std::string& r) {
        const json j = json::parse(r, nullptr, false);
        return j.is_object() && j.value("ok", false);
    }
    static std::string Result(const std::string& r) { return Ok(r) ? " ok" : " refused"; }
    void Log(const std::string& s) { log_.push_back(s); }

    void Expect(CardCtx& c, const char* op) {
        c.effectSince = NowMs();
        c.effectStarts = Count(c, "start");
        c.effectOp = op;
    }

    static void ForgetEnd(CardCtx& c) { c.endedSince = 0; c.linesAtEnd = -1; }

    static bool DoneAsSuccess(const CardCtx& c, const std::string& state) {
        return state == "succeeded" || (state == "closed" && c.closedByHand);
    }
    void NoteFirstDone() {
        firstDone_ = firstDone_ || DoneAsSuccess(cards_[0], CardState(cards_[0]));
    }

    std::string Truth(const CardCtx& c) const { return ReadLines(c.cwd + L"\\truth.txt"); }
    static std::string ReadLines(const std::wstring& path) {
        std::ifstream f(path);
        std::string line, out;
        while (std::getline(f, line)) {
            while (!line.empty() && (line.back() == ' ' || line.back() == '\r')) line.pop_back();
            out += (out.empty() ? "" : ",") + line;
        }
        return out;
    }
    int Count(const CardCtx& c, const std::string& prefix) const {
        std::istringstream in(Truth(c));
        std::string item;
        int n = 0;
        while (std::getline(in, item, ',')) n += item.rfind(prefix, 0) == 0 ? 1 : 0;
        return n;
    }
    std::string CardState(const CardCtx& c) const {
        return h_->tqm.DirectionState(c.dirId).value("state", std::string());
    }
    std::string TreeState(const CardCtx& c) const {
        const json j = json::parse(h_->btm->Get(c.btId), nullptr, false);
        return j.is_object() && j.value("ok", false) ? j.value("state", std::string()) : std::string();
    }
    std::string QueueName(const CardCtx& c) const {
        const json j = json::parse(h_->btm->Get(c.btId), nullptr, false);
        return j.is_object() ? j.value("taskqueue", std::string()) : std::string();
    }
    json Jobs(const CardCtx& c) const {
        std::string err;
        const json j = json::parse(h_->tqm.TaskQueueList("", "", 0, err, "", c.btId, true), nullptr, false);
        return j.is_object() && j.contains("jobs") && j["jobs"].is_array() ? j["jobs"] : json::array();
    }
    static std::string HoldReason(const json& j) {
        for (const char* k : {"hold_reason", "blocked_by"})
            if (j.contains(k) && j[k].is_string() && !j[k].get<std::string>().empty())
                return j[k].get<std::string>();
        return "";
    }

    // The rule is broken only when `bad` stays true for `ms`.
    void Rule(const std::string& rule, const CardCtx& c, bool bad, int ms, const std::string& what) {
        const std::string key = rule + c.number;
        if (!bad) { since_.erase(key); return; }
        const auto it = since_.emplace(key, NowMs()).first;
        if (NowMs() - it->second >= ms) Violation(rule, "card " + c.number + ": " + what);
    }

    void CheckRules() {
        // Read b's steps before a's state: a must already have succeeded when b starts.
        const int startsOfNext = Count(cards_[1], "start");
        NoteFirstDone();
        if (startsOfNext > 0 && !firstDone_)
            Violation("R10", "card b started, but card a has not succeeded (" + CardState(cards_[0]) + ")");
        for (auto& c : cards_) {
            const std::string state = CardState(c);
            const std::string tree = TreeState(c);
            const json jobs = Jobs(c);
            int live = 0, running = 0;
            std::string silent;
            bool reasonShown = false;
            for (const auto& j : jobs) {
                const std::string js = j.value("state", std::string());
                if (js == "running") { ++live; ++running; }
                if (js == "pending" || js == "waiting") {
                    ++live;
                    if (HoldReason(j).empty()) silent = j.value("id", std::string());
                    else reasonShown = true;
                }
            }
            Rule("R1", c, state == "succeeded" && !c.closedByHand &&
                              (Count(c, "ok build") == 0 || Count(c, "ok test") == 0),
                 1000, "shown as succeeded, but the build or the test never succeeded");
            Rule("R2", c, state == "running" && running == 0, 5000, "shown as running, but no job is running");
            Rule("R3", c, !silent.empty() && running == 0 && !c.paused, 5000,
                 "job " + silent + " does not start and gives no reason");
            Rule("R4", c, IsTerminal(state) && live > 0, 3000, "ended as " + state + ", but a job is still alive");
            if (!IsTerminal(state)) {
                ForgetEnd(c);
            } else {
                const int lines = Count(c, "");
                if (c.endedSince == 0) c.endedSince = NowMs();
                // A step that is being stopped may still write a line.
                if (c.linesAtEnd < 0 && NowMs() - c.endedSince >= 1000) c.linesAtEnd = lines;
                if (c.linesAtEnd >= 0 && lines > c.linesAtEnd)
                    Violation("R4", "card " + c.number + ": ended as " + state + ", but a step went on working");
            }
            const std::string twice = ReadLines(c.cwd + L"\\twice.txt");
            if (!twice.empty())
                Violation("R11", "card " + c.number + ": the same step ran twice at once (" + twice + ")");
            Rule("R9", c, !c.closedByHand && IsTerminal(tree) && state != tree, 3000,
                 "the tree is " + tree + ", but the card is shown as " + state);
            if (c.effectSince > 0) {
                if (Count(c, "start") > c.effectStarts || IsTerminal(state) || reasonShown ||
                    state.rfind("waiting", 0) == 0) {
                    c.effectSince = 0;
                } else if (NowMs() - c.effectSince >= 5000) {
                    Violation("R5", "card " + c.number + ": " + c.effectOp + " returned ok, but nothing started");
                }
            }
            if (c.paused) {
                // A step that was being launched when the pause arrived may still write its line.
                if (c.startsAtPause < 0 && NowMs() - c.pausedAt >= 700) c.startsAtPause = Count(c, "start");
                if (c.startsAtPause >= 0 && Count(c, "start") > c.startsAtPause)
                    Violation("R6", "card " + c.number + ": a step started while the card was paused");
            }
            if (failed_) return;
        }
        const CardCtx& a = cards_[0];
        const std::string sa = CardState(a);
        const bool aDone = DoneAsSuccess(a, sa);
        const std::string sb = CardState(cards_[1]);
        Rule("R7", cards_[1], aDone && (sb == "planned" || sb == "waiting"), 5000,
             "card a ended successfully (" + sa + "), but this card did not start");
    }

    std::string name_;
    std::wstring root_;
    std::string step_;
    std::string taskId_;
    std::unique_ptr<TestHarness> h_;
    std::vector<CardCtx> cards_;
    std::vector<std::string> log_;
    std::map<std::string, int64_t> since_;
    bool firstDone_ = false;   // R10: card a has succeeded, or was closed as a success, at least once
    bool failed_ = false;
};

const auto kEnded = [](const std::string& s) { return IsTerminal(s); };

struct Scenario {
    const char* name;
    std::function<void(World&)> body;
};

// Every scenario is a sequence that a user or supervisor really does.
const std::vector<Scenario>& Scenarios() {
    static const std::vector<Scenario> list = {
        {"1 normal run", [](World& w) {
            w.Run(0);
            if (!w.WaitFor(1, kEnded, 20000) && !w.failed()) w.Violation("R7", "card b did not end");
            if (w.StateOf(1) != "succeeded") w.Violation("R1", "a normal run must succeed, got " + w.StateOf(1));
            w.Watch(3500);
        }},
        {"2 build times out", [](World& w) {
            w.Plan(0, "impl", "slow"); w.Plan(0, "build", "hang");
            w.Run(0); w.Limit(0, "build", 2);
            w.WaitFor(0, kEnded, 12000);
            w.Watch(3500);
        }},
        {"3 pause, then retry", [](World& w) {
            w.Plan(0, "impl", "slow");
            w.Run(0); w.WaitStep(0, "start impl", 8000);
            w.Pause(0, true); w.Watch(3500);
            w.Retry(0, "impl"); w.Watch(9000);
        }},
        {"4 pause, then resume", [](World& w) {
            w.Plan(0, "impl", "slow");
            w.Run(0); w.WaitStep(0, "start impl", 8000);
            w.Pause(0, true); w.Watch(4000);
            w.Pause(0, false);
            w.WaitFor(1, kEnded, 15000); w.Watch(1000);
        }},
        {"5 failed card closed by hand", [](World& w) {
            w.Plan(0, "build", "fail");
            w.Run(0); w.WaitStep(0, "fail build", 10000);
            w.Watch(1000); w.Close(0); w.Watch(8000);
        }},
        {"6 restart while paused", [](World& w) {
            w.Plan(0, "impl", "slow");
            w.Run(0); w.WaitStep(0, "start impl", 8000);
            w.Pause(0, true); w.Watch(3500);
            w.Restart(); w.Watch(2500);
            w.Pause(0, false); w.Watch(8000);
        }},
        {"7 queue paused by hand", [](World& w) {
            w.Plan(0, "impl", "slow");
            w.Run(0); w.WaitStep(0, "start impl", 8000);
            w.PauseQueue(0, true); w.Watch(9000);
            w.PauseQueue(0, false); w.Watch(5000);
        }},
        {"8 cancel while a step runs", [](World& w) {
            w.Plan(0, "build", "slow");
            w.Run(0); w.WaitStep(0, "start build", 10000);
            w.Cancel(0); w.Watch(6000);
        }},
        {"9 cancel the build, then retry from the test", [](World& w) {
            w.Plan(0, "build", "slow");
            w.Run(0); w.WaitStep(0, "start build", 10000);
            w.Cancel(0); w.Watch(1000);
            w.Retry(0, "test"); w.Watch(9000);
        }},
        {"10 failed build left alone", [](World& w) {
            w.Plan(0, "build", "fail");
            w.Run(0);
            w.Need(w.WaitStep(0, "fail build", 15000), "the build fails");
            w.Watch(12000);
        }},
        {"11 stopped steps do no more work", [](World& w) {
            // A "late" step would write its result about 5 s after the start.
            w.Plan(0, "build", "late");
            w.Run(0); w.Limit(0, "build", 2);
            w.Need(w.WaitStep(0, "start build", 10000), "the build starts");
            w.Watch(8000);
            if (w.Lines(0, "ok build") > 0) w.Violation("R4", "the build went on working after its time limit");
            const int before = w.Lines(0, "start build");
            w.Cancel(0); w.Limit(0, "build", 60);
            w.Retry(0, "build");
            w.Need(w.WaitStep(0, "start build", 10000, before + 1), "the build starts again");
            w.Watch(500);
            w.Cancel(0); w.Watch(8000);
            if (w.Lines(0, "ok build") > 0) w.Violation("R4", "the build went on working after the cancel");
        }},
        {"12 (not used)", nullptr},
        {"13 repeated operations", [](World& w) {
            w.Plan(0, "impl", "slow"); w.Plan(0, "build", "slow"); w.Plan(0, "test", "slow");
            w.Run(0);
            w.Need(w.WaitStep(0, "start impl", 8000), "the first step starts");
            for (int i = 0; i < 3; ++i) w.Retry(0, "impl");  // refused, or no second copy
            // A pause lets the running step go on, so these retries meet a live step.
            for (int i = 0; i < 3; ++i) { w.Pause(0, true); w.Retry(0, "impl"); }
            w.Pause(0, true);
            for (int i = 0; i < 3; ++i) w.Pause(0, false);
            // A slow step takes about 2 s: cancel and retry just before, at and after its end.
            int starts = w.Lines(0, "start build");
            for (int delay : {1700, 1900, 2000, 2100, 2300}) {
                w.Need(w.WaitStep(0, "start build", 30000, starts + 1), "the build starts");
                if (w.failed()) return;
                Sleep(delay);
                starts = w.Lines(0, "start build");
                w.Cancel(0);
                w.Retry(0, "build"); w.Retry(0, "build");
            }
            w.Need(w.WaitFor(1, kEnded, 25000), "both cards end");
            w.Watch(2000);
        }},
    };
    return list;
}

void RandomRun(World& w, unsigned seed) {
    std::mt19937 rng(seed);
    const auto pick = [&](unsigned n) { return static_cast<int>(rng() % n); };
    const char* plans[] = {"ok", "slow", "slow", "fail"};
    const char* steps[] = {"impl", "build", "test"};
    for (const char* s : steps) w.Plan(0, s, plans[pick(4)]);
    w.Run(0);
    for (int i = 0; i < 6 && !w.failed(); ++i) {
        w.Watch(300 + pick(1700));
        switch (pick(8)) {
            case 0: case 1: w.Pause(0, true); break;
            case 2: w.Pause(0, false); break;
            case 3: case 4: w.Plan(0, steps[pick(3)], plans[pick(3)]); w.Retry(0, steps[pick(3)]); break;
            case 5: w.Restart(); break;
            case 6: w.Close(0); break;
            case 7: w.Cancel(0); break;
        }
    }
    w.Watch(7000);
}

} // namespace

int main(int argc, char** argv) {
    std::set<int> only;  // empty: every scenario
    long seed = -1;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string a = argv[i];
        if (a == "--scenario") {
            std::istringstream in(argv[i + 1]);
            std::string n;
            while (std::getline(in, n, ',')) only.insert(std::atoi(n.c_str()));
        }
        else if (a == "--seed") seed = std::atol(argv[i + 1]);
    }
    wchar_t temp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp);
    const std::wstring base = std::wstring(temp) + L"hancho_inv_" + std::to_wstring(GetCurrentProcessId());
    RemoveDirRecursive(base);
    CreateDirectoryW(base.c_str(), nullptr);
    // Engine probes run in the current directory: keep their files out of the source tree.
    SetCurrentDirectoryW(base.c_str());

    const auto run = [&](const std::string& name, const std::wstring& dir, const std::function<void(World&)>& body) {
        const int64_t t0 = NowMs();
        World w(base + L"\\" + dir, name);
        w.Setup();
        if (!w.failed()) body(w);
        std::printf("%s %s (%lld ms)\n", w.failed() ? "FAIL" : "ok  ", name.c_str(),
                    static_cast<long long>(NowMs() - t0));
        std::fflush(stdout);
        if (!w.failed()) ++g_passes;
    };
    if (seed >= 0) {
        run("seed " + std::to_string(seed), L"seed",
            [&](World& w) { RandomRun(w, static_cast<unsigned>(seed)); });
    } else {
        for (size_t i = 0; i < Scenarios().size(); ++i)
            if (Scenarios()[i].body && (only.empty() || only.count(static_cast<int>(i) + 1) != 0))
                run(Scenarios()[i].name, L"s" + std::to_wstring(i + 1), Scenarios()[i].body);
    }
    SetCurrentDirectoryW(temp);
    RemoveDirRecursive(base);
    std::printf("core_invariants_smoke: %d passed, %d failed\n", g_passes, g_failures);
    return g_failures == 0 && g_passes > 0 ? 0 : 1;
}
