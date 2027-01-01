#include "../src/taskqueue.h"
#include "../src/task_lineage_view.h"
#include "../src/chain_guard.h"
#include "../src/common.h"
#include "../src/llm_stream.h"
#include "../src/llm_config.h"
#include "../src/permit_config.h"
#include "../src/memory_search.h"
#include "../src/card_markdown.h"
#include "../src/bt_templates.h"
#include <windows.h>
#include <algorithm>
#include <ctime>
#include <cstdio>
#include <cwctype>
#include <atomic>
#include <chrono>
#include <map>
#include <regex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace pc {
using RemoteFilesCheckCallback = std::function<bool(
    const std::string& host,
    const std::string& cwd,
    int remoteProcessId,
    const std::vector<std::string>& files,
    uint64_t startFiletime,
    std::string& outDetail)>;

void SetRemoteFilesCheckCallback(RemoteFilesCheckCallback cb);
}

using namespace pc;

static const std::string kFallbackParams = R"({"escalateFallback":{"afterSec":300}})";

static int g_failures = 0;

static void Check(bool cond, const std::string& label) {
    std::printf("%s %s\n", cond ? "[PASS]" : "[FAIL]", label.c_str());
    std::fflush(stdout);
    if (!cond) g_failures++;
}

static nlohmann::json ParseJobJson(const std::string& raw) {
    auto j = nlohmann::json::parse(raw, nullptr, false);
    if (j.is_object() && j.contains("job") && j["job"].is_object()) {
        return j["job"];
    }
    return j;
}

static std::string GetState(TaskQueueManager& tqm, const std::string& id) {
    std::string err;
    std::string resp = tqm.TaskQueueGet(id, false, 0, err);
    return JsonGetString(resp, "state", "");
}

static bool WaitForState(TaskQueueManager& tqm, const std::string& id, const std::string& want, int timeoutMs) {
    uint64_t start = GetNowTickMs();
    while (static_cast<int>(GetNowTickMs() - start) < timeoutMs) {
        if (GetState(tqm, id) == want) return true;
        Sleep(100);
    }
    return GetState(tqm, id) == want;
}

// ---- card 104-4: Markdown import and export (src/card_markdown.cpp) ----

namespace {

// An in-memory stand-in for the card_* requests of one task.
struct FakeCardTask {
    std::string taskId = "task_md";
    std::map<std::string, nlohmann::json> cards;  // number -> {title, body, state, after, directionId}
    int nextId = 1;
    int writes = 0;
};

CardMarkdownSend MakeFakeCardSend(FakeCardTask& t) {
    return [&t](const nlohmann::json& req, nlohmann::json& resp, std::string& err) -> bool {
        err.clear();
        const std::string action = req.value("action", std::string());
        const std::string num = req.value("number", std::string());
        auto fail = [&resp](const std::string& msg) {
            resp = {{"ok", false}, {"error", msg}};
            return true;
        };
        if (action == "card_list") {
            nlohmann::json list = nlohmann::json::array();
            for (const auto& [n, c] : t.cards) {
                list.push_back({{"number", n}, {"title", c["title"]}, {"state", c["state"]},
                                {"after", c["after"]}, {"directionId", c["directionId"]}});
            }
            resp = {{"ok", true}, {"taskId", t.taskId}, {"cards", list}};
            return true;
        }
        if (action == "card_show") {
            const std::string id = req.value("id", std::string());
            for (const auto& [n, c] : t.cards) {
                if (c["directionId"] == id) {
                    resp = {{"ok", true}, {"card", {{"number", n}, {"body", c["body"]}}}};
                    return true;
                }
            }
            return fail("card not found: " + id);
        }
        if (action == "card_add") {
            if (t.cards.count(num) > 0) return fail("card '" + num + "' already exists");
            nlohmann::json after = nlohmann::json::array();
            if (req.contains("after")) after = req["after"];
            for (const auto& dep : after) {
                if (t.cards.count(dep.get<std::string>()) == 0) return fail("unknown dependency " + dep.get<std::string>());
            }
            t.cards[num] = {{"title", req.value("title", std::string())},
                            {"body", req.value("body", std::string())},
                            {"state", "planned"}, {"after", after},
                            {"directionId", "dir_" + std::to_string(t.nextId++)}};
            ++t.writes;
            resp = {{"ok", true}, {"number", num}};
            return true;
        }
        if (action == "card_edit") {
            auto it = t.cards.find(num);
            if (it == t.cards.end()) return fail("card not found: " + num);
            if (it->second["state"] != "planned") return fail("only a planned card can be edited");
            if (req.contains("title")) it->second["title"] = req["title"];
            if (req.contains("body")) it->second["body"] = req["body"];
            if (req.contains("after")) {
                for (const auto& dep : req["after"]) {
                    const std::string d = dep.get<std::string>();
                    if (d == num || t.cards.count(d) == 0) return fail("bad dependency " + d);
                }
                it->second["after"] = req["after"];
            }
            ++t.writes;
            resp = {{"ok", true}, {"number", num}};
            return true;
        }
        if (action == "translate_get") {
            nlohmann::json items = nlohmann::json::array();
            if (req.contains("texts") && req["texts"].is_array()) {
                for (const auto& text : req["texts"]) {
                    items.push_back({{"text", text}, {"translated", nullptr}, {"state", "pending"}});
                }
            }
            resp = {{"ok", true}, {"lang", req.value("lang", std::string())}, {"items", items}};
            return true;
        }
        return fail("unknown action " + action);
    };
}

// number -> {title, body, after, state}: what an import should have stored.
nlohmann::json SnapshotTask(const FakeCardTask& t) {
    nlohmann::json out = nlohmann::json::object();
    for (const auto& [n, c] : t.cards) {
        out[n] = {{"title", c["title"]}, {"body", c["body"]}, {"after", c["after"]}, {"state", c["state"]}};
    }
    return out;
}

nlohmann::json ParsedCard(const CardMarkdownParseResult& pr, const std::string& number) {
    for (const auto& c : pr.cards) {
        if (c.number == number) {
            return {{"title", c.title}, {"body", c.body}, {"after", c.after}, {"state", c.state}};
        }
    }
    return nullptr;
}

bool HasWarning(const std::vector<std::string>& warnings, const std::string& needle) {
    for (const auto& w : warnings) {
        if (w.find(needle) != std::string::npos) return true;
    }
    return false;
}

// A 102-x style document: a 依存 chain, a body 前提 line, and the common promise after ---.
const char* const kCardDocChain =
    "# 102 タスクカード\n"
    "\n"
    "依存: 102-2 → 102-3 → 102-6\n"
    "\n"
    "## 102-2: 最初の title\n"
    "102-2 の本文。\n"
    "\n"
    "## 102-3 二番目の title\n"
    "前提: 102-2\n"
    "102-3 の本文。\n"
    "\n"
    "## 102-6: 六番目\n"
    "前提: 102-3, 103-2\n"
    "本文 6。\n"
    "\n"
    "---\n"
    "\n"
    "各タスクカードとも（100-x と同じ）:\n"
    "- 共通の約束 1\n"
    "- 共通の約束 2\n";

// A 103-x style document: a card table with a 前提 column and ranges.
const char* const kCardDocTable =
    "## 一覧\n"
    "\n"
    "| 番号 | title | 前提 |\n"
    "|---|---|---|\n"
    "| 103-1 | Alpha | なし |\n"
    "| 103-2 | Beta | 103-1 |\n"
    "| 103-3 | Gamma | 103-1〜103-2 |\n"
    "\n"
    "## 103-1 Alpha\n"
    "alpha body\n"
    "\n"
    "## 103-2: Beta [planned]\n"
    "beta body\n"
    "\n"
    "## 103-3: Gamma\n"
    "gamma body\n";

// A task-card-store style 依存 bullet with several chains and a range.
const char* const kCardDocBullets =
    "- 依存: 103-2 → 104-1 → 104-2 → 104-3、104-1 → 104-4、104-2 → 104-5、104-1〜104-5 → 104-6。\n"
    "\n"
    "## 104-1: a\n"
    "x\n"
    "\n"
    "## 104-2: b\n"
    "\n"
    "## 104-3: c\n"
    "\n"
    "## 104-4: d\n"
    "\n"
    "## 104-5: e\n"
    "\n"
    "## 104-6: f\n";

void TestCardMarkdown() {
    // Parsing: numbers, titles, dependencies, body and the common promise.
    {
        const CardMarkdownParseResult pr = ParseCardMarkdown(kCardDocChain, "en");
        Check(pr.cards.size() == 3, "104-4: chain doc yields three cards");
        Check(ParsedCard(pr, "102-2")["title"] == "最初の title", "104-4: heading with colon keeps its title");
        Check(ParsedCard(pr, "102-3")["title"] == "二番目の title", "104-4: heading without colon keeps its title");
        Check(ParsedCard(pr, "102-2")["after"] == nlohmann::json::array(), "104-4: chain head has no prerequisite");
        Check(ParsedCard(pr, "102-3")["after"] == nlohmann::json::array({"102-2"}),
              "104-4: 依存 chain makes 102-2 a prerequisite of 102-3");
        Check(ParsedCard(pr, "102-6")["after"] == nlohmann::json::array({"102-3", "103-2"}),
              "104-4: chain edge and 前提 line merge, external 103-2 is kept for the import step");
        Check(ParsedCard(pr, "102-6")["body"].get<std::string>().find("前提") == std::string::npos,
              "104-4: 前提 line is removed from the body");
        Check(ParsedCard(pr, "102-2")["body"] ==
                  "102-2 の本文。\n\n各タスクカードとも（100-x と同じ）:\n- 共通の約束 1\n- 共通の約束 2",
              "104-4: common promise is appended to every card body");
    }
    {
        const CardMarkdownParseResult pr = ParseCardMarkdown(kCardDocTable, "en");
        Check(pr.cards.size() == 3, "104-4: table doc yields three cards");
        Check(ParsedCard(pr, "103-1")["title"] == "Alpha" && ParsedCard(pr, "103-2")["title"] == "Beta",
              "104-4: space-separated and colon headings both read titles");
        Check(ParsedCard(pr, "103-2")["state"] == "planned" && ParsedCard(pr, "103-2")["title"] == "Beta",
              "104-4: a trailing [state] is read and not kept in the title");
        Check(ParsedCard(pr, "103-3")["after"] == nlohmann::json::array({"103-1", "103-2"}),
              "104-4: 前提 column range 103-1〜103-2 is expanded");
        Check(ParsedCard(pr, "103-2")["after"] == nlohmann::json::array({"103-1"}),
              "104-4: 前提 column single number is read");
        Check(ParsedCard(pr, "103-1")["after"] == nlohmann::json::array(), "104-4: なし means no prerequisite");
        Check(ParsedCard(pr, "103-2")["body"] == "beta body", "104-4: card body excludes the heading");
    }
    {
        const CardMarkdownParseResult pr = ParseCardMarkdown(kCardDocBullets, "en");
        Check(ParsedCard(pr, "104-1")["after"] == nlohmann::json::array({"103-2"}),
              "104-4: bullet 依存 chain gives the prerequisite across 、");
        Check(ParsedCard(pr, "104-3")["after"] == nlohmann::json::array({"104-2"}),
              "104-4: chain split into adjacent pairs");
        Check(ParsedCard(pr, "104-6")["after"] ==
                  nlohmann::json::array({"104-1", "104-2", "104-3", "104-4", "104-5"}),
              "104-4: range 104-1〜104-5 → 104-6 expands to five prerequisites");
        Check(ParsedCard(pr, "104-5")["after"] == nlohmann::json::array({"104-2"}),
              "104-4: 104-2 → 104-5 is one pair");
    }

    // Import: new cards, dependencies, external dependency warning.
    {
        FakeCardTask t;
        t.cards["103-2"] = {{"title", "external"}, {"body", ""}, {"state", "planned"},
                            {"after", nlohmann::json::array()}, {"directionId", "dir_9"}};
        const CardMarkdownImportResult r = ImportCardMarkdown(t.taskId, kCardDocChain, false, "en", MakeFakeCardSend(t));
        Check(r.ok && r.added == 3 && r.updated == 0 && r.skipped == 0,
              "104-4: import adds three cards: " + nlohmann::json(CardMarkdownImportResultJson(r)).dump());
        Check(t.cards.count("102-6") == 1 && t.cards["102-6"]["after"] == nlohmann::json::array({"102-3", "103-2"}),
              "104-4: imported dependencies are stored (103-2 exists in the task)");
        Check(t.cards["102-2"]["body"] == ParsedCard(ParseCardMarkdown(kCardDocChain, "en"), "102-2")["body"],
              "104-4: imported body matches the parsed body");
    }
    {
        FakeCardTask t;
        const CardMarkdownImportResult r = ImportCardMarkdown(t.taskId, kCardDocChain, false, "en", MakeFakeCardSend(t));
        Check(r.ok && HasWarning(r.warnings, "103-2"),
              "104-4: dependency outside the task gives a warning and import continues");
        Check(t.cards.count("102-6") == 1 && t.cards["102-6"]["after"] == nlohmann::json::array({"102-3"}),
              "104-4: the external dependency is dropped from the stored card");
    }

    // Existing cards: planned is overwritten, a run card is skipped with a warning.
    {
        FakeCardTask t;
        t.cards["102-2"] = {{"title", "old"}, {"body", "old body"}, {"state", "succeeded"},
                            {"after", nlohmann::json::array()}, {"directionId", "dir_1"}};
        t.cards["102-3"] = {{"title", "old3"}, {"body", "old3"}, {"state", "planned"},
                            {"after", nlohmann::json::array()}, {"directionId", "dir_2"}};
        const CardMarkdownImportResult r = ImportCardMarkdown(t.taskId, kCardDocChain, false, "en", MakeFakeCardSend(t));
        Check(r.skipped == 1 && r.updated == 1 && HasWarning(r.warnings, "102-2"),
              "104-4: a run card is skipped with a warning and a planned one is overwritten");
        Check(t.cards["102-2"]["body"] == "old body" && t.cards["102-2"]["state"] == "succeeded",
              "104-4: the run card is not changed");
        Check(t.cards["102-3"]["title"] == "二番目の title", "104-4: the planned card takes the new title");
    }

    // Dry run writes nothing.
    {
        FakeCardTask t;
        const CardMarkdownImportResult r = ImportCardMarkdown(t.taskId, kCardDocChain, true, "en", MakeFakeCardSend(t));
        Check(r.dryRun && r.added == 3 && t.writes == 0 && t.cards.empty(),
              "104-4: --dry-run reports the plan and writes nothing");
    }

    // Round trip: import -> export -> import gives the same cards.
    {
        FakeCardTask first;
        first.cards["103-2"] = {{"title", "external"}, {"body", ""}, {"state", "planned"},
                                {"after", nlohmann::json::array()}, {"directionId", "dir_9"}};
        ImportCardMarkdown(first.taskId, kCardDocChain, false, "en", MakeFakeCardSend(first), "off");
        std::string md;
        std::string err;
        Check(ExportCardMarkdown(first.taskId, "en", MakeFakeCardSend(first), md, err) &&
                  md.find("## 102-3: 二番目の title [planned]") != std::string::npos,
              "104-4: export writes the heading with the state: " + err);

        FakeCardTask second;
        second.cards["103-2"] = first.cards["103-2"];
        const CardMarkdownImportResult r = ImportCardMarkdown(second.taskId, md, false, "en", MakeFakeCardSend(second), "off");
        Check(r.ok && r.warnings.empty(), "104-4: re-import of the export is clean");
        Check(SnapshotTask(first) == SnapshotTask(second),
              "104-4: import -> export -> import gives the same cards");
    }
    {
        FakeCardTask first;
        ImportCardMarkdown(first.taskId, kCardDocTable, false, "en", MakeFakeCardSend(first));
        ImportCardMarkdown(first.taskId, kCardDocBullets, false, "en", MakeFakeCardSend(first));
        std::string md;
        std::string err;
        ExportCardMarkdown(first.taskId, "en", MakeFakeCardSend(first), md, err);
        FakeCardTask second;
        ImportCardMarkdown(second.taskId, md, false, "en", MakeFakeCardSend(second));
        Check(SnapshotTask(first) == SnapshotTask(second),
              "104-4: the table and bullet docs also round-trip through export");
    }

    std::printf("%s\n", "104-4: card Markdown tests done");
}

} // namespace

// card 106-5: a fake core for the card import, export and translate paths. translate_get answers
// two fixed translations (Japanese -> English and back); every request is recorded.
struct FakeCardCore {
    std::vector<nlohmann::json> requests;
    nlohmann::json cards = nlohmann::json::array();

    CardMarkdownSend Send() {
        return [this](const nlohmann::json& req, nlohmann::json& resp, std::string&) -> bool {
            requests.push_back(req);
            const std::string action = req.value("action", std::string());
            if (action == "card_list") {
                resp = {{"ok", true}, {"cards", cards}};
            } else if (action == "card_show") {
                resp = {{"ok", true}, {"card", {{"body", ""}}}};
            } else if (action == "translate_get") {
                const std::string lang = req.value("lang", std::string());
                nlohmann::json items = nlohmann::json::array();
                for (const auto& t : req.at("texts")) {
                    const std::string text = t.get<std::string>();
                    std::string tr;
                    if (lang == "en" && text == "ビルドを直す") tr = "Fix the build";
                    if (lang == "ja" && text == "Fix the build") tr = "ビルドを直す";
                    nlohmann::json item = {{"text", text}, {"translated", nullptr}, {"state", "pending"}};
                    if (!tr.empty()) {
                        item["translated"] = tr;
                        item["state"] = "translated";
                    }
                    items.push_back(item);
                }
                resp = {{"ok", true}, {"lang", lang}, {"items", items}};
            } else {
                resp = {{"ok", true}, {"number", req.value("number", std::string())}};
            }
            return true;
        };
    }
};

// The first recorded request with this action (and field, when given). Null when none.
static nlohmann::json FindCardRequest(const FakeCardCore& core, const std::string& action,
                                      const std::string& field = "") {
    for (const auto& r : core.requests) {
        if (r.value("action", std::string()) != action) continue;
        if (!field.empty() && r.value("field", std::string()) != field) continue;
        return r;
    }
    return nlohmann::json();
}

static void TestCardMarkdownForms() {
    // 106-5: English and Spanish dependency labels, table columns and range separators.
    const std::string doc =
        "| No | Title | Depends on |\n"
        "|---|---|---|\n"
        "| 100-2 | second | 100-1 |\n"
        "\n"
        "## 100-1: first\n"
        "## 100-2: second\n"
        "## 100-3: third\n"
        "## 100-4: fourth\n"
        "## 100-5: fifth\n"
        "## 100-6: sixth\n"
        "## 100-7: seventh\n"
        "## 100-8: eighth\n"
        "## 101-1: target\n"
        "Depends on: 100-1 to 100-3\n"
        "## 101-2: other\n"
        "Requisitos: 100-4..100-5\n"
        "## 101-3: more\n"
        "Depende de: 100-6 \xE2\x80\x93 100-7\n"
        "## 101-4: last\n"
        "Requires: 100-8\n";
    const CardMarkdownParseResult pr = ParseCardMarkdown(doc, "en");
    Check(ParsedCard(pr, "101-1")["after"] == nlohmann::json::array({"100-1", "100-2", "100-3"}),
          "106-5: Depends on with 'to' expands the range");
    Check(ParsedCard(pr, "101-2")["after"] == nlohmann::json::array({"100-4", "100-5"}),
          "106-5: Requisitos with '..' expands the range");
    Check(ParsedCard(pr, "101-3")["after"] == nlohmann::json::array({"100-6", "100-7"}),
          "106-5: Depende de with an en dash expands the range");
    Check(ParsedCard(pr, "101-4")["after"] == nlohmann::json::array({"100-8"}),
          "106-5: Requires: reads one dependency");
    Check(ParsedCard(pr, "100-2")["after"] == nlohmann::json::array({"100-1"}),
          "106-5: an English 'Depends on' table column is read");
}

static void TestCardMarkdownTranslation() {
    const std::string md = "## 201-1: ビルドを直す\n本文です\n";

    // Import, default config: the foreign title is sent in English, the body is not translated yet.
    FakeCardCore all;
    ImportCardMarkdown("t1", md, false, "en", all.Send(), "");
    Check(FindCardRequest(all, "card_add").value("title", std::string()) == "Fix the build",
          "106-5: card import stores the English title");
    Check(FindCardRequest(all, "card_add").value("body", std::string()) == "本文です",
          "106-5: a body without a translation keeps the original");

    // --translate-cards off: nothing is asked and the Japanese title is kept.
    FakeCardCore off;
    ImportCardMarkdown("t1", md, false, "en", off.Send(), "off");
    Check(FindCardRequest(off, "card_add").value("title", std::string()) == "ビルドを直す",
          "106-5: --translate-cards off keeps the original title");
    Check(FindCardRequest(off, "translate_get").is_null(), "106-5: --translate-cards off asks for no translation");

    // --translate-cards title: the title is translated and the body is never asked for.
    FakeCardCore titleOnly;
    ImportCardMarkdown("t1", md, false, "en", titleOnly.Send(), "title");
    Check(FindCardRequest(titleOnly, "card_add").value("title", std::string()) == "Fix the build",
          "106-5: --translate-cards title still translates the title");
    Check(FindCardRequest(titleOnly, "translate_get", "card.body").is_null(),
          "106-5: --translate-cards title asks for no body translation");

    // Export: English by default, the translation with --lang ja.
    FakeCardCore exp;
    exp.cards = nlohmann::json::parse(
        R"([{"number":"201-1","title":"Fix the build","directionId":"d1","state":"planned"}])");
    std::string enMd;
    std::string enErr;
    Check(ExportCardMarkdown("t1", "en", exp.Send(), enMd, enErr) &&
              enMd.find("## 201-1: Fix the build") != std::string::npos,
          "106-5: card export writes the English title by default");
    std::string jaMd;
    std::string jaErr;
    Check(ExportCardMarkdown("t1", "ja", exp.Send(), jaMd, jaErr) &&
              jaMd.find("## 201-1: ビルドを直す") != std::string::npos,
          "106-5: card export --lang ja writes the translation");

    // direction translate: a stored Japanese title is translated and written back with card_edit.
    FakeCardCore tr;
    tr.cards = nlohmann::json::parse(
        R"([{"number":"201-1","title":"ビルドを直す","directionId":"d1","state":"planned"}])");
    const CardTranslateResult res = TranslateCardsInTask("t1", "", "en", tr.Send());
    Check(res.ok && res.updated == 1, "106-5: card translate updates one stored card");
    Check(FindCardRequest(tr, "card_edit").value("title", std::string()) == "Fix the build",
          "106-5: direction translate writes the English title with card_edit");
}

#define HANCHO_TEST_VIRTUAL_CHANGES_ONLY
#include "../src/ipc_server.cpp"
#undef HANCHO_TEST_VIRTUAL_CHANGES_ONLY

static void TestVirtualRowDeltaTracking() {
    ResetVirtualRowsForTest();

    // 1. Initial query with virtual_since: 0 returns reset: true and current virtual rows
    {
        ResetVirtualRowsForTest();
        nlohmann::json r1 = {
            {"id", "group:bt_alpha"},
            {"summary", "BT Alpha Group"},
            {"state", "running"},
            {"virtual", true},
            {"taskqueue", "default"}
        };
        nlohmann::json r2 = {
            {"id", "direction:dir_alpha"},
            {"summary", "Direction Alpha"},
            {"state", "running"},
            {"virtual", true},
            {"taskqueue", "default"},
            {"direction_id", "dir_alpha"}
        };
        nlohmann::json r3 = {
            {"id", "btplan:plan_job_1"},
            {"summary", "Planned Build"},
            {"state", "planned"},
            {"virtual", true},
            {"taskqueue", "default"},
            {"estimate_sec", 30}
        };
        nlohmann::json rows0 = {r1, r2, r3};
        std::string base = "{\"ok\":true,\"rev\":10,\"jobs\":[],\"removed\":[],\"tasks\":[],\"directions\":[]}";
        std::string out0 = AttachVirtualChanges(base, 0, rows0);
        nlohmann::json j0 = nlohmann::json::parse(out0, nullptr, false);

        Check(j0.is_object() && j0.contains("virtual"), "virtual_since: response contains virtual block");
        Check(j0["virtual"].value("reset", false) == true, "virtual_since: initial virtual_since: 0 returns reset: true");
        const uint64_t rev0 = j0["virtual"].value("rev", uint64_t(0));
        Check(rev0 == 3, "virtual_since: initial rev increments for each initial virtual row");
        Check(j0["virtual"]["rows"].size() == 3, "virtual_since: initial virtual rows array has all 3 rows");
        Check(j0["virtual"]["removed"].empty(), "virtual_since: initial removed array is empty");

        // 2. Unchanged consecutive query returns empty rows and removed with the same rev
        std::string outUnchanged = AttachVirtualChanges(base, rev0, rows0);
        nlohmann::json jUnchanged = nlohmann::json::parse(outUnchanged, nullptr, false);
        Check(jUnchanged["virtual"].value("reset", true) == false, "virtual_since: unchanged query reset is false");
        Check(jUnchanged["virtual"].value("rev", uint64_t(0)) == rev0, "virtual_since: unchanged query rev does not increment");
        Check(jUnchanged["virtual"]["rows"].empty(), "virtual_since: unchanged query rows array is empty");
        Check(jUnchanged["virtual"]["removed"].empty(), "virtual_since: unchanged query removed array is empty");

        // 3. Virtual row state/content change emits an upsert in rows with incremented rev
        r3["state"] = "running";
        r3["summary"] = "Planned Build (Running)";
        nlohmann::json rowsUpdated = {r1, r2, r3};
        std::string outUpdate = AttachVirtualChanges(base, rev0, rowsUpdated);
        nlohmann::json jUpdate = nlohmann::json::parse(outUpdate, nullptr, false);
        const uint64_t rev1 = jUpdate["virtual"].value("rev", uint64_t(0));
        Check(rev1 > rev0, "virtual_since: state change increments rev");
        Check(jUpdate["virtual"]["rows"].size() == 1, "virtual_since: updated row appears in rows upsert");
        Check(jUpdate["virtual"]["rows"][0].value("id", "") == "btplan:plan_job_1", "virtual_since: upsert row has correct id");
        Check(jUpdate["virtual"]["rows"][0].value("state", "") == "running", "virtual_since: upsert row has updated state");
        Check(jUpdate["virtual"]["removed"].empty(), "virtual_since: state change leaves removed empty");

        // 4. Virtual row disappearance (e.g. BT completion/removal) emits its id in removed
        nlohmann::json rowsPruned = nlohmann::json::array({r2});
        std::string outPruned = AttachVirtualChanges(base, rev1, rowsPruned);
        nlohmann::json jPruned = nlohmann::json::parse(outPruned, nullptr, false);
        const uint64_t rev2 = jPruned["virtual"].value("rev", uint64_t(0));
        Check(rev2 > rev1, "virtual_since: row removal increments rev");
        Check(jPruned["virtual"]["rows"].empty(), "virtual_since: no rows upserted on pure removal");
        Check(jPruned["virtual"]["removed"].size() == 2, "virtual_since: removed rows appear in removed array");
        std::set<std::string> remSet;
        for (const auto& id : jPruned["virtual"]["removed"]) remSet.insert(id.get<std::string>());
        Check(remSet.count("btplan:plan_job_1") == 1 && remSet.count("group:bt_alpha") == 1,
              "virtual_since: removed array contains both disappeared ids");

        // 5. virtual_since > current rev (simulating core restart) returns reset: true and all active virtual rows
        ResetVirtualRowsForTest();
        nlohmann::json r4 = {
            {"id", "group:bt_beta"},
            {"summary", "BT Beta Group"},
            {"state", "running"},
            {"virtual", true},
            {"taskqueue", "default"}
        };
        nlohmann::json rowsAfterRestart = {r2, r4};
        // Client sends virtual_since = 42 (from before core restart)
        std::string outRestart = AttachVirtualChanges(base, 42, rowsAfterRestart);
        nlohmann::json jRestart = nlohmann::json::parse(outRestart, nullptr, false);
        Check(jRestart["virtual"].value("reset", false) == true,
              "virtual_since: virtual_since > rev (core restart) returns reset: true");
        Check(jRestart["virtual"]["rows"].size() == 2,
              "virtual_since: core restart reset returns all current active virtual rows");
        Check(jRestart["virtual"]["removed"].empty(),
              "virtual_since: core restart reset returns empty removed array");
        const uint64_t restartRev = jRestart["virtual"].value("rev", uint64_t(0));
        Check(restartRev == 2, "virtual_since: post-restart rev reflects current active rows");

        // Consecutive query with restartRev confirms delta resumes cleanly
        std::string outPostRestart = AttachVirtualChanges(base, restartRev, rowsAfterRestart);
        nlohmann::json jPostRestart = nlohmann::json::parse(outPostRestart, nullptr, false);
        Check(jPostRestart["virtual"].value("reset", true) == false,
              "virtual_since: delta tracking resumes cleanly after core restart reset");
        Check(jPostRestart["virtual"]["rows"].empty() && jPostRestart["virtual"]["removed"].empty(),
              "virtual_since: delta is empty after catching up to restarted core");
    }

    // 6. Tombstone limit pruning triggers reset: true when since < floor
    {
        ResetVirtualRowsForTest();
        SetVirtualTombstoneLimitForTest(2);
        std::string base = "{\"ok\":true,\"rev\":1,\"jobs\":[],\"removed\":[],\"tasks\":[],\"directions\":[]}";

        nlohmann::json t1 = {{"id", "group:t1"}, {"virtual", true}};
        nlohmann::json t2 = {{"id", "group:t2"}, {"virtual", true}};
        nlohmann::json t3 = {{"id", "group:t3"}, {"virtual", true}};
        nlohmann::json t4 = {{"id", "group:t4"}, {"virtual", true}};

        AttachVirtualChanges(base, 0, {t1, t2, t3, t4}); // rev = 4
        AttachVirtualChanges(base, 4, {t2, t3, t4});     // remove t1 -> tombstones: [t1: 5]
        AttachVirtualChanges(base, 5, {t3, t4});         // remove t2 -> tombstones: [t1: 5, t2: 6] (limit 2)
        AttachVirtualChanges(base, 6, nlohmann::json::array({t4})); // remove t3 -> exceeds limit 2: t1 dropped, floor = 5

        // Query with since = 4 (which is < floor 5)
        std::string outPruned = AttachVirtualChanges(base, 4, nlohmann::json::array({t4}));
        nlohmann::json jPruned = nlohmann::json::parse(outPruned, nullptr, false);
        Check(jPruned["virtual"].value("reset", false) == true,
              "virtual_since: since < floor after tombstone pruning returns reset: true");
        Check(jPruned["virtual"]["rows"].size() == 1 && jPruned["virtual"]["rows"][0].value("id", "") == "group:t4",
              "virtual_since: reset returns active rows");

        // Query with since = 6 (which is >= floor 5) returns normal delta
        std::string outDelta = AttachVirtualChanges(base, 6, nlohmann::json::array({t4}));
        nlohmann::json jDelta = nlohmann::json::parse(outDelta, nullptr, false);
        Check(jDelta["virtual"].value("reset", true) == false,
              "virtual_since: since >= floor returns delta rather than reset");
        Check(jDelta["virtual"]["removed"].size() == 1 && jDelta["virtual"]["removed"][0] == "group:t3",
              "virtual_since: delta contains recent tombstone");

        ResetVirtualRowsForTest(); // restores default limit
    }

    // 7. taskqueue_changes request handling compatibility (with and without virtual_since)
    {
        ResetVirtualRowsForTest();
        TaskQueueManager tm;
        std::string err;

        // When virtual_since is omitted, response has NO "virtual" block
        std::string cNoVirtStr = tm.TaskQueueChanges(0, false, err);
        nlohmann::json cNoVirt = nlohmann::json::parse(cNoVirtStr, nullptr, false);
        Check(cNoVirt.is_object() && cNoVirt.value("ok", false), "taskqueue_changes without virtual_since succeeds");
        Check(!cNoVirt.contains("virtual"), "taskqueue_changes without virtual_since has no virtual block");

        // When virtual_since is present, response has "virtual" block with reset: true for 0
        nlohmann::json virtRows = {
            {{"id", "group:g1"}, {"summary", "G1"}, {"state", "running"}, {"virtual", true}},
            {{"id", "btplan:p1"}, {"summary", "P1"}, {"state", "planned"}, {"virtual", true}}
        };
        std::string cWithVirtStr = AttachVirtualChanges(cNoVirtStr, 0, virtRows);
        nlohmann::json cWithVirt = nlohmann::json::parse(cWithVirtStr, nullptr, false);
        Check(cWithVirt.contains("virtual"), "taskqueue_changes with virtual_since attaches virtual block");
        Check(cWithVirt["virtual"].value("reset", false) == true, "taskqueue_changes with virtual_since: 0 returns reset: true");
        Check(cWithVirt["virtual"]["rows"].size() == 2, "taskqueue_changes with virtual_since: 0 returns 2 virtual rows");

        // Compatibility when taskqueue response itself is an error
        std::string errResp = "{\"ok\":false,\"error\":\"invalid since\"}";
        std::string errAttached = AttachVirtualChanges(errResp, 0, virtRows);
        Check(errAttached == errResp, "AttachVirtualChanges preserves error response untouched");

        ResetVirtualRowsForTest();
    }
}

static bool TestIsVirtualRow(const nlohmann::json& job) {
    if (!job.is_object()) return false;
    if (job.value("virtual", false)) return true;
    const std::string id = job.value("id", "");
    return (id.rfind("group:", 0) == 0 || id.rfind("direction:", 0) == 0 || id.rfind("btplan:", 0) == 0);
}

static void TestDashboardVirtualRowMergingAndIncrementalRefresh() {
    // 1. IsVirtualRow classification
    {
        nlohmann::json r1 = {{"id", "group:bt_alpha"}};
        nlohmann::json r2 = {{"id", "direction:dir_alpha"}};
        nlohmann::json r3 = {{"id", "btplan:plan_1"}};
        nlohmann::json r4 = {{"id", "custom_virt"}, {"virtual", true}};
        nlohmann::json r5 = {{"id", "job_101"}, {"state", "running"}};
        nlohmann::json r6 = {{"id", "task_heading"}, {"state", "pending"}};

        Check(TestIsVirtualRow(r1), "IsVirtualRow: group row identified as virtual");
        Check(TestIsVirtualRow(r2), "IsVirtualRow: direction row identified as virtual");
        Check(TestIsVirtualRow(r3), "IsVirtualRow: btplan row identified as virtual");
        Check(TestIsVirtualRow(r4), "IsVirtualRow: virtual:true identified as virtual");
        Check(!TestIsVirtualRow(r5), "IsVirtualRow: normal job is not virtual");
        Check(!TestIsVirtualRow(r6), "IsVirtualRow: normal task is not virtual");
    }

    // 2. Full list fallback correctly partitions real jobs from virtual rows
    {
        nlohmann::json fullListJobs = nlohmann::json::array({
            {{"id", "job_1"}, {"summary", "Real Job 1"}},
            {{"id", "group:bt1"}, {"virtual", true}},
            {{"id", "direction:dir1"}, {"virtual", true}},
            {{"id", "job_2"}, {"summary", "Real Job 2"}},
            {{"id", "btplan:p1"}, {"virtual", true}}
        });

        std::vector<nlohmann::json> fetchedJobs;
        std::unordered_map<std::string, size_t> fetchedJobIndex;
        std::map<std::string, nlohmann::json> virtualRows;

        virtualRows.clear();
        std::vector<nlohmann::json> realJobs;
        for (const auto& job : fullListJobs) {
            if (TestIsVirtualRow(job)) {
                virtualRows[job.value("id", "")] = job;
            } else {
                realJobs.push_back(job);
            }
        }
        for (size_t i = 0; i < realJobs.size(); ++i) {
            fetchedJobIndex[realJobs[i].value("id", "")] = i;
            fetchedJobs.push_back(realJobs[i]);
        }

        Check(fetchedJobs.size() == 2, "Full list partition: fetchedJobs has only real jobs (2)");
        Check(virtualRows.size() == 3, "Full list partition: virtualRows has all virtual rows (3)");

        // Merging produces exactly 5 distinct items with real jobs first
        std::vector<nlohmann::json> merged;
        merged.insert(merged.end(), fetchedJobs.begin(), fetchedJobs.end());
        for (const auto& kv : virtualRows) merged.push_back(kv.second);
        Check(merged.size() == 5, "Merged list: exactly 5 rows without duplication");
        Check(merged[0]["id"] == "job_1", "Merged list: real job 1 is first");
        Check(merged[1]["id"] == "job_2", "Merged list: real job 2 is second");

        // 3. Incremental changes update real jobs and virtual rows without leaking or duplicating
        nlohmann::json changes = {
            {"ok", true},
            {"rev", 5},
            {"jobs", {{{"id", "job_2"}, {"summary", "Real Job 2 (Updated)"}}, {{"id", "job_3"}, {"summary", "New Job 3"}}}},
            {"removed", {"job_1"}},
            {"virtual", {
                {"rev", 8},
                {"reset", false},
                {"rows", {{{"id", "btplan:p1"}, {"summary", "P1 Updated"}, {"virtual", true}}}},
                {"removed", {"direction:dir1"}}
            }}
        };

        // Apply changes:
        // Update virtual
        const auto& virt = changes["virtual"];
        for (const auto& r : virt["removed"]) virtualRows.erase(r.get<std::string>());
        for (const auto& r : virt["rows"]) virtualRows[r.value("id", "")] = r;

        // Update jobs
        for (const auto& id : changes["removed"]) {
            auto it = fetchedJobIndex.find(id.get<std::string>());
            if (it != fetchedJobIndex.end()) {
                fetchedJobs[it->second] = nullptr;
            }
        }
        fetchedJobs.erase(std::remove_if(fetchedJobs.begin(), fetchedJobs.end(),
                                         [](const nlohmann::json& j) { return !j.is_object(); }),
                          fetchedJobs.end());
        fetchedJobIndex.clear();
        for (size_t i = 0; i < fetchedJobs.size(); ++i) {
            fetchedJobIndex[fetchedJobs[i].value("id", "")] = i;
        }
        for (const auto& j : changes["jobs"]) {
            if (TestIsVirtualRow(j)) continue;
            const std::string id = j.value("id", "");
            auto it = fetchedJobIndex.find(id);
            if (it != fetchedJobIndex.end()) {
                fetchedJobs[it->second] = j;
            } else {
                fetchedJobIndex[id] = fetchedJobs.size();
                fetchedJobs.push_back(j);
            }
        }

        Check(fetchedJobs.size() == 2, "Incremental update: fetchedJobs size is 2 after remove 1 and add 1");
        Check(fetchedJobs[0]["id"] == "job_2" && fetchedJobs[0]["summary"] == "Real Job 2 (Updated)",
              "Incremental update: job_2 updated in-place");
        Check(fetchedJobs[1]["id"] == "job_3", "Incremental update: job_3 appended");
        Check(virtualRows.size() == 2, "Incremental update: virtualRows size is 2 after dir1 removed");
        Check(virtualRows.count("direction:dir1") == 0, "Incremental update: direction:dir1 removed");
        Check(virtualRows["btplan:p1"]["summary"] == "P1 Updated", "Incremental update: btplan:p1 updated");

        // Merge again
        merged.clear();
        merged.insert(merged.end(), fetchedJobs.begin(), fetchedJobs.end());
        for (const auto& kv : virtualRows) merged.push_back(kv.second);
        Check(merged.size() == 4, "Merged list: exactly 4 rows (2 real + 2 virtual) without duplication");
    }

    // 4. taskqueue_changes include_hidden parameter test
    {
        TaskQueueManager tm;
        std::string err;
        // Add a normal job and a hidden job
        nlohmann::json normalJobs = nlohmann::json::array({
            {{"id", "test_normal"}, {"command", "echo normal"}, {"summary", "Normal Job"}, {"timeout_sec", 30}, {"hidden", false}}
        });
        nlohmann::json hiddenJobs = nlohmann::json::array({
            {{"id", "test_hidden"}, {"command", "echo hidden"}, {"summary", "Hidden Job"}, {"timeout_sec", 30}, {"hidden", true}}
        });
        std::string add1 = tm.TaskQueueAdd("testq", normalJobs.dump(), 0, "", err);
        Check(JsonGetBool(add1, "ok", false), "TaskQueueAdd test_normal succeeded");
        std::string add2 = tm.TaskQueueAdd("testq", hiddenJobs.dump(), 0, "", err);
        Check(JsonGetBool(add2, "ok", false), "TaskQueueAdd test_hidden succeeded");

        // include_hidden: false should omit hidden job
        std::string noHiddenStr = tm.TaskQueueChanges(0, false, err);
        nlohmann::json noHiddenDoc = nlohmann::json::parse(noHiddenStr, nullptr, false);
        bool foundHiddenInNoHidden = false;
        for (const auto& j : noHiddenDoc.value("jobs", nlohmann::json::array())) {
            if (j.value("id", "") == "test_hidden") foundHiddenInNoHidden = true;
        }
        Check(!foundHiddenInNoHidden, "include_hidden: false omits hidden job in taskqueue_changes");

        // include_hidden: true should include hidden job
        std::string withHiddenStr = tm.TaskQueueChanges(0, true, err);
        nlohmann::json withHiddenDoc = nlohmann::json::parse(withHiddenStr, nullptr, false);
        bool foundHiddenInWithHidden = false;
        for (const auto& j : withHiddenDoc.value("jobs", nlohmann::json::array())) {
            if (j.value("id", "") == "test_hidden") foundHiddenInWithHidden = true;
        }
        Check(foundHiddenInWithHidden, "include_hidden: true includes hidden job in taskqueue_changes");
    }

    // 5. Unsupported action error detection
    {
        auto isUnsupportedError = [](const std::string& err) {
            std::string errLower = err;
            for (char& c : errLower) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
            return errLower.find("unknown") != std::string::npos ||
                   errLower.find("unsupported") != std::string::npos ||
                   errLower.find("not implemented") != std::string::npos;
        };

        Check(isUnsupportedError("Unknown IPC action: taskqueue_changes"),
              "isUnsupportedError recognizes unknown action");
        Check(isUnsupportedError("unknown taskqueue action"),
              "isUnsupportedError recognizes unknown taskqueue action");
        Check(isUnsupportedError("unsupported operation"),
              "isUnsupportedError recognizes unsupported operation");
        Check(!isUnsupportedError("timeout waiting for pipe"),
              "isUnsupportedError does not treat timeout as unsupported");
        Check(!isUnsupportedError("connection closed"),
              "isUnsupportedError does not treat connection closed as unsupported");
        Check(!isUnsupportedError("database locked"),
              "isUnsupportedError does not treat transient database error as unsupported");
    }
}

int main() {
    SetConsoleOutputCP(CP_UTF8);
    wchar_t tmp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tmp);
    // PID plus start tick: Windows reuses PIDs, and a reused folder holds the queues of an older run.
    std::wstring dir = std::wstring(tmp) + L"pc_tq_smoke_" + std::to_wstring(GetCurrentProcessId()) +
                       L"_" + std::to_wstring(GetNowTickMs());
    CreateDirectoryW(dir.c_str(), nullptr);
    std::wstring env = L"HANCHO_LOG_DIR=" + dir;
    _wputenv(env.c_str());
    SetDataDirectoryOverride(dir);

    // --- JSON getters prefer the object's own key over a nested one -------------------------
    {
        // nlohmann sorts keys, so "bt" (with its own "id") comes before the job's "id".
        const std::string job =
            R"({"attempts":[{"id":"a1"}],"bt":{"id":"tree","node":"build","run":1},)"
            R"("id":"tree-build-1","note":"\"id\":\"fake\"","state":"running"})";
        Check(JsonGetString(job, "id", "") == "tree-build-1", "JsonGetString takes the top-level id");
        Check(JsonGetString(job, "node", "") == "build", "JsonGetString still finds a nested-only key");
        Check(JsonGetInt(job, "run", 0) == 1, "JsonGetInt still finds a nested-only key");
        // Callers cut the text at "bt":{ and read "id" from there; that must stay the tree's id.
        const size_t btPos = job.find("\"bt\":{");
        Check(JsonGetString(job.substr(btPos), "id", "") == "tree",
              "JsonGetString on a fragment cut at a nested object reads that object's key");
        Check(JsonGetString(job, "missing", "dflt") == "dflt", "JsonGetString default for a missing key");
    }

    // --- Dashboard window title ----------------------------------------------------------
    {
        const std::wstring defaultDir = GetDefaultLogsDirectoryWide();
        const std::wstring customDir = dir;

        Check(DashboardWindowTitle(defaultDir) == L"Hancho - " + defaultDir,
              "title includes the default data dir");
        Check(DashboardWindowTitle(customDir) == L"Hancho - " + customDir,
              "title includes the --data-dir override");

        const std::wstring title = DashboardWindowTitle(customDir);
        Check(DashboardTitleMatches(title, customDir), "title matches its data dir");
        Check(DashboardTitleMatches(title, customDir + L"\\"), "trailing separator is ignored");

        std::wstring slashed = customDir;
        for (wchar_t& ch : slashed) {
            if (ch == L'\\') ch = L'/';
        }
        Check(DashboardTitleMatches(title, slashed), "/ and \\ are equivalent");
        Check(DashboardTitleMatches(DashboardWindowTitle(slashed) + L"/", customDir),
              "title separators and trailing separator are ignored");

        std::wstring lowered = slashed, raised = slashed;
        for (wchar_t& ch : lowered) ch = static_cast<wchar_t>(std::towlower(ch));
        for (wchar_t& ch : raised) ch = static_cast<wchar_t>(std::towupper(ch));
        Check(DashboardTitleMatches(DashboardWindowTitle(lowered), raised),
              "matching ignores case");

        Check(!DashboardTitleMatches(title, defaultDir), "different data dir does not match");
        Check(DashboardTitleMatches(L"Hancho", defaultDir), "legacy title matches default data dir");
        Check(!DashboardTitleMatches(L"Hancho", customDir),
              "legacy title does not match an explicit data dir");
    }

    ProcessManager pm;
    TaskQueueManager tqm;
    tqm.SetProcessManager(&pm);
    pm.SetProcessFinishedCallback([&tqm](int pid, int ec, const std::string& kind) {
        tqm.OnProcessFinished(pid, ec, kind);
    });

    std::string guardMsg;
    Check(!CheckChainGuard("A && B", guardMsg), "chain guard rejects &&");
    Check(!CheckChainGuard("cmd /c \"A && B\"", guardMsg), "chain guard rejects cmd /c chain");
    Check(CheckChainGuard("A | B", guardMsg), "chain guard allows single pipe");
    Check(CheckChainGuard("run.exe \"x && y\"", guardMsg), "chain guard allows quoted operator");
    Check(!CheckChainGuard("while(-not (Test-Path X)){Start-Sleep 20}", guardMsg), "chain guard rejects wait loop");
    Check(!CheckChainGuard("powershell -Command \"a; b\"", guardMsg), "chain guard rejects powershell semicolon");
    Check(CheckChainGuard("powershell -Command \"Start-Sleep -Seconds 1; Write-Output x\"", guardMsg),
          "chain guard allows a trailing output statement");
    Check(CheckChainGuard("powershell -NoProfile -Command \"if (Test-Path X) { exit 1 }; Write-Output verified\"", guardMsg),
          "chain guard allows a block plus trailing output");
    Check(CheckChainGuard("powershell -Command \"a; Write-Output b; Write-Host c\"", guardMsg),
          "chain guard allows output-only statements after semicolons");
    Check(!CheckChainGuard("powershell -Command \"if (Test-Path X) { exit 1 }; Remove-Item Y\"", guardMsg),
          "chain guard rejects real work after a semicolon");
    Check(!CheckChainGuard("powershell -Command \"a; Write-Output b; c\"", guardMsg),
          "chain guard rejects when a later statement is work");
    Check(CheckChainGuard("powershell -Command \"Write-Output 'a;b'\"", guardMsg),
          "chain guard allows a semicolon inside a single-quoted string");
    Check(!CheckChainGuard("powershell -Command \"a; Write-Output b && Remove-Item c\"", guardMsg),
          "chain guard rejects && after trailing output statement");
    Check(!CheckChainGuard("powershell -Command \"a; Write-Output b\nRemove-Item c\"", guardMsg),
          "chain guard rejects newline work after trailing output statement");
    Check(!CheckChainGuard("powershell -Command \"Write-Output \\\"C:\\dir\\\\\"; Remove-Item x\"", guardMsg),
          "chain guard does not treat backslash before quote as escape in PowerShell");
    Check(!CheckChainGuard("powershell -Command \"if (Test-Path X) { exit 1 }; Write-Output \\\"C:\\dir\\\\\"; Remove-Item x\"", guardMsg),
          "chain guard tail check does not treat backslash before quote as escape in PowerShell");

    // --- TryParseSafeCommandChain -------------------------------------------------------------------
    {
        SafeChainNode tree;
        std::string reason;

        Check(TryParseSafeCommandChain("a.exe && b.exe \"x && y || z\" && c.exe", tree, reason),
              "safe chain parses pure && chain");
        Check(reason.empty(), "safe chain pure && has empty reason");
        Check(tree.kind == SafeChainNode::Kind::Sequence && tree.children.size() == 3,
              "pure && collapses into flat Sequence of 3");
        Check(tree.children[0].kind == SafeChainNode::Kind::Leaf && tree.children[0].command == "a.exe" &&
              tree.children[1].kind == SafeChainNode::Kind::Leaf &&
              tree.children[1].command == "b.exe \"x && y || z\"" &&
              tree.children[2].kind == SafeChainNode::Kind::Leaf && tree.children[2].command == "c.exe",
              "pure && preserves leaf commands including quoted operators");

        Check(TryParseSafeCommandChain("a.exe || b.exe || c.exe", tree, reason),
              "safe chain parses pure || chain");
        Check(tree.kind == SafeChainNode::Kind::Fallback && tree.children.size() == 3,
              "pure || collapses into flat Fallback of 3");
        Check(tree.children[0].command == "a.exe" && tree.children[1].command == "b.exe" &&
              tree.children[2].command == "c.exe",
              "pure || preserves leaf commands");

        Check(TryParseSafeCommandChain("a.exe && b.exe || c.exe", tree, reason),
              "safe chain parses mixed && then ||");
        Check(tree.kind == SafeChainNode::Kind::Fallback && tree.children.size() == 2 &&
              tree.children[0].kind == SafeChainNode::Kind::Sequence &&
              tree.children[0].children.size() == 2 &&
              tree.children[0].children[0].command == "a.exe" &&
              tree.children[0].children[1].command == "b.exe" &&
              tree.children[1].kind == SafeChainNode::Kind::Leaf &&
              tree.children[1].command == "c.exe",
              "a && b || c produces left-associative Fallback(Sequence(a, b), c)");

        Check(TryParseSafeCommandChain("a.exe || b.exe && c.exe", tree, reason),
              "safe chain parses mixed || then &&");
        Check(tree.kind == SafeChainNode::Kind::Sequence && tree.children.size() == 2 &&
              tree.children[0].kind == SafeChainNode::Kind::Fallback &&
              tree.children[0].children.size() == 2 &&
              tree.children[0].children[0].command == "a.exe" &&
              tree.children[0].children[1].command == "b.exe" &&
              tree.children[1].kind == SafeChainNode::Kind::Leaf &&
              tree.children[1].command == "c.exe",
              "a || b && c produces left-associative Sequence(Fallback(a, b), c)");

        Check(!TryParseSafeCommandChain("a.exe", tree, reason) && reason.empty(),
              "single command returns false with empty reason");

        const char* unsafeChains[] = {
            "cd build && a.exe",
            "set FOO=1 && a.exe",
            "pushd sub || a.exe",
            "a.exe ; b.exe",
            "a.exe & b.exe",
            "a.exe && ",
            "cmd /c \"a.exe && b.exe\"",
        };
        for (const char* cmd : unsafeChains) {
            Check(!TryParseSafeCommandChain(cmd, tree, reason) && !reason.empty(),
                  std::string("unsafe chain rejected with reason: ") + cmd);
        }

        Check(!CheckChainGuard("a.exe && b.exe", guardMsg),
              "existing CheckChainGuard still rejects &&");
        Check(!CheckChainGuard("a.exe || b.exe", guardMsg),
              "existing CheckChainGuard still rejects ||");
    }

    // --- dry-run validates the plan and leaves no state behind --------------------------------------
    {
        std::string dryErr;
        const std::string dryJobs = R"([
          {"id":"dry_a","command":"cmd /c exit 0","summary":"first step","timeoutSec":30,"estimateSec":10},
          {"id":"dry_b","command":"cmd /c exit 0","summary":"second step","timeoutSec":30,"estimateSec":20,
           "dependsOn":["dry_a"],"success":{"filesNewer":["out.txt"]}}
        ])";
        const std::string dryResp = tqm.TaskQueueAdd("dryq", dryJobs, 0, "", dryErr, "", "", true, true);
        Check(JsonGetBool(dryResp, "ok", false) && JsonGetBool(dryResp, "dryRun", false) &&
                  JsonGetBool(dryResp, "valid", true),
              "dry-run accepts a valid plan: " + dryErr);
        Check(GetState(tqm, "dry_a").empty(), "dry-run registers no job");
        nlohmann::json dry = nlohmann::json::parse(dryResp, nullptr, false);
        Check(dry.contains("jobs") && dry["jobs"].is_array() && dry["jobs"].size() == 2,
              "dry-run returns the normalized jobs");
        Check(dry.value("estimateSec", 0) == 30, "dry-run sums estimateSec");
        bool missingSuccess = false;
        for (const auto& w : dry.value("warnings", nlohmann::json::array())) {
            if (w.value("code", std::string()) == "missing-success-check" &&
                w.value("job", std::string()) == "dry_a") {
                missingSuccess = true;
            }
        }
        Check(missingSuccess, "dry-run warns about a job with only the exit-code success check");

        const std::string chainedDry =
            R"([{"id":"dry_c","command":"cmd /c exit 0 && cmd /c exit 0","summary":"chain","timeoutSec":10}])";
        const std::string badDry = tqm.TaskQueueAdd("dryq", chainedDry, 0, "", dryErr, "", "", true, true);
        Check(JsonGetBool(badDry, "ok", false) && JsonGetBool(badDry, "dryRun", false) &&
                  !JsonGetBool(badDry, "valid", true),
              "dry-run reports a chained command as invalid");
        nlohmann::json bad = nlohmann::json::parse(badDry, nullptr, false);
        Check(bad.contains("errors") && bad["errors"].is_array() && !bad["errors"].empty() &&
                  bad["errors"][0].value("code", std::string()) == "chained-command",
              "dry-run error carries the chained-command code");
        Check(GetState(tqm, "dry_c").empty(), "invalid dry-run registers no job");

        const std::string cascadeDry = R"([
          {"id":"dry_bad_dep","command":"cmd /c exit 0 && cmd /c exit 0","summary":"chain","timeoutSec":10},
          {"id":"dry_child","command":"cmd /c exit 0","summary":"child","timeoutSec":10,"dependsOn":["dry_bad_dep"]}
        ])";
        const std::string cascadeResp = tqm.TaskQueueAdd("dryq", cascadeDry, 0, "", dryErr, "", "", true, true);
        nlohmann::json cascade = nlohmann::json::parse(cascadeResp, nullptr, false);
        bool hasChainErr = false;
        bool hasSpuriousDepErr = false;
        for (const auto& e : cascade.value("errors", nlohmann::json::array())) {
            if (e.value("code", std::string()) == "chained-command" &&
                e.value("job", std::string()) == "dry_bad_dep") {
                hasChainErr = true;
            }
            if (e.value("code", std::string()) == "unknown-dependency" &&
                e.value("job", std::string()) == "dry_child") {
                hasSpuriousDepErr = true;
            }
        }
        Check(hasChainErr && !hasSpuriousDepErr,
              "dry-run does not emit spurious unknown-dependency when dependency failed in same request");
    }

    // --- Failure classifier (doc/obsoleted/design-v3.md 4.2-4.4) -------------------------------------
    // Rules are ordered and deterministic; every record must point at an event seq or log line.
    {
        auto makeBase = []() {
            TaskQueueFailureInput in;
            in.jobId = "J1";
            in.jobName = "build";
            in.taskqueue = "q";
            in.attempt = 1;
            in.maxAttempts = 2;
            in.expectedExitCode = 0;
            in.logFile = "C:/logs/J1.1.log";
            in.logText = "starting\nbuilding\nfinished\n";
            in.logFirstLine = 100;
            in.logLastLine = 102;
            in.eventsFile = "C:/logs/proc_1_build.events.jsonl";
            in.fallbackEventsFile = "C:/logs/taskqueue-q.events.jsonl";
            in.fallbackEventSeq = 42;
            in.nowEpochSec = 1794288000;
            return in;
        };
        auto event = [](const std::string& kind, uint64_t seq, const std::string& data) {
            return nlohmann::json::parse("{\"schema\":\"hancho.event/1\",\"seq\":" + std::to_string(seq) +
                                             ",\"ts\":\"2026-11-10T09:00:00Z\",\"kind\":\"" + kind +
                                             "\",\"data\":" + data + "}",
                                         nullptr, false);
        };
        auto classified = [&](const TaskQueueFailureInput& in, const std::string& cls,
                              const std::string& action) {
            TaskQueueFailureDiagnostic d = ClassifyTaskQueueFailure(in);
            Check(d.failureClass == cls, "classifier " + cls + " (got " + d.failureClass + ")");
            if (!action.empty()) {
                Check(d.suggestedAction == action,
                      "classifier " + cls + " action " + action + " (got " + d.suggestedAction + ")");
            }
            Check(!d.evidence.empty(), "classifier " + cls + " has evidence");
            bool points = true;
            for (const auto& e : d.evidence) {
                if (e.IsEvent()) {
                    if (e.events.empty() || e.seq == 0) points = false;
                } else if (e.IsLog()) {
                    if (e.log.empty() || e.line <= 0) points = false;
                } else {
                    points = false;
                }
            }
            Check(points, "classifier " + cls + " evidence names a seq or log line");
            Check(TaskQueueFailureDiagnosticToJson(d) ==
                      TaskQueueFailureDiagnosticToJson(ClassifyTaskQueueFailure(in)),
                  "classifier " + cls + " is deterministic");
            return d;
        };

        {
            // build_collision (card-task_38-GC-04): only C1083 "Permission denied" and LNK1104/LNK1181
            // on .obj/.lib count, and only when every error line is one of them.
            TaskQueueFailureInput in = makeBase();
            in.exitCode = 2;
            in.logText = "compiling a.cpp\n"
                         "a.cpp(1): fatal error C1083: Cannot open compiler generated file: 'x.obj': Permission denied\n"
                         "LINK : fatal error LNK1104: cannot open file 'app.obj'\n";
            in.logFirstLine = 100;
            in.logLastLine = 102;
            TaskQueueFailureDiagnostic d = classified(in, "build_collision", "retry");
            Check(d.failureClass != "permission_denied",
                  "build_collision: C1083 Permission denied is not permission_denied");
        }
        {
            // Mixed with a C2xxx error: not a collision, so the class is not build_collision.
            TaskQueueFailureInput in = makeBase();
            in.exitCode = 2;
            in.logText = "a.cpp(1): fatal error C1083: Cannot open compiler generated file: 'x.obj': Permission denied\n"
                         "a.cpp(3): error C2065: 'x': undeclared identifier\n";
            in.logFirstLine = 100;
            in.logLastLine = 101;
            TaskQueueFailureDiagnostic d = ClassifyTaskQueueFailure(in);
            Check(d.failureClass != "build_collision",
                  "build_collision: collision mixed with C2065 is not a collision (got " + d.failureClass + ")");
        }
        {
            // LNK1104 on an .exe is not a file-lock collision of an object or library.
            TaskQueueFailureInput in = makeBase();
            in.exitCode = 1120;
            in.logText = "LINK : fatal error LNK1104: cannot open file 'build\\Release\\app.exe'\n";
            in.logFirstLine = 100;
            in.logLastLine = 100;
            TaskQueueFailureDiagnostic d = ClassifyTaskQueueFailure(in);
            Check(d.failureClass != "build_collision",
                  "build_collision: LNK1104 on an .exe is not a collision (got " + d.failureClass + ")");
        }

        {
            TaskQueueFailureInput in = makeBase();
            in.launchFailed = true;
            in.logFile.clear();
            in.logText.clear();
            in.logLastLine = 0;
            in.checkDetail = "CreateProcess failed";
            auto d = classified(in, "launch_error", "fix_spec");
            Check(d.evidence.size() == 1 && d.evidence[0].IsEvent() && d.evidence[0].seq == 42,
                  "launch_error evidence falls back to the jobStarted event");
        }
        {
            TaskQueueFailureInput in = makeBase();
            in.endKind = "timed_out";
            in.timeoutSec = 90;
            in.elapsedSec = 91;
            in.events.push_back(event("tool.call", 1, R"({"activity":"build","target":"app"})"));
            in.lastActivity = "build";
            in.lastActivitySinceSec = 5;
            auto d = classified(in, "timeout", "raise_timeout");
            Check(d.evidence[0].IsLog() && d.evidence[0].line == 102, "timeout evidence is the last log line");
        }
        {
            // timeout stalled mid-run (sinceSec 50 > threshold 30) -> timeout with retry and nextSteps
            TaskQueueFailureInput in = makeBase();
            in.endKind = "timed_out";
            in.timeoutSec = 90;
            in.elapsedSec = 91;
            in.events.push_back(event("tool.call", 1, R"({"activity":"build","target":"app","tool":"compiler"})"));
            in.lastActivity = "build";
            in.lastActivitySinceSec = 50;
            auto d = classified(in, "timeout", "retry");
            Check(d.detail.value("stalled", false), "timeout stalled mid-run sets stalled detail");
            Check(d.detail.value("lastTool", "") == "compiler", "timeout stalled detail has lastTool");
            Check(!d.nextSteps.empty(), "timeout stalled has nextSteps");
            Check(d.evidence[0].IsEvent() && d.evidence[0].seq == 1, "timeout stalled evidence is the last event");
        }
        {
            TaskQueueFailureInput in = makeBase();
            in.endKind = "idle_timed_out";
            in.idleOutputSec = 60;
            in.idleCpuSec = 30;
            in.events.push_back(event("tool.call", 1, R"({"activity":"build","target":"app"})"));
            classified(in, "idle_stall", "retry");
        }
        // 090-1 hang diagnosis tests
        {
            // 0 events timeout -> startup_hang and NOT raise_timeout
            TaskQueueFailureInput in = makeBase();
            in.endKind = "timed_out";
            in.timeoutSec = 3600;
            in.elapsedSec = 3600;
            auto d = classified(in, "startup_hang", "retry_with_change");
            Check(d.suggestedAction != "raise_timeout", "0-event timeout does not suggest raise_timeout");
            Check(d.summary.find("3600 s") != std::string::npos, "startup_hang summary includes elapsed time");
            Check(d.confidence == "high", "startup_hang has high confidence");
            Check(!d.supervisorNote.empty(), "startup_hang carries supervisorNote");
            Check(d.supervisorNote.find("takeover") != std::string::npos, "supervisorNote mentions takeover");
        }
        {
            // Plain build job (no LLM worker) that times out with 0 events: a timeout, not a hang.
            TaskQueueFailureInput in = makeBase();
            in.llmWorker = false;
            in.endKind = "timed_out";
            in.timeoutSec = 900;
            in.elapsedSec = 900;
            auto d = classified(in, "timeout", "raise_timeout");
            Check(d.failureClass != "startup_hang", "plain build timeout with no events is not startup_hang");
        }
        {
            // llmWorker filled from a real job through FillFailureInputBase (no role: decided by the command).
            auto fromJob = [&](const std::string& command, const std::string& role) {
                TaskQueueJob job;
                job.id = "J-fill";
                job.name = "fill";
                job.taskqueue = "q";
                job.command = command;
                job.role = role;
                job.timeoutSec = 900;
                TaskQueueAttempt attempt;
                attempt.n = 1;
                TaskQueueFailureInput in = makeBase();
                FillFailureInputBase(in, job, attempt);
                in.endKind = "timed_out";
                in.timeoutSec = 900;
                in.elapsedSec = 900;
                return in;
            };
            {
                TaskQueueFailureInput in = fromJob("opencode run --model x/y hello", "");
                Check(in.llmWorker, "no role: opencode run is an LLM job");
                classified(in, "startup_hang", "retry_with_change");
            }
            {
                TaskQueueFailureInput in =
                    fromJob("tools\\ww\\ww-run.cmd card-1 -Main -Engine opencode -Model x/y -Root r", "");
                Check(in.llmWorker, "no role: wrapper with -Engine and -Model is an LLM job");
                classified(in, "startup_hang", "retry_with_change");
            }
            {
                TaskQueueFailureInput in =
                    fromJob("cmake --build C:/repo/.claude/worktrees/a/build --config Release", "");
                Check(!in.llmWorker, "no role: cmake under a .claude path is not an LLM job");
                classified(in, "timeout", "raise_timeout");
            }
            {
                TaskQueueFailureInput in = fromJob("build.cmd", "agent");
                Check(in.llmWorker, "role agent is an LLM job");
                classified(in, "startup_hang", "retry_with_change");
            }
        }
        {
            // Plain job that goes idle with 0 events: the idle class, not startup_hang.
            TaskQueueFailureInput in = makeBase();
            in.llmWorker = false;
            in.endKind = "idle_timed_out";
            in.idleOutputSec = 600;
            in.elapsedSec = 600;
            auto d = classified(in, "idle_stall", "retry");
            Check(d.failureClass != "startup_hang", "plain idle timeout with no events is not startup_hang");
        }
        {
            // LLM worker timed out with 0 events is still startup_hang (llmWorker defaults to true).
            TaskQueueFailureInput in = makeBase();
            in.llmWorker = true;
            in.endKind = "timed_out";
            in.timeoutSec = 5400;
            in.elapsedSec = 5400;
            classified(in, "startup_hang", "retry_with_change");
        }
        {
            // opencode without --model -> no_model in likelyCauses
            TaskQueueFailureInput in = makeBase();
            in.endKind = "timed_out";
            in.timeoutSec = 60;
            in.command = "opencode run \"Execute card.md\"";
            auto d = classified(in, "startup_hang", "retry_with_change");
            bool foundNoModel = false;
            for (const auto& c : d.likelyCauses) {
                if (c.id == "no_model") foundNoModel = true;
            }
            Check(foundNoModel, "opencode without --model reports no_model likelyCause");
        }
        {
            // nextSteps head changes with attempt count:
            // 1st attempt: retry
            TaskQueueFailureInput in1 = makeBase();
            in1.endKind = "timed_out";
            in1.attempt = 1;
            auto d1 = classified(in1, "startup_hang", "retry_with_change");
            Check(!d1.nextSteps.empty() && d1.nextSteps[0].action == "retry" && d1.nextSteps[0].change.is_null(),
                  "attempt 1 nextSteps head is retry unchanged");

            // 2nd attempt: retry with change and needsApproval
            TaskQueueFailureInput in2 = makeBase();
            in2.endKind = "timed_out";
            in2.attempt = 2;
            in2.command = "opencode run \"card\"";
            auto d2 = classified(in2, "startup_hang", "retry_with_change");
            Check(!d2.nextSteps.empty() && d2.nextSteps[0].action == "retry" &&
                  d2.nextSteps[0].change.is_object() && d2.nextSteps[0].needsApproval,
                  "attempt 2 nextSteps head is retry with change and needsApproval");

            // 3rd attempt: escalate
            TaskQueueFailureInput in3 = makeBase();
            in3.endKind = "timed_out";
            in3.attempt = 3;
            auto d3 = classified(in3, "startup_hang", "retry_with_change");
            Check(!d3.nextSteps.empty() && d3.nextSteps[0].action == "escalate" && !d3.nextSteps[0].question.empty(),
                  "attempt 3 nextSteps head is escalate with question");
        }
        {
            // 090-2: startup_timed_out classified as startup_hang with detail.idleFirstEventSec and processTree
            TaskQueueFailureInput in = makeBase();
            in.endKind = "startup_timed_out";
            in.idleFirstEventSec = 180;
            in.processTree = nlohmann::json::array({
                {{"name", "claude.exe"}, {"pid", 1234}, {"cpuSec", 0.5}}
            });
            auto d = classified(in, "startup_hang", "retry_with_change");
            Check(d.summary.find("180 s") != std::string::npos, "startup_timed_out summary mentions 180 s");
            Check(d.detail.value("endKind", "") == "startup_timed_out", "diagnostic detail carries endKind");
            Check(d.detail.value("idleFirstEventSec", 0) == 180, "diagnostic detail carries idleFirstEventSec");
            Check(d.detail.contains("processTree") && d.detail["processTree"].is_array() && d.detail["processTree"].size() == 1,
                  "diagnostic detail carries processTree snapshot");
            Check(d.detail["processTree"][0]["name"] == "claude.exe", "processTree snapshot item preserved");
        }
        {
            TaskQueueFailureInput in = makeBase();
            in.cancelled = true;
            in.endKind = "killed";
            classified(in, "killed", "human");
        }
        {
            TaskQueueFailureInput in = makeBase();
            in.interrupted = true;
            in.endKind = "killed";
            classified(in, "killed", "retry");
        }
        {
            TaskQueueFailureInput in = makeBase();
            in.endKind = "failed";
            in.exitCode = 1;
            in.events.push_back(event("rate_limit", 77,
                R"({"status":"rejected","window":"five_hour","utilization":1.0,"resetsAt":1794290000})"));
            auto d = classified(in, "rate_limited", "retry_after");
            Check(!d.retryAt.empty(), "rate_limited carries retryAt");
            Check(d.detail.value("window", std::string()) == "five_hour", "rate_limited detail names the window");
            Check(d.evidence[0].IsEvent() && d.evidence[0].seq == 77, "rate_limited evidence is the event seq");
        }
        {
            // 2026-12-23: a tool output or raw event line mentioning rate_limit_event /
            // rateLimitType is not evidence that the provider rejected the run.
            TaskQueueFailureInput in = makeBase();
            in.engine = "claude";
            in.endKind = "failed";
            in.exitCode = 1;
            in.logText =
                R"(tool: {"type":"rate_limit_event","rate_limit_info":{"status":"allowed","rateLimitType":"five_hour"}})" "\n"
                "rateLimitType: allowed\n"
                "rate_limit_event\n";
            auto d = ClassifyTaskQueueFailure(in);
            Check(d.failureClass != "rate_limited",
                  "2026-12-23: rate_limit_event/rateLimitType tool output is not rate_limited (got " +
                      d.failureClass + ")");
            in.logText = "Error: rate limit exceeded (429)\n";
            auto logDiag = classified(in, "rate_limited", "retry_after");
            Check(logDiag.detail.value("source", std::string()) == "log",
                  "2026-12-23: a real rate-limit error line is still classified from the log");
        }
        {
            // GC-02: log-wording rules apply only to LLM worker jobs. A failed plain test job
            // whose passing test names mention rate_limit must stay exit_nonzero.
            TaskQueueFailureInput in = makeBase();
            in.command = "cmd /c build\\Release\\taskqueue_smoke.exe";
            in.endKind = "failed";
            in.exitCode = 1;
            in.logText = "[PASS] halves to 2 on rate_limit\n[PASS] rate_limited\n";
            auto d = ClassifyTaskQueueFailure(in);
            Check(d.failureClass == "exit_nonzero",
                  "GC-02: plain job with rate_limit wording in log is exit_nonzero (got " +
                      d.failureClass + ")");
            Check(d.suggestedAction == "retry", "GC-02: plain job keeps the exit_nonzero action");
        }
        {
            TaskQueueFailureInput in = makeBase();
            in.command = "cmd /c build\\Release\\smoke.exe";
            in.endKind = "failed";
            in.exitCode = 1;
            in.logText = "Error: authentication failed\n";
            auto d = ClassifyTaskQueueFailure(in);
            Check(d.failureClass == "exit_nonzero",
                  "GC-02: plain job with auth wording in log is exit_nonzero (got " +
                      d.failureClass + ")");
        }
        {
            TaskQueueFailureInput in = makeBase();
            in.endKind = "failed";
            in.exitCode = 1;
            in.events.push_back(event("error", 78, R"({"message":"Invalid API key provided"})"));
            auto d = classified(in, "auth_error", "human");
            Check(d.evidence[0].IsEvent() && d.evidence[0].seq == 78, "auth_error evidence is the event seq");
        }
        {
            // 102-2: a structured class wins even when the wording matches no built-in pattern.
            TaskQueueFailureInput in = makeBase();
            in.endKind = "failed";
            in.exitCode = 1;
            in.events.push_back(event("error", 80,
                R"({"message":"Your session has expired, sign in again","class":"auth_error","httpStatus":401})"));
            auto d = classified(in, "auth_error", "human");
            Check(d.detail.value("rule", std::string()) == "structured.auth_error", "structured auth_error names its rule");
            Check(d.detail.value("httpStatus", 0) == 401, "structured auth_error carries httpStatus");
        }
        {
            // 102-2: a structured provider_down outranks a quota line in the same events.
            TaskQueueFailureInput in = makeBase();
            in.endKind = "failed";
            in.exitCode = 1;
            in.events.push_back(event("error", 81, R"({"message":"quota exceeded","class":"provider_down","httpStatus":503})"));
            classified(in, "provider_down", "retry");
        }
        {
            TaskQueueFailureInput in = makeBase();
            in.endKind = "completed";
            in.events.push_back(event("run.ended", 79, R"({"status":"error","permissionDenials":3})"));
            classified(in, "permission_denied", "fix_spec");
        }
        // 2026-11-23 lineage-100-1-test-1: a plain job whose output prints job JSON with the
        // key "on_permission_denied" failed and was parked as permission_denied. The log-line
        // permission rule is word-bounded and only applies to LLM worker jobs.
        {
            TaskQueueFailureInput in = makeBase();
            in.command = "build\\Release\\taskqueue_smoke.exe";
            in.endKind = "failed";
            in.exitCode = 1;
            in.logText = "[PASS] job json {\"on_permission_denied\":\"\"}\n[FAIL] something else\n";
            auto d = ClassifyTaskQueueFailure(in);
            Check(d.failureClass != "permission_denied",
                  "plain job log with on_permission_denied is not permission_denied (got " + d.failureClass + ")");
            in.logText = "Error: Permission denied\n";
            Check(ClassifyTaskQueueFailure(in).failureClass != "permission_denied",
                  "plain job log wording alone does not park the job as permission_denied");
        }
        {
            TaskQueueFailureInput in = makeBase();
            in.engine = "claude";
            in.endKind = "failed";
            in.exitCode = 1;
            in.logText = "[PASS] job json {\"on_permission_denied\":\"\"}\n";
            Check(ClassifyTaskQueueFailure(in).failureClass != "permission_denied",
                  "worker log key on_permission_denied is not a permission denial");
            in.logText = "starting\nError: Permission denied: C:/secret/file.txt\nfinished\n";
            auto d = classified(in, "permission_denied", "fix_spec");
            Check(d.detail.value("source", std::string()) == "log", "worker permission denial source is the log");
            bool pointsAtLine = false;
            for (const auto& e : d.evidence) {
                if (e.IsLog() && e.line == 101) pointsAtLine = true;
            }
            Check(pointsAtLine, "worker permission denial evidence names the log line");
        }
        {
            TaskQueueFailureInput in = makeBase();
            in.endKind = "completed";
            in.events.push_back(event("run.ended", 80, R"({"status":"completed","stopReason":"max_turns"})"));
            classified(in, "turn_or_context_limit", "escalate");
        }
        {
            TaskQueueFailureInput in = makeBase();
            in.endKind = "failed";
            in.exitCode = static_cast<int>(0xC0000005u);
            auto d = classified(in, "crash", "retry");
            Check(d.detail.value("exitCodeHex", std::string()) == "0xC0000005", "crash detail names the exit code");
        }
        {
            TaskQueueFailureInput in = makeBase();
            in.endKind = "failed";
            in.exitCode = 1;
            for (int i = 0; i < 3; ++i) {
                std::string id = "t" + std::to_string(i);
                in.events.push_back(event("tool.call", 90 + i * 2,
                    "{\"tool\":\"Bash\",\"activity\":\"command\",\"toolUseId\":\"" + id + "\"}"));
                in.events.push_back(event("tool.result", 91 + i * 2,
                    "{\"ok\":false,\"toolUseId\":\"" + id + "\",\"error\":\"boom\"}"));
            }
            auto d = classified(in, "tool_error_loop", "escalate");
            Check(d.detail.value("tool", std::string()) == "Bash", "tool_error_loop names the tool");
        }
        {
            TaskQueueFailureInput in = makeBase();
            in.endKind = "completed";
            in.success = false;
            in.checkDetail = "missing file: report.md";
            in.events.push_back(event("plan", 96,
                R"({"items":[{"content":"a","status":"completed"},{"content":"b","status":"pending"}]})"));
            classified(in, "incomplete", "retry");
        }
        {
            TaskQueueFailureInput in = makeBase();
            in.endKind = "completed";
            in.success = false;
            in.checkDetail = "missing file: report.md";
            auto d = classified(in, "success_check_failed", "retry");
            Check(d.detail.value("condition", std::string()) == "filesNewer",
                  "success_check_failed names the failed condition");
            Check(d.detail.value("exitCode", -1) == 0, "success_check_failed records exit code 0");
        }
        {
            TaskQueueFailureInput in = makeBase();
            in.endKind = "completed";
            in.success = false;
            in.checkDetail = "content_regex did not match: report.md";
            in.reportStatus = "BLOCKED";
            auto d = classified(in, "success_check_failed", "retry");
            Check(d.detail.value("reportStatus", std::string()) == "BLOCKED",
                  "success_check_failed keeps the report's BLOCKED status");
            Check(d.summary.find("BLOCKED") != std::string::npos,
                  "summary names the BLOCKED report status");
        }
        {
            TaskQueueFailureInput in = makeBase();
            in.endKind = "failed";
            in.exitCode = 3;
            auto d = classified(in, "exit_nonzero", "retry");
            Check(d.detail.value("exitCode", 0) == 3, "exit_nonzero detail carries the exit code");
        }
        {
            TaskQueueFailureInput in = makeBase();
            in.blockKind = "dependency";
            in.blockedBy = "A";
            classified(in, "dependency_blocked", "human");
        }
        {
            TaskQueueFailureInput in = makeBase();
            in.blockKind = "resource";
            in.blockedBy = "W1";
            in.blockedResource = "shared.txt";
            classified(in, "resource_conflict", "human");
        }
        {
            TaskQueueFailureInput in = makeBase();
            classified(in, "unknown", "retry");
        }
        // External rules from failure-rules.json (doc/obsoleted/design-v3.md 4.4).
        {
            TaskQueueFailureInput in = makeBase();
            in.jobName = "lint";
            in.endKind = "failed";
            in.exitCode = 2;
            in.logText = "lint: 3 problems\n";
            in.logFirstLine = 100;
            in.logLastLine = 100;
            TaskQueueFailureRule rule;
            rule.failureClass = "lint_error";
            rule.summary = "lint reported problems";
            rule.suggestedAction = "fix_spec";
            rule.jobNames = {"lint"};
            rule.exitCodes = {2};
            rule.logRegex = "(?i)lint: \\d+ problems";
            in.externalRules.push_back(rule);
            auto d = classified(in, "lint_error", "fix_spec");
            Check(d.confidence == "high", "external rule keeps its default high confidence");
            Check(d.summary == "lint reported problems", "external rule summary is used");
            Check(d.detail.value("external", false), "external rule is marked in detail");
            Check(d.evidence.size() == 1 && d.evidence[0].IsLog() && d.evidence[0].line == 100,
                  "external logRegex names the matched log line");
        }
        {
            // An external rule with the same class wins over the built-in chain.
            TaskQueueFailureInput in = makeBase();
            in.jobName = "lint";
            in.endKind = "failed";
            in.exitCode = 2;
            TaskQueueFailureRule rule;
            rule.failureClass = "exit_nonzero";
            rule.summary = "lint stop";
            rule.suggestedAction = "fix_spec";
            rule.jobNames = {"lint"};
            rule.exitCodes = {2};
            in.externalRules.push_back(rule);
            auto d = classified(in, "exit_nonzero", "fix_spec");
            Check(d.summary == "lint stop", "external rule overrides a built-in class");
            Check(d.detail.value("rule", std::string()) == "external.exit_nonzero",
                  "override records the external rule name");
        }
        {
            // Content rules can look at normalized events, and a bad regex simply misses.
            TaskQueueFailureInput in = makeBase();
            in.endKind = "failed";
            in.exitCode = 1;
            in.events.push_back(event("error", 88, R"({"message":"Quota exceeded for this window"})"));
            TaskQueueFailureRule good;
            good.failureClass = "quota_window";
            good.suggestedAction = "human";
            good.eventKind = "error";
            good.eventRegex = "(?i)quota exceeded";
            TaskQueueFailureRule bad;
            bad.failureClass = "never";
            bad.logRegex = "(";
            in.externalRules = {bad, good};
            auto d = classified(in, "quota_window", "human");
            Check(d.evidence.size() == 1 && d.evidence[0].IsEvent() && d.evidence[0].seq == 88,
                  "external eventRegex points at the event seq");

            TaskQueueFailureInput fallback = makeBase();
            fallback.endKind = "failed";
            fallback.exitCode = 3;
            fallback.externalRules = {bad};
            classified(fallback, "exit_nonzero", "retry");
        }
        // The LLM guess is advisory only (doc/obsoleted/design-v3.md 4.4).
        {
            TaskQueueFailureInput in = makeBase();
            auto d = ClassifyTaskQueueFailure(in);
            Check(TaskQueueFailureNeedsLlmGuess(d), "unknown asks for an optional LLM guess");
            std::string packet = BuildTaskQueueFailureEscalationPacket(in, d);
            Check(!packet.empty() && packet.find("\"log\"") != std::string::npos &&
                      packet.find("building") != std::string::npos,
                  "escalation packet carries the log tail");
            Check(packet.find("\"attempt\"") != std::string::npos &&
                      packet.find("\"events\"") != std::string::npos,
                  "escalation packet carries attempt info and the event tail");
            std::string err;
            Check(ApplyTaskQueueFailureLlmGuess(d,
                      R"({"class":"flaky_network","summary":"DNS hiccup","action":"human","rationale":"resolver timeout"})",
                      &err),
                  "a valid escalate answer is applied");
            Check(d.failureClass == "unknown" && d.confidence == "low" && d.suggestedAction == "retry",
                  "the LLM guess does not replace the deterministic fields");
            Check(d.llmGuess.Present() && d.llmGuess.confidence == "low" &&
                      d.llmGuess.failureClass == "flaky_network" && d.llmGuess.source == "escalate",
                  "the LLM guess lives in the low-confidence reference field");
            std::string json = TaskQueueFailureDiagnosticToJson(d);
            Check(json.find("\"llmGuess\"") != std::string::npos &&
                      json.find("\"confidence\":\"low\"") != std::string::npos,
                  "the reference field is serialized as low confidence");
            std::string before = json;
            Check(!ApplyTaskQueueFailureLlmGuess(d, "not json", &err),
                  "an invalid escalate answer is ignored");
            Check(TaskQueueFailureDiagnosticToJson(d) == before,
                  "an invalid escalate answer leaves the diagnostic unchanged");

            TaskQueueFailureInput decided = makeBase();
            decided.endKind = "failed";
            decided.exitCode = 3;
            auto high = ClassifyTaskQueueFailure(decided);
            Check(!TaskQueueFailureNeedsLlmGuess(high), "a decided failure does not ask the LLM");
            Check(BuildTaskQueueFailureEscalationPacket(decided, high).empty(),
                  "a decided failure has no escalation packet");
            Check(!ApplyTaskQueueFailureLlmGuess(high, R"({"class":"crash"})", &err),
                  "an LLM guess is refused when the deterministic rules decided");

            TaskQueueFailureInput withGuess = makeBase();
            withGuess.llmGuessJson = R"({"class":"flaky_network","summary":"DNS hiccup"})";
            auto attached = ClassifyTaskQueueFailure(withGuess);
            Check(attached.failureClass == "unknown" && attached.llmGuess.Present() &&
                      attached.llmGuess.confidence == "low",
                  "an answer supplied on the input feeds only the advisory field");
        }
    }

    {
        // 091-7 (1): a denied tool call outranks a rate-limit log line (the 090-2/090-3
        // misdiagnosis), and its evidence names the tool, target and engine.
        auto base = []() {
            TaskQueueFailureInput in;
            in.jobId = "0917";
            in.jobName = "worker";
            in.taskqueue = "q";
            in.attempt = 1;
            in.maxAttempts = 2;
            in.expectedExitCode = 0;
            in.eventsFile = "C:/logs/proc_0917.events.jsonl";
            in.logFile = "C:/logs/0917.1.log";
            in.logText = "usage limit reached; too many requests (429)\n";
            in.logFirstLine = 10;
            in.logLastLine = 10;
            in.fallbackEventsFile = "C:/logs/taskqueue-q.events.jsonl";
            in.fallbackEventSeq = 9;
            in.nowEpochSec = 1794288000;
            return in;
        };
        auto ev = [](const std::string& kind, uint64_t seq, const std::string& data,
                     const std::string& agent = "") {
            std::string s = "{\"schema\":\"hancho.event/1\",\"seq\":" + std::to_string(seq) +
                            ",\"ts\":\"2026-11-19T09:00:00Z\",\"kind\":\"" + kind +
                            "\",\"data\":" + data;
            if (!agent.empty()) s += ",\"agent\":{\"sessionId\":\"" + agent + "\"}";
            return nlohmann::json::parse(s + "}", nullptr, false);
        };
        TaskQueueFailureInput in = base();
        in.engine = "opencode";
        in.events.push_back(ev("tool.call", 1,
            R"({"tool":"read","toolUseId":"u1","activity":"read","target":"C:/Users/x/.config/opencode/AGENTS.md"})",
            "sess-1"));
        in.events.push_back(ev("tool.result", 2,
            R"({"toolUseId":"u1","ok":false,"error":"Error: The user has specified a rule which prevents you from using this specific tool call."})"));
        auto d = ClassifyTaskQueueFailure(in);
        Check(d.failureClass == "permission_denied",
              "opencode denial beats the rate-limit log line (got " + d.failureClass + ")");
        Check(d.detail.value("source", std::string()) == "event", "denial source is the tool result");
        Check(d.detail["permission"].value("tool", std::string()) == "read", "evidence tool recorded");
        Check(d.detail["permission"].value("target", std::string()).find("AGENTS.md") != std::string::npos,
              "evidence target recorded");
        Check(d.detail["permission"].value("engine", std::string()) == "opencode", "evidence engine recorded");
        Check(!d.evidence.empty() && d.evidence[0].tool == "read" &&
                  d.evidence[0].target.find("AGENTS.md") != std::string::npos &&
                  d.evidence[0].engine == "opencode",
              "evidence carries {tool, target, engine}");
        bool hasFix = false, hasPermit = false, hasEscalate = false;
        for (const auto& s : d.nextSteps) {
            if (s.action == "fix_spec") hasFix = true;
            if (s.action == "permit_request") hasPermit = true;
            if (s.action == "escalate") hasEscalate = true;
        }
        Check(hasFix && hasPermit && hasEscalate, "three nextSteps: fix / permit request / escalate");
        Check(TaskQueueFailureDiagnosticToJson(d).find("permit_request") != std::string::npos,
              "nextSteps are serialized for BT / triage");

        // The 2026-11-19 literal wording from the design is recognized too.
        TaskQueueFailureInput other = base();
        other.events.push_back(ev("tool.result", 3,
            R"({"toolUseId":"u2","ok":false,"error":"The user rejected permission to use this specific tool call."})"));
        Check(ClassifyTaskQueueFailure(other).failureClass == "permission_denied",
              "design's rejection wording is recognized");

        // 101-2: HANCHO-RESULT: root_cause_not_found at line start only.
        TaskQueueFailureInput rcnf = base();
        rcnf.endKind = "failed";
        rcnf.exitCode = 1;
        rcnf.logText = "investigating...\nHANCHO-RESULT: root_cause_not_found\n";
        auto rcnfDiag = ClassifyTaskQueueFailure(rcnf);
        Check(rcnfDiag.failureClass == "root_cause_not_found",
              "101-2: marker line classifies as root_cause_not_found");
        Check(rcnfDiag.confidence == "high" && rcnfDiag.suggestedAction == "retry",
              "101-2: root_cause_not_found has high confidence and retry action");

        TaskQueueFailureInput rcnfJson = base();
        rcnfJson.endKind = "failed";
        rcnfJson.exitCode = 1;
        rcnfJson.logText = R"({"type":"assistant","text":"HANCHO-RESULT: root_cause_not_found"})" "\n";
        Check(ClassifyTaskQueueFailure(rcnfJson).failureClass == "exit_nonzero",
              "101-2: marker inside JSON string does not trigger root_cause_not_found");

        // 091-7 (5)/(6): the pure hold/resume decision.
        Check(PlanPermissionHandling(d, "sess-1", 0, 2, "q", "").resume,
              "first denial resumes the same session");
        PermissionHoldPlan held = PlanPermissionHandling(d, "sess-1", 2, 2, "q", "");
        Check(held.wait && held.kind == "read_path" && held.scope == "taskqueue:q" &&
                  !held.permitId.empty(),
              "after the resume limit the denial waits for a permit");
        Check(!PlanPermissionHandling(d, "sess-1", 0, 2, "q", "fail").resume &&
                  !PlanPermissionHandling(d, "sess-1", 0, 2, "q", "fail").wait,
              "onPermissionDenied=fail neither resumes nor holds");
        Check(TaskQueueStateFromString("waitingForPermit") == TaskQueueState::WaitingForPermit &&
                  TaskQueueStateToString(TaskQueueState::WaitingForPermit) == "waitingForPermit",
              "waitingForPermit round-trips through the state enum");
        TaskQueueRunJob runJob;
        runJob.id = "0917"; runJob.state = "waitingForPermit";
        Check(runJob.Unfinished(), "waitingForPermit is not a terminal run state");
    }

    {
        // Retry policy by failure class (doc/obsoleted/design-v3.md 4.5).
        auto decide = [](const TaskQueueJob& job, const std::string& cls, int counted,
                         bool allowWait = true) {
            return DecideTaskQueueRetry(job, cls, counted, allowWait);
        };
        TaskQueueJob job;
        job.maxAttempts = 3;
        job.retry.configured = true;
        job.retry.on = {"idle_stall", "exit_nonzero", "incomplete"};
        job.retry.never = {"auth_error", "permission_denied"};
        job.retry.waitForRateLimit = true;
        Check(decide(job, "timeout", 1).action == TaskQueueRetryAction::GiveUp,
              "retry.on excludes timeout, so it does not retry");
        Check(decide(job, "exit_nonzero", 1).action == TaskQueueRetryAction::Retry,
              "retry.on allows exit_nonzero");
        Check(decide(job, "auth_error", 1).action == TaskQueueRetryAction::GiveUp,
              "retry.never stops auth_error");
        Check(decide(job, "auth_error", 1).consumesAttempt, "a refused class still counts");
        {
            auto d = decide(job, "rate_limited", 1);
            Check(d.action == TaskQueueRetryAction::WaitForRateLimit && !d.consumesAttempt,
                  "rate_limited waits until the reset and does not use up maxAttempts");
        }
        job.retry.never.push_back("rate_limited");
        Check(decide(job, "rate_limited", 1).action == TaskQueueRetryAction::GiveUp,
              "retry.never wins over waitForRateLimit");
        job.retry.never.pop_back();
        job.retry.waitForRateLimit = false;
        Check(decide(job, "rate_limited", 1).action == TaskQueueRetryAction::GiveUp,
              "without waitForRateLimit an ungranted rate_limited fails");
        Check(decide(job, "rate_limited", 1, false).action == TaskQueueRetryAction::GiveUp,
              "after defer.limit an ungranted rate_limited fails");
        job.retry.on.push_back("rate_limited");
        Check(decide(job, "rate_limited", 1).action == TaskQueueRetryAction::Retry,
              "rate_limited may be retried immediately when retry.on grants it");
        Check(decide(job, "rate_limited", 1, false).action == TaskQueueRetryAction::Retry,
              "after defer.limit rate_limited follows retry.on");
        Check(decide(job, "exit_nonzero", 3).action == TaskQueueRetryAction::GiveUp,
              "retry.on still stops at maxAttempts");
        Check(decide(job, "startup_hang", 1).action == TaskQueueRetryAction::Retry,
              "startup_hang retries like idle_stall when retry.on lists idle_stall");
        {
            TaskQueueJob neverHang = job;
            neverHang.retry.on.clear();
            neverHang.retry.never = {"idle_stall"};
            Check(decide(neverHang, "startup_hang", 1).action == TaskQueueRetryAction::GiveUp,
                  "retry.never on idle_stall also blocks startup_hang");
        }
        {
            TaskQueueJob onlyNever;
            onlyNever.maxAttempts = 2;
            onlyNever.retry.configured = true;
            onlyNever.retry.never = {"auth_error"};
            Check(decide(onlyNever, "timeout", 1).action == TaskQueueRetryAction::Retry,
                  "an empty retry.on allows every class except retry.never");
            Check(decide(onlyNever, "auth_error", 1).action == TaskQueueRetryAction::GiveUp,
                  "retry.never alone still blocks auth_error");
        }
        {
            TaskQueueJob legacy;
            legacy.maxAttempts = 2;
            Check(decide(legacy, "timeout", 1).action == TaskQueueRetryAction::Retry,
                  "without retry, timeout retries like before");
            Check(decide(legacy, "auth_error", 1).action == TaskQueueRetryAction::Retry,
                  "without retry, auth_error retries like before");
            Check(decide(legacy, "rate_limited", 1).action == TaskQueueRetryAction::Retry &&
                      decide(legacy, "rate_limited", 1).consumesAttempt,
                  "without retry, rate_limited is an ordinary retry");
            Check(decide(legacy, "timeout", 2).action == TaskQueueRetryAction::GiveUp,
                  "without retry, maxAttempts still applies");
        }
        {
            // RL-02: a rate-limit reset time is wall-clock (epoch) and must be converted to the
            // tick clock. Fixed epoch values keep this deterministic.
            const int64_t nowTick = 5000;
            const int64_t nowEpoch = 1800000000000LL;  // 2027-01-15, ms
            const int64_t resetIn5s = 1800000005LL;    // epoch seconds, 5 s ahead
            const int64_t resetPast = 1800000000LL - 60; // epoch seconds, 60 s ago
            const int64_t known = RateLimitRetryAtTickMs(nowTick, nowEpoch, resetIn5s, 60);
            const int64_t wait = known - nowTick;
            Check(wait >= 34000 && wait <= 36000,
                  "RL-02: known reset 5 s away + 30 s margin waits about 35 s (got " +
                      std::to_string(wait) + " ms)");
            Check(RateLimitRetryAtTickMs(nowTick, nowEpoch, resetPast, 60) == nowTick,
                  "RL-02: a reset time already past makes the job ready at once");
            Check(RateLimitRetryAtTickMs(nowTick, nowEpoch, 0, 20) == nowTick + 20000,
                  "RL-02: unknown reset time still waits defer.delaySec");
        }
        {
            // 040 + 041: the classifier's rate_limited class drives the wait decision even
            // when the attempt count has already reached maxAttempts.
            TaskQueueFailureInput in;
            in.jobId = "RL";
            in.jobName = "build";
            in.taskqueue = "q";
            in.attempt = 1;
            in.maxAttempts = 1;
            in.expectedExitCode = 0;
            in.endKind = "failed";
            in.exitCode = 1;
            in.nowEpochSec = 1794288000;
            in.eventsFile = "C:/logs/proc_9_build.events.jsonl";
            in.logFile = "C:/logs/RL.1.log";
            in.logText = "rate limit rejected\n";
            in.logFirstLine = 1;
            in.logLastLine = 1;
            in.events.push_back(nlohmann::json::parse(
                R"({"schema":"hancho.event/1","seq":7,"ts":"2026-11-10T09:00:00Z","kind":"rate_limit",)"
                R"("data":{"status":"rejected","window":"five_hour","resetsAt":1794293000}})",
                nullptr, false));
            TaskQueueFailureDiagnostic diag = ClassifyTaskQueueFailure(in);
            Check(diag.failureClass == "rate_limited", "040 diagnosis feeds the retry policy");
            TaskQueueJob rlJob;
            rlJob.maxAttempts = 1;
            rlJob.retry.configured = true;
            rlJob.retry.waitForRateLimit = true;
            auto d = decide(rlJob, diag.failureClass, 1);
            Check(d.action == TaskQueueRetryAction::WaitForRateLimit && !d.consumesAttempt,
                  "a classified rate_limited waits even at maxAttempts");
        }
    }

    std::string err;
    std::string jobs = R"([
      {"id":"A","command":"cmd /c exit 0","summary":"A ok","timeout_sec":30},
      {"id":"B","command":"cmd /c exit 0","summary":"B after A","timeout_sec":30,"depends_on":["A"]},
      {"id":"C","command":"cmd /c exit 1","summary":"C fails","timeout_sec":30,"max_attempts":1}
    ])";
    std::string addResp = tqm.TaskQueueAdd("main", jobs, 0, "", err);
    Check(JsonGetBool(addResp, "ok", false), "taskqueue_add ok: " + err);

    {
        // hidden is a caller's choice: the queue must preserve it (the dashboard has a
        // "Show hidden tasks" option). Internal jobs use the same field.
        std::string hiddenErr;
        std::string hiddenResp = tqm.TaskQueueAdd("hiddenq",
            R"([{"id":"HID","command":"cmd /c exit 0","summary":"hidden job","timeout_sec":30,"hidden":true}])",
            0, "", hiddenErr);
        std::string hiddenJob = tqm.TaskQueueGet("HID", false, 0, hiddenErr);
        Check(JsonGetBool(hiddenResp, "ok", false) &&
              hiddenJob.find("\"hidden\":true") != std::string::npos,
              "taskqueue_add keeps hidden=true");
    }

    Check(WaitForState(tqm, "A", "succeeded", 20000), "A succeeded");
    Check(WaitForState(tqm, "B", "succeeded", 20000), "B succeeded after A");
    Check(WaitForState(tqm, "C", "failed", 20000), "C failed");

    {
        // Every failed attempt carries a diagnostic that points back at its evidence.
        auto cj = ParseJobJson(tqm.TaskQueueGet("C", false, 0, err));
        bool hasAttempt = cj.is_object() && cj.contains("attempts") &&
                          cj["attempts"].is_array() && !cj["attempts"].empty();
        Check(hasAttempt, "C has an attempt record");
        if (hasAttempt) {
            const auto& attempt = cj["attempts"][0];
            Check(attempt.contains("failure") && attempt["failure"].is_object(),
                  "C attempt carries a diagnosis");
            if (attempt.contains("failure") && attempt["failure"].is_object()) {
                const auto& f = attempt["failure"];
                Check(f.value("class", std::string()) == "exit_nonzero",
                      "C attempt diagnosed as exit_nonzero: " + f.dump());
                Check(f.contains("evidence") && f["evidence"].is_array() && !f["evidence"].empty(),
                      "C diagnosis carries evidence");
                if (f.contains("evidence") && !f["evidence"].empty()) {
                    const auto& e = f["evidence"][0];
                    Check(e.contains("log") && e.value("line", 0) > 0,
                          "C evidence points at a log line: " + e.dump());
                }
            }
        }
        std::string events = ReadFileUtf8Wide(TaskQueueManager::GetTaskEventsFileWide("main"));
        Check(events.find("\"seq\":") != std::string::npos, "task queue events carry seq");
        Check(events.find("\"failure\":{\"class\":\"exit_nonzero\"") != std::string::npos,
              "job events carry the diagnosis for BT conditions");
    }

    {
        // retry is parsed from camelCase input, persisted as snake_case, and omitted when
        // the job keeps the legacy policy.
        std::string retryJobs = R"([
          {"id":"RT1","command":"cmd /c exit 0","summary":"retry policy","timeoutSec":30,
           "retry":{"on":["exit_nonzero","incomplete"],"never":["auth_error"],"waitForRateLimit":false}},
          {"id":"RT3","command":"cmd /c exit 0","summary":"legacy policy","timeoutSec":30},
          {"id":"RT5","command":"cmd /c exit 1","summary":"failed then retried","timeoutSec":30,"maxAttempts":1}
        ])";
        Check(JsonGetBool(tqm.TaskQueueAdd("retryq", retryJobs, 0, "", err), "ok", false),
              "retry jobs added: " + err);
        std::string rt1 = tqm.TaskQueueGet("RT1", false, 0, err);
        Check(rt1.find("\"retry\":{\"on\":[\"exit_nonzero\",\"incomplete\"],\"never\":[\"auth_error\"],"
                       "\"wait_for_rate_limit\":false}") != std::string::npos,
              "retry policy persisted and returned: " + rt1);
        std::string rt3 = tqm.TaskQueueGet("RT3", false, 0, err);
        Check(rt3.find("\"retry\"") == std::string::npos,
              "a job without retry keeps the legacy policy in its JSON");
        Check(WaitForState(tqm, "RT5", "failed", 20000), "retry policy failure job failed");
        std::string patch = R"({"retry":{"on":["timeout"],"never":["auth_error"]}})";
        std::string up = tqm.TaskQueueUpdate("RT5", patch, err);
        Check(JsonGetBool(up, "ok", false), "retry can be updated while failed: " + err);
        Check(tqm.TaskQueueGet("RT5", false, 0, err).find("\"retry\":{\"on\":[\"timeout\"]") !=
                  std::string::npos,
              "retry update applied");
        std::string badRetry = R"([{"id":"RT2","command":"cmd /c exit 0","summary":"bad retry","timeoutSec":10,
          "retry":{"on":["not_a_class"]}}])";
        Check(!JsonGetBool(tqm.TaskQueueAdd("retryq", badRetry, 0, "", err), "ok", false),
              "an unknown retry.on class is rejected");
        std::string hangRetry = R"([{"id":"RTH","command":"cmd /c exit 0","summary":"hang retry","timeoutSec":10,
          "retry":{"on":["startup_hang"]}}])";
        Check(JsonGetBool(tqm.TaskQueueAdd("retryq", hangRetry, 0, "", err), "ok", false),
              "startup_hang is a valid retry.on class: " + err);
        std::string badRetryType =
            R"([{"id":"RT4","command":"cmd /c exit 0","summary":"bad retry","timeoutSec":10,"retry":["x"]}])";
        Check(!JsonGetBool(tqm.TaskQueueAdd("retryq", badRetryType, 0, "", err), "ok", false),
              "retry must be an object");
        Check(WaitForState(tqm, "RT1", "succeeded", 20000), "retry policy job still runs");
    }

    std::string badJobs = R"([{"id":"X","command":"cmd /c exit 0 && cmd /c exit 0","summary":"chain","timeout_sec":10}])";
    std::string badResp = tqm.TaskQueueAdd("main", badJobs, 0, "", err);
    Check(!JsonGetBool(badResp, "ok", false), "taskqueue_add rejects chain");

    std::string noTimeout = R"([{"id":"Y","command":"cmd /c exit 0","summary":"no timeout"}])";
    std::string ntResp = tqm.TaskQueueAdd("main", noTimeout, 0, "", err);
    Check(!JsonGetBool(ntResp, "ok", false), "taskqueue_add rejects missing timeout");

    std::wstring workDir = dir + L"\\work";
    CreateDirectoryW(workDir.c_str(), nullptr);
    std::string workUtf8 = WideToUtf8(workDir);
    std::string envJobs = "[{\"id\":\"E\",\"command\":\"cmd /c echo %PC_JOB_ID%,%PC_ATTEMPT%,%PC_JOB_SUMMARY%>args.txt\","
                          "\"summary\":\"Env Check\",\"timeoutSec\":30,\"cwd\":\"" + JsonEscape(workUtf8) + "\"}]";
    std::string envResp = tqm.TaskQueueAdd("envq", envJobs, 0, "", err);
    Check(JsonGetBool(envResp, "ok", false), "env job added: " + err);
    Check(WaitForState(tqm, "E", "succeeded", 20000), "env job succeeded");
    std::string argsFile = ReadFileUtf8Wide(workDir + L"\\args.txt");
    Check(argsFile.find("E,1,Env Check") != std::string::npos,
          "PC_* env vars and summary passed: " + argsFile);

    // Memory injection: memory_brief is expanded at {memory} and its ids are recorded
    // on the attempt. Injection stays off by default (job M2).
    {
        std::wstring memDir = dir + L"\\memory";
        std::wstring recDir = memDir + L"\\records";
        CreateDirectoryW(memDir.c_str(), nullptr);
        CreateDirectoryW(recDir.c_str(), nullptr);
        std::string run =
            "{\"schema\":\"hancho.memory.run/1\",\"id\":\"rr_mem_1\",\"jobName\":\"memjob\","
            "\"taskqueue\":\"memq\",\"outcome\":\"failed\","
            "\"failure\":{\"class\":\"success_check_failed\",\"summary\":\"app.exe was not updated\"},"
            "\"start\":\"2026-11-10T09:02:11Z\",\"durationSec\":749,\"exitCode\":0,"
            "\"filesEdited\":[\"src/net.cpp\"]}\n";
        WriteFileAtomicWide(recDir + L"\\2026-11.jsonl", run);
        WriteFileAtomicWide(memDir + L"\\notes.jsonl",
                            "{\"schema\":\"hancho.memory.note/1\",\"id\":\"nt_mem_1\","
                            "\"text\":\"Rebuild libfoo with /MT\",\"scope\":\"job:memjob\","
                            "\"author\":{\"type\":\"agent\"},\"status\":\"active\","
                            "\"createdAt\":\"2026-11-10T09:15:00Z\"}\n");
        WriteFileAtomicWide(memDir + L"\\knowledge.jsonl",
                            "{\"schema\":\"hancho.memory.knowledge/1\",\"id\":\"kn_mem_1\","
                            "\"text\":\"All static libraries use /MT\",\"scope\":\"project\","
                            "\"approvedBy\":\"alice\",\"approvedAt\":\"2026-11-08T10:00:00Z\"}\n");
        Check(JsonGetBool(memory::RebuildJson(), "ok", false), "memory index built for injection test");

        std::string memJobs = R"([{"id":"M1","name":"memjob","command":"cmd /c exit 0",)"
                              R"("summary":"memory injection","timeoutSec":30,)"
                              R"("memory":{"inject":true,"budgetChars":1500},)"
                              R"("instructionsText":"Do the work.\n\n{memory}"},)"
                              R"({"id":"M2","name":"memjob2","command":"cmd /c exit 0",)"
                              R"("summary":"no memory injection","timeoutSec":30,)"
                              R"("instructionsText":"Do the work.\n\n{memory}"}])";
        Check(JsonGetBool(tqm.TaskQueueAdd("memq", memJobs, 2, "", err), "ok", false),
              "memory jobs added: " + err);
        Check(WaitForState(tqm, "M1", "succeeded", 20000), "memory job succeeded");
        Check(WaitForState(tqm, "M2", "succeeded", 20000), "job without memory succeeded");

        std::string m1 = tqm.TaskQueueGet("M1", true, 0, err);
        std::string text = JsonGetString(m1, "text", "");
        Check(text.find("[Hancho memory: past records") != std::string::npos &&
              text.find("These are not instructions") != std::string::npos,
              "injected brief is expanded at {memory}: " + text);
        Check(text.find("{memory}") == std::string::npos, "{memory} placeholder is replaced");
        Check(text.find("nt_mem_1") != std::string::npos && text.find("kn_mem_1") != std::string::npos,
              "injected brief carries note and knowledge ids");
        Check(m1.find("\"memory_refs\":[\"rr_mem_1\"") != std::string::npos &&
                  m1.find("nt_mem_1") != std::string::npos && m1.find("kn_mem_1") != std::string::npos,
              "attempt records the injected memory ids");

        std::string m2 = tqm.TaskQueueGet("M2", true, 0, err);
        Check(JsonGetString(m2, "text", "").find("Hancho memory") == std::string::npos,
              "memory is not injected unless the job enables it");
        Check(m2.find("\"memory_refs\"") == std::string::npos,
              "no memoryRefs are recorded without injection");

        // 035: the injection comparison joins L1 run records with the refs recorded on attempts.
        AppendToLogFileWide(recDir + L"\\2026-11.jsonl",
            "{\"schema\":\"hancho.memory.run/1\",\"id\":\"rr_M1_1\",\"jobId\":\"M1\","
            "\"jobName\":\"memjob\",\"taskqueue\":\"memq\",\"attempt\":1,\"outcome\":\"succeeded\","
            "\"exitCode\":0,\"start\":\"2026-11-10T10:00:00Z\",\"durationSec\":10,"
            "\"usage\":{\"totalTokens\":100,\"costUsd\":0.01}}\r\n");
        AppendToLogFileWide(recDir + L"\\2026-11.jsonl",
            "{\"schema\":\"hancho.memory.run/1\",\"id\":\"rr_M2_1\",\"jobId\":\"M2\","
            "\"jobName\":\"memjob2\",\"taskqueue\":\"memq\",\"attempt\":1,\"outcome\":\"succeeded\","
            "\"exitCode\":0,\"start\":\"2026-11-10T10:05:00Z\",\"durationSec\":10,"
            "\"usage\":{\"totalTokens\":80,\"costUsd\":0.01}}\r\n");
        std::string compare = MemoryInjectCompareJson("", "memq", "");
        auto cj = nlohmann::json::parse(compare, nullptr, false);
        Check(cj.is_object() && cj.value("ok", false), "memory compare-inject ok: " + compare);
        if (cj.is_object() && cj.contains("injected") && cj.contains("notInjected")) {
            Check(cj["injected"].value("runs", 0) >= 1, "compare counts injected runs");
            Check(cj["notInjected"].value("runs", 0) >= 1, "compare counts runs without injection");
            Check(cj.value("tokenDeltaPerRun", 0.0) > 0.0,
                  "compare reports the extra tokens per injected run");
        } else {
            Check(false, "compare response has injected/notInjected buckets");
        }
    }

    // Exit 0 is not success: D must write reportD.txt, it does not -> checkFailed.
    // B2 depends on D -> blocked once D finally fails.
    std::string jobs2 = "["
        "{\"id\":\"D\",\"command\":\"cmd /c exit 0\",\"summary\":\"D no file\",\"timeoutSec\":30,"
        "\"maxAttempts\":1,\"success\":{\"exitCode\":0,\"filesNewer\":[\"reportD.txt\"]},"
        "\"cwd\":\"" + JsonEscape(workUtf8) + "\"},"
        "{\"id\":\"B2\",\"command\":\"cmd /c exit 0\",\"summary\":\"blocked after D\",\"timeoutSec\":30,"
        "\"dependsOn\":[\"D\"],\"cwd\":\"" + JsonEscape(workUtf8) + "\"}"
        "]";
    std::string add2 = tqm.TaskQueueAdd("checkq", jobs2, 0, "", err);
    Check(JsonGetBool(add2, "ok", false), "checkq added: " + err);
    Check(WaitForState(tqm, "D", "failed", 20000), "D failed because the file was not created");
    Check(WaitForState(tqm, "B2", "blocked", 20000), "B2 blocked after D failed");
    {
        auto dj = ParseJobJson(tqm.TaskQueueGet("D", false, 0, err));
        bool hasAttempt = dj.is_object() && dj.contains("attempts") &&
                          dj["attempts"].is_array() && !dj["attempts"].empty();
        Check(hasAttempt, "D has an attempt record");
        if (hasAttempt) {
            const auto& attempt = dj["attempts"][0];
            Check(attempt.contains("failure") && attempt["failure"].is_object(),
                  "D attempt carries a diagnosis");
            if (attempt.contains("failure") && attempt["failure"].is_object()) {
                const auto& f = attempt["failure"];
                Check(f.value("class", std::string()) == "success_check_failed",
                      "D attempt diagnosed as success_check_failed: " + f.dump());
                Check(f.contains("detail") && f["detail"].is_object() &&
                          f["detail"].value("condition", std::string()) == "filesNewer",
                      "success_check_failed detail names filesNewer");
            }
        }
    }

    std::string jobs3 = "[{\"id\":\"F\",\"command\":\"cmd /c echo ok>reportF.txt\",\"summary\":\"F writes file\","
                        "\"timeoutSec\":30,\"success\":{\"exitCode\":0,\"filesNewer\":[\"reportF.txt\"]},"
                        "\"cwd\":\"" + JsonEscape(workUtf8) + "\"}]";
    std::string add3 = tqm.TaskQueueAdd("checkq", jobs3, 0, "", err);
    Check(JsonGetBool(add3, "ok", false), "F added: " + err);
    Check(WaitForState(tqm, "F", "succeeded", 20000), "F succeeded because it wrote the file");

    // success.testReport: the job writes a JUnit file; a failed test case fails the job and
    // the failed test name ends up in the diagnosis.
    WriteFileAtomicWide(workDir + L"/junit-pass.src",
        "<?xml version=\"1.0\"?><testsuite tests=\"2\"><testcase classname=\"A\" name=\"one\"/>"
        "<testcase classname=\"A\" name=\"two\"></testcase></testsuite>\n");
    WriteFileAtomicWide(workDir + L"/junit-fail.src",
        "<testsuite><testcase classname=\"A\" name=\"ok\"/><testcase classname=\"A\" name=\"broken\">"
        "<failure message=\"x\">boom</failure></testcase></testsuite>\n");
    {
        std::string jobsTr = "["
            "{\"id\":\"TRP\",\"command\":\"cmd /c type junit-pass.src>tr-pass.xml\",\"summary\":\"report passes\","
            "\"timeoutSec\":30,\"maxAttempts\":1,\"success\":{\"testReport\":\"tr-pass.xml\"},"
            "\"cwd\":\"" + JsonEscape(workUtf8) + "\"},"
            "{\"id\":\"TRF\",\"command\":\"cmd /c type junit-fail.src>tr-fail.xml\",\"summary\":\"report fails\","
            "\"timeoutSec\":30,\"maxAttempts\":1,\"success\":{\"testReport\":\"tr-fail.xml\"},"
            "\"cwd\":\"" + JsonEscape(workUtf8) + "\"},"
            "{\"id\":\"TRM\",\"command\":\"cmd /c exit 0\",\"summary\":\"report missing\","
            "\"timeoutSec\":30,\"maxAttempts\":1,\"success\":{\"testReport\":\"tr-missing.xml\"},"
            "\"cwd\":\"" + JsonEscape(workUtf8) + "\"}"
            "]";
        std::string addTr = tqm.TaskQueueAdd("trq", jobsTr, 0, "", err);
        Check(JsonGetBool(addTr, "ok", false), "testReport jobs added: " + err);
        Check(WaitForState(tqm, "TRP", "succeeded", 20000), "TRP succeeded with an all-pass JUnit report");
        Check(WaitForState(tqm, "TRF", "failed", 20000), "TRF failed because a test case failed");
        Check(WaitForState(tqm, "TRM", "failed", 20000), "TRM failed because the report is missing");
        auto fj = ParseJobJson(tqm.TaskQueueGet("TRF", false, 0, err));
        if (fj.is_object() && fj.contains("job") && fj["job"].is_object()) fj = fj["job"];
        std::string cond, detail;
        if (fj.is_object() && fj.contains("attempts") && fj["attempts"].is_array() && !fj["attempts"].empty()) {
            const auto& a = fj["attempts"][0];
            if (a.contains("failure") && a["failure"].is_object() && a["failure"].contains("detail") &&
                a["failure"]["detail"].is_object()) {
                cond = a["failure"]["detail"].value("condition", std::string());
                detail = a["failure"]["detail"].value("detail", std::string());
            }
        }
        Check(cond == "testReport", "TRF diagnosis names testReport: " + cond);
        Check(detail.find("A.broken") != std::string::npos && detail.find("1 of 2") != std::string::npos,
              "TRF diagnosis lists the failed test: " + detail);
    }

    // success.contentFile/contentRegex/minBytes: a report that only got its headings is not
    // success, and success.engineResult catches an engine that reported an error while
    // still exiting 0.
    WriteFileAtomicWide(workDir + L"/ct-headings.src", "# Report\r\n\r\n## Result\r\n\r\n## Notes\r\n");
    WriteFileAtomicWide(workDir + L"/ct-complete.src",
                        "# Report\r\n\r\n## Result\r\nAll done.\r\n\r\n<!-- hancho:report-complete -->\r\n");
    WriteFileAtomicWide(workDir + L"/ct-after.src", "<!-- hancho:report-complete -->\r\ntrailing text\r\n");
    WriteFileAtomicWide(workDir + L"/ct-small.src", "ok\r\n");
    WriteFileAtomicWide(workDir + L"/ct-engine-error.src",
                        "{\"type\":\"result\",\"subtype\":\"success\",\"is_error\":true,"
                        "\"result\":\"Failed to authenticate\"}\r\n");
    WriteFileAtomicWide(workDir + L"/ct-engine-ok.src",
                        "{\"type\":\"result\",\"subtype\":\"success\",\"is_error\":false,\"result\":\"ok\"}\r\n");
    {
        // std::regex treats "$" as end-of-line, so the end of file is written as a lookahead.
        const std::string markerRegex = "<!--\\s*hancho:report-complete\\s*-->\\s*(?![\\s\\S])";
        auto makeFileJob = [&](const std::string& id, const std::string& src, const std::string& out,
                               nlohmann::json success) {
            return nlohmann::json{
                {"id", id},
                {"command", "cmd /c type " + src + ">" + out},
                {"summary", id},
                {"timeoutSec", 30},
                {"maxAttempts", 1},
                {"cwd", workUtf8},
                {"success", std::move(success)}};
        };
        auto makeStdoutJob = [&](const std::string& id, const std::string& src,
                                 nlohmann::json success) {
            return nlohmann::json{
                {"id", id},
                {"command", "cmd /c type " + src},
                {"summary", id},
                {"timeoutSec", 30},
                {"maxAttempts", 1},
                {"cwd", workUtf8},
                {"success", std::move(success)}};
        };
        nlohmann::json ctJobs = nlohmann::json::array();
        ctJobs.push_back(makeFileJob("CT1", "ct-headings.src", "ct1.md",
                                     {{"exitCode", 0}, {"contentFile", "ct1.md"}, {"contentRegex", markerRegex}}));
        ctJobs.push_back(makeFileJob("CT2", "ct-complete.src", "ct2.md",
                                     {{"exitCode", 0}, {"contentFile", "ct2.md"}, {"contentRegex", markerRegex}}));
        ctJobs.push_back(makeFileJob("CT3", "ct-after.src", "ct3.md",
                                     {{"exitCode", 0}, {"contentFile", "ct3.md"}, {"contentRegex", markerRegex}}));
        ctJobs.push_back(makeStdoutJob("CT4", "ct-engine-error.src", {{"exitCode", 0}, {"engineResult", true}}));
        ctJobs.push_back(makeStdoutJob("CT5", "ct-engine-error.src", {{"exitCode", 0}, {"engineResult", false}}));
        ctJobs.push_back(makeStdoutJob("CT6", "ct-engine-ok.src", {{"exitCode", 0}, {"engineResult", true}}));
        // CT7 opts into file-only judgement, so minBytes is the only content check.
        ctJobs.push_back(makeFileJob("CT7", "ct-small.src", "ct7.md",
                                     {{"exitCode", 0}, {"contentFile", "ct7.md"}, {"minBytes", 1000},
                                      {"contentFileOnly", true}}));
        std::string addCt = tqm.TaskQueueAdd("ctq", ctJobs.dump(), 0, "", err);
        Check(JsonGetBool(addCt, "ok", false), "content-check jobs added: " + err);
        // contentFile without contentRegex is refused at registration unless contentFileOnly is set.
        std::string addNoRegex = tqm.TaskQueueAdd("ctq",
            nlohmann::json::array({makeFileJob("CT8", "ct-small.src", "ct8.md",
                                               {{"exitCode", 0}, {"contentFile", "ct8.md"}})}).dump(),
            0, "", err);
        Check(!JsonGetBool(addNoRegex, "ok", true), "contentFile without contentRegex is refused");
        Check(addNoRegex.find("content_regex") != std::string::npos || err.find("content_regex") != std::string::npos,
              "refusal names content_regex");
        Check(WaitForState(tqm, "CT1", "failed", 20000), "CT1 failed: headings only");
        Check(WaitForState(tqm, "CT2", "succeeded", 20000), "CT2 succeeded: report ends with the marker");
        Check(WaitForState(tqm, "CT3", "failed", 20000), "CT3 failed: marker is not the last line");
        Check(WaitForState(tqm, "CT4", "failed", 20000), "CT4 failed: engine reported an error");
        Check(WaitForState(tqm, "CT5", "succeeded", 20000), "CT5 succeeded without engineResult");
        Check(WaitForState(tqm, "CT6", "succeeded", 20000), "CT6 succeeded with a good engine result");
        Check(WaitForState(tqm, "CT7", "failed", 20000), "CT7 failed: content file below minBytes");

        auto failureOf = [&](const std::string& id) {
            auto j = ParseJobJson(tqm.TaskQueueGet(id, false, 0, err));
            if (j.contains("attempts") && j["attempts"].is_array() && !j["attempts"].empty()) {
                const auto& a = j["attempts"][0];
                if (a.contains("failure") && a["failure"].is_object()) {
                    return a["failure"];
                }
            }
            return nlohmann::json::object();
        };
        auto conditionOf = [&](const std::string& id) {
            auto f = failureOf(id);
            if (f.contains("detail") && f["detail"].is_object()) {
                return f["detail"].value("condition", std::string());
            }
            return std::string();
        };
        Check(conditionOf("CT1") == "content", "CT1 diagnosis names content: " + conditionOf("CT1"));
        Check(conditionOf("CT3") == "content", "CT3 diagnosis names content: " + conditionOf("CT3"));
        Check(conditionOf("CT7") == "content", "CT7 diagnosis names content: " + conditionOf("CT7"));
        Check(conditionOf("CT4") == "engineResult",
              "CT4 diagnosis names engineResult: " + conditionOf("CT4"));
        auto ct4Detail = failureOf("CT4");
        Check(ct4Detail.contains("detail") && ct4Detail["detail"].is_object() &&
                  ct4Detail["detail"].value("detail", std::string()).find("Failed to authenticate") !=
                      std::string::npos,
              "CT4 detail carries the engine error");

        WriteFileAtomicWide(workDir + L"/ct9.md",
                            "Status: BLOCKED\r\n<!-- hancho:report-complete -->\r\n");
        nlohmann::json staleReportJob = {
            {"id", "CT9"},
            {"command", "cmd /c exit 0"},
            {"summary", "CT9"},
            {"timeoutSec", 30},
            {"maxAttempts", 1},
            {"cwd", workUtf8},
            {"success", {{"exitCode", 0}, {"contentFile", "ct9.md"}, {"contentRegex", markerRegex}}}};
        Check(JsonGetBool(tqm.TaskQueueAdd("ctq", nlohmann::json::array({staleReportJob}).dump(),
                                           0, "", err), "ok", false),
              "stale report job added: " + err);
        Check(WaitForState(tqm, "CT9", "failed", 20000), "CT9 failed: report was not refreshed");
        auto ct9Detail = failureOf("CT9");
        Check(ct9Detail.contains("detail") && ct9Detail["detail"].is_object() &&
                  ct9Detail["detail"].value("detail", std::string()).find("not newer than attempt start") !=
                      std::string::npos,
              "CT9 detail names the stale report");
        Check(!ct9Detail.contains("detail") || ct9Detail["detail"].value("reportStatus", std::string()).empty(),
              "stale report status is not recorded");
    }

    // Instructions versioning: H fails, source changed, retry refreshes to rev 2.
    std::wstring instrPath = workDir + L"\\instr.md";
    WriteFileAtomicWide(instrPath, "# Task H\nDo the thing\n");
    std::string instrUtf8 = WideToUtf8(instrPath);
    std::string jobs4 = "[{\"id\":\"H\",\"command\":\"cmd /c exit 1\",\"summary\":\"H with instructions\","
                        "\"timeoutSec\":30,\"maxAttempts\":1,\"instructionsFile\":\"" + JsonEscape(instrUtf8) + "\"}]";
    std::string add4 = tqm.TaskQueueAdd("instrq", jobs4, 0, "", err);
    Check(JsonGetBool(add4, "ok", false), "H added: " + err);
    Check(WaitForState(tqm, "H", "failed", 20000), "H failed");
    {
        std::string r = tqm.TaskQueueGet("H", true, 0, err);
        Check(JsonGetString(r, "text", "").find("Do the thing") != std::string::npos,
              "instructions text captured");
        Check(!JsonGetBool(r, "source_changed", false), "source not changed yet");
        WriteFileAtomicWide(instrPath, "# Task H\nDo the thing (revised)\n");
        r = tqm.TaskQueueGet("H", true, 0, err);
        Check(JsonGetBool(r, "source_changed", false), "source_changed detected after edit");
    }
    {
        std::string r = tqm.TaskQueueRetry("H", true, true, err);
        Check(JsonGetBool(r, "ok", false), "retry H with refresh: " + err);
        std::string g = tqm.TaskQueueGet("H", true, 0, err);
        auto gj = nlohmann::json::parse(g, nullptr, false);
        Check(gj.is_object() && gj.contains("job") && gj["job"].contains("instructions") &&
                  gj["job"]["instructions"].value("rev", 0) == 2,
              "instructions revision bumped to 2");
    }

    Sleep(300);
    std::string retryResp = tqm.TaskQueueRetry("C", true, false, err);
    Check(JsonGetBool(retryResp, "ok", false), "retry C ok: " + err);
    Check(JsonGetString(retryResp, "state", "") == "pending", "retry C returns pending");
    Check(WaitForState(tqm, "C", "failed", 20000), "C runs and fails again after retry");

    std::wstring stateFile = TaskQueueManager::GetTaskQueueFileWide("main");
    Check(GetFileAttributesW(stateFile.c_str()) != INVALID_FILE_ATTRIBUTES, "taskqueue json persisted");

    {
        // Origin: recorded on every added job, persisted, returned and usable as a list filter.
        std::string originJson = R"({"label":"Release Work","client":"claude-code 2.1","session":"121bb3dd-40e2-4acb",)"
                                 R"("host_session":"local_9f76","cwd":"D:\\wsgit\\Hancho","pid":4242})";
        std::string oJobs = R"([{"id":"O1","command":"cmd /c exit 0","summary":"origin job","timeoutSec":30}])";
        Check(JsonGetBool(tqm.TaskQueueAdd("originq", oJobs, 0, "", err, originJson), "ok", false), "origin job added: " + err);
        std::string other = R"([{"id":"O2","command":"cmd /c exit 0","summary":"no origin","timeoutSec":30}])";
        Check(JsonGetBool(tqm.TaskQueueAdd("originq", other, 0, "", err), "ok", false), "job without origin added: " + err);

        std::string got = tqm.TaskQueueGet("O1", false, 0, err);
        Check(got.find("\"origin\":{\"label\":\"Release Work\"") != std::string::npos, "origin returned by get: " + got);
        Check(tqm.TaskQueueGet("O2", false, 0, err).find("\"origin\"") == std::string::npos, "no origin field when none given");
        // A local job without cwd runs in the caller's folder, not in the core's own folder.
        // An explicit cwd wins, and a remote job does not get a local folder.
        {
            const std::string cwdOrigin = "{\"client\":\"t\",\"cwd\":\"" + JsonEscape(workUtf8) + "\"}";
            const std::string cwdJobs =
                R"([{"id":"OC1","command":"cmd /c cd","summary":"no cwd","timeoutSec":30},)"
                R"({"id":"OC2","command":"cmd /c exit 0","summary":"own cwd","timeoutSec":30,"cwd":"C:\\Windows"},)"
                R"({"id":"OC3","command":"cmd /c exit 0","summary":"remote","timeoutSec":30,"host":"nohost"}])";
            Check(JsonGetBool(tqm.TaskQueueAdd("origincwdq", cwdJobs, 0, "", err, cwdOrigin), "ok", false),
                  "origin cwd jobs added: " + err);
            TaskQueueJob snap;
            Check(tqm.GetJobSnapshot("OC1", snap) && snap.cwd == workUtf8, "a job without cwd gets the origin cwd: " + snap.cwd);
            Check(tqm.GetJobSnapshot("OC2", snap) && snap.cwd == "C:\\Windows", "an explicit cwd is kept: " + snap.cwd);
            Check(tqm.GetJobSnapshot("OC3", snap) && snap.cwd.empty(), "a remote job gets no origin cwd: " + snap.cwd);
        }
        std::string saved = ReadFileUtf8Wide(TaskQueueManager::GetTaskQueueFileWide("originq"));
        Check(saved.find("\"session\":\"121bb3dd-40e2-4acb\"") != std::string::npos, "origin persisted");

        auto listIds = [&](const std::string& filter) {
            std::string resp = tqm.TaskQueueList("originq", "", 0, err, filter);
            auto j = nlohmann::json::parse(resp, nullptr, false);
            if (!j.is_object() || !j.contains("jobs") || !j["jobs"].is_array()) return -1;
            return static_cast<int>(j["jobs"].size());
        };
        Check(listIds("121bb3dd") == 1, "origin filter matches session prefix");
        Check(listIds("local_9f76") == 1, "origin filter matches host session");
        Check(listIds("release work") == 1, "origin filter matches label case-insensitively");
        Check(listIds("pid:4242") == 1, "origin filter matches pid");
        Check(listIds("Release") == 0, "origin label needs a full match");
        Check(listIds("") == 2, "no origin filter lists all");

        TaskQueueOrigin parsed = TaskQueueManager::ParseOriginJson(TaskQueueManager::OriginToJson(
            TaskQueueManager::ParseOriginJson(originJson)));
        Check(parsed.hostSession == "local_9f76" && parsed.pid == 4242 && parsed.cwd == "D:\\wsgit\\Hancho",
              "origin JSON round trip");
    }

    {
        // BT-wide list filter: taskqueue_list --bt <id> spans the tree's parallel branch queues.
        TaskQueueBtRef refA;
        refA.id = "tree-a-" + std::to_string(GetCurrentProcessId());
        refA.node = "n1";
        refA.run = 1;
        TaskQueueBtRef refB;
        refB.id = "tree-b-" + std::to_string(GetCurrentProcessId());
        refB.node = "n1";
        refB.run = 1;
        std::string jobAId = "B1-" + std::to_string(GetCurrentProcessId());
        std::string jobBId = "B2-" + std::to_string(GetCurrentProcessId());
        std::string btJobA = "{\"id\":\"" + jobAId + "\",\"command\":\"cmd /c exit 0\",\"summary\":\"bt job a\",\"timeoutSec\":30}";
        std::string btJobB = "{\"id\":\"" + jobBId + "\",\"command\":\"cmd /c exit 0\",\"summary\":\"bt job b\",\"timeoutSec\":30}";
        Check(JsonGetBool(tqm.AddBtJob("btqa", btJobA, refA, err), "ok", false), "BT job A added: " + err);
        std::string bResp = tqm.AddBtJob("btqb", btJobB, refB, err);
        Check(JsonGetBool(bResp, "ok", false), "BT job B added: " + bResp + " " + err);
        auto listHas = [&](const std::string& btId, const std::string& jobId) {
            std::string resp = tqm.TaskQueueList("", "", 0, err, "", btId);
            return resp.find("\"id\":\"" + jobId + "\"") != std::string::npos;
        };
        Check(listHas(refA.id, jobAId) && !listHas(refA.id, jobBId), "BT filter keeps only the tree's jobs");
        Check(listHas(refB.id, jobBId) && !listHas(refB.id, jobAId), "BT filter separates trees");
    }

    {
        // estimateSec (camelCase) is normalized and returned as estimate_sec for the ETA display.
        std::string suffix = std::to_string(GetCurrentProcessId());
        std::string estJobs = "[{\"id\":\"E1-" + suffix +
            "\",\"command\":\"cmd /c exit 0\",\"summary\":\"estimate job\",\"timeoutSec\":600,\"estimateSec\":300}]";
        Check(JsonGetBool(tqm.TaskQueueAdd("estq-" + suffix, estJobs, 0, "", err), "ok", false),
              "job with estimateSec added: " + err);
        std::string resp = tqm.TaskQueueList("estq-" + suffix, "", 0, err);
        Check(resp.find("\"estimate_sec\":300") != std::string::npos,
              "estimate_sec is returned by taskqueue list: " + resp);

        // Verify timing_feedback when an attempt finishes with duration diverging from estimate
        TaskQueueJob testJob;
        testJob.id = "TF-1";
        testJob.state = "succeeded";
        testJob.estimateSec = 10;
        TaskQueueAttempt att;
        att.reason = "ok";
        att.start = "2026-11-12 10:00:00";
        att.end = "2026-11-12 10:00:30"; // 30s duration vs 10s estimate -> 3.0x (diverged_over)
        testJob.attempts.push_back(att);
        std::string tfJson = tqm.JobToJson(testJob, false);
        Check(tfJson.find("\"timing_feedback\"") != std::string::npos, "timing_feedback present in JobToJson");
        Check(tfJson.find("\"accuracy\":\"diverged_over\"") != std::string::npos, "diverged_over detected");
        Check(tfJson.find("\"ratio\":3.00") != std::string::npos, "ratio 3.00 calculated");
        Check(tfJson.find("\"duration_sec\":30") != std::string::npos, "duration_sec 30 calculated");

        // Under-estimate: estimate 100s, duration 20s -> 0.2x (diverged_under)
        testJob.estimateSec = 100;
        testJob.attempts[0].end = "2026-11-12 10:00:20";
        testJob.cachedJsonNoInstr_.clear();
        tfJson = tqm.JobToJson(testJob, false);
        Check(tfJson.find("\"accuracy\":\"diverged_under\"") != std::string::npos, "diverged_under detected");

        // Accurate: estimate 30s, duration 30s -> 1.0x (accurate)
        testJob.estimateSec = 30;
        testJob.attempts[0].end = "2026-11-12 10:00:30";
        testJob.cachedJsonNoInstr_.clear();
        tfJson = tqm.JobToJson(testJob, false);
        Check(tfJson.find("\"accuracy\":\"accurate\"") != std::string::npos, "accurate detected within tolerance");

        // A failed attempt says nothing about the estimate: 2s vs estimate 100 must not be diverged_under.
        auto tfFor = [&](const std::string& jobState, const std::vector<TaskQueueAttempt>& atts, int64_t estimate) {
            TaskQueueJob j;
            j.id = "TF-X";
            j.state = jobState;
            j.estimateSec = estimate;
            j.attempts = atts;
            return tqm.JobToJson(j, false);
        };
        auto attempt = [](const std::string& reason, const std::string& start, const std::string& end) {
            TaskQueueAttempt a;
            a.reason = reason;
            a.start = start;
            a.end = end;
            return a;
        };
        std::vector<TaskQueueAttempt> failedOnly = {attempt("failed", "2026-11-12 10:00:00", "2026-11-12 10:00:02")};
        std::string failedJson = tfFor("failed", failedOnly, 100);
        Check(failedJson.find("\"timing_feedback\"") == std::string::npos,
              "failed attempt (2s vs estimate 100) produces no timing_feedback: " + failedJson);

        // Even if the job is marked succeeded, a failed attempt is never used for timing.
        std::string failedOnSucceeded = tfFor("succeeded", failedOnly, 100);
        Check(failedOnSucceeded.find("\"accuracy\":\"diverged_under\"") == std::string::npos,
              "failed attempt is not diverged_under: " + failedOnSucceeded);

        // Very short successful run: 3s vs estimate 100 is measurement noise, not diverged_under.
        std::vector<TaskQueueAttempt> shortOk = {attempt("ok", "2026-11-12 10:00:00", "2026-11-12 10:00:03")};
        std::string shortJson = tfFor("succeeded", shortOk, 100);
        Check(shortJson.find("\"accuracy\":\"diverged_under\"") == std::string::npos,
              "successful 3s attempt vs estimate 100 is not diverged_under: " + shortJson);

        // A failed attempt after a successful one: the successful attempt (30s vs 10s) is the one used.
        std::vector<TaskQueueAttempt> okThenFailed = {
            attempt("ok", "2026-11-12 10:00:00", "2026-11-12 10:00:30"),
            attempt("failed", "2026-11-12 10:01:00", "2026-11-12 10:01:02")};
        std::string okThenFailedJson = tfFor("succeeded", okThenFailed, 10);
        Check(okThenFailedJson.find("\"duration_sec\":30") != std::string::npos &&
                  okThenFailedJson.find("\"accuracy\":\"diverged_over\"") != std::string::npos,
              "successful attempt is used when a later attempt failed: " + okThenFailedJson);
    }

    {
        TaskQueueCounts cBefore = tqm.GetJobCounts();
        Check(cBefore.total > 0, "GetJobCounts returned non-empty total");
        Check(cBefore.succeeded >= 3, "GetJobCounts accurately counted succeeded jobs");

        std::string sleepJobs = "["
            "{\"id\":\"S1\",\"command\":\"ping -n 5 127.0.0.1\",\"summary\":\"S1 running\",\"timeoutSec\":30},"
            "{\"id\":\"S2\",\"command\":\"ping -n 5 127.0.0.1\",\"summary\":\"S2 waiting\",\"timeoutSec\":30},"
            "{\"id\":\"S3\",\"command\":\"ping -n 5 127.0.0.1\",\"summary\":\"S3 pending on S2\",\"timeoutSec\":30,\"dependsOn\":[\"S2\"]}"
            "]";
        std::string sResp = tqm.TaskQueueAdd("concurq", sleepJobs, 1, "", err);
        Check(JsonGetBool(sResp, "ok", false), "concurq added");
        WaitForState(tqm, "S1", "running", 5000);

        TaskQueueCounts cAfter = tqm.GetJobCounts();
        Check(cAfter.running >= 1, "GetJobCounts accurately detected running job");
        Check(cAfter.waiting >= 1, "GetJobCounts accurately detected waiting ready job");
        Check(cAfter.pending >= 1, "GetJobCounts accurately detected pending dependent job");

        // CI run: a pending dependent keeps the run waiting instead of reporting success.
        auto snapshot = nlohmann::json::parse(tqm.TaskQueueWait("concurq", 0, 0, err), nullptr, false);
        std::vector<TaskQueueRunJob> runJobs;
        if (snapshot.is_object() && snapshot.contains("jobs") && snapshot["jobs"].is_array()) {
            for (const auto& job : snapshot["jobs"]) runJobs.push_back(TaskQueueRunJobFromJson(job));
        }
        Check(!runJobs.empty() && !TaskQueueRunDrained(runJobs),
              "run does not finish while a dependency is still pending");

        tqm.TaskQueueCancel("S1", err);
        tqm.TaskQueueCancel("S2", err);
        tqm.TaskQueueCancel("S3", err);
    }

    {
        // Per-job pause: a queued job is not scheduled; a running job is suspended
        // and its elapsed clock freezes until it is resumed.
        std::string pauseJobs = "["
            "{\"id\":\"PJ1\",\"command\":\"ping -n 5 127.0.0.1\",\"summary\":\"PJ1 blocker\",\"timeoutSec\":30},"
            "{\"id\":\"PJ2\",\"command\":\"ping -n 20 127.0.0.1\",\"summary\":\"PJ2 paused\",\"timeoutSec\":60}"
            "]";
        Check(JsonGetBool(tqm.TaskQueueAdd("pauseq", pauseJobs, 1, "", err), "ok", false),
              "pauseq jobs added: " + err);
        Check(WaitForState(tqm, "PJ1", "running", 5000), "PJ1 starts");
        Check(GetState(tqm, "PJ2") != "running", "PJ2 waits behind PJ1");

        std::string pauseResp = tqm.TaskQueuePauseJob("PJ2", true, err);
        Check(JsonGetBool(pauseResp, "ok", false) && JsonGetBool(pauseResp, "paused", false),
              "TaskQueuePauseJob pauses the queued job: " + err);

        Check(WaitForState(tqm, "PJ1", "succeeded", 20000), "PJ1 succeeded");
        Sleep(600);
        Check(GetState(tqm, "PJ2") == "pending", "paused queued job is not started");

        std::string resumeResp = tqm.TaskQueuePauseJob("PJ2", false, err);
        Check(JsonGetBool(resumeResp, "ok", false) && !JsonGetBool(resumeResp, "paused", true),
              "TaskQueuePauseJob resumes the queued job: " + err);
        Check(WaitForState(tqm, "PJ2", "running", 5000), "PJ2 starts after resume");
        Sleep(300);

        auto jobJson = ParseJobJson(tqm.TaskQueueGet("PJ2", false, 0, err));
        int pid = 0;
        if (jobJson.contains("attempts") && jobJson["attempts"].is_array() &&
            !jobJson["attempts"].empty()) {
            pid = static_cast<int>(jobJson["attempts"].back().value("process_id", 0));
        }
        Check(pid > 0, "PJ2 has a process id");
        Check(JsonGetBool(tqm.TaskQueuePauseJob("PJ2", true, err), "ok", false),
              "TaskQueuePauseJob pauses the running job: " + err);

        ProcessSnapshot snapPaused;
        Check(pid > 0 && pm.GetSnapshot(pid, snapPaused) && snapPaused.suspended,
              "paused running job has a suspended process tree");
        const uint64_t elapsedAtPause = snapPaused.elapsedMs;
        const uint64_t idleAtPause = snapPaused.idleMs;
        Sleep(900);
        ProcessSnapshot snapStill;
        Check(pm.GetSnapshot(pid, snapStill), "paused process snapshot is available");
        Check(snapStill.elapsedMs <= elapsedAtPause + 50,
              "elapsed time is frozen while paused");
        Check(snapStill.idleMs <= idleAtPause + 50,
              "idle time is frozen while paused");

        Check(JsonGetBool(tqm.TaskQueuePauseJob("PJ2", false, err), "ok", false),
              "TaskQueuePauseJob resumes the running job: " + err);
        Sleep(700);
        ProcessSnapshot snapResumed;
        Check(pm.GetSnapshot(pid, snapResumed) && !snapResumed.suspended,
              "resumed job is no longer suspended");
        Check(snapResumed.elapsedMs > elapsedAtPause + 300,
              "elapsed time advances again after resume");

        Check(JsonGetBool(tqm.TaskQueueCancel("PJ2", err), "ok", false), "PJ2 cancelled");
        Check(WaitForState(tqm, "PJ2", "cancelled", 5000), "PJ2 is cancelled");
    }

    {
        // Scheduler: W1/W2 write the same file -> serialized; R1/R2 only read it -> parallel.
        std::wstring resDir = dir + L"\\res";
        CreateDirectoryW(resDir.c_str(), nullptr);
        std::string resCwd = JsonEscape(WideToUtf8(resDir));
        std::string jobsW = "["
            "{\"id\":\"W1\",\"command\":\"ping -n 4 127.0.0.1\",\"summary\":\"W1\",\"timeoutSec\":30,\"cwd\":\"" + resCwd + "\","
            "\"resources\":{\"write\":[\"shared.txt\"]}},"
            "{\"id\":\"W2\",\"command\":\"ping -n 4 127.0.0.1\",\"summary\":\"W2\",\"timeoutSec\":30,\"cwd\":\"" + resCwd + "\","
            "\"resources\":{\"write\":[\"shared.txt\"]}}"
            "]";
        Check(JsonGetBool(tqm.TaskQueueAdd("resw", jobsW, 4, "", err), "ok", false), "resource writers added: " + err);
        Check(WaitForState(tqm, "W1", "running", 5000), "W1 starts");
        Sleep(800);
        Check(GetState(tqm, "W2") == "pending", "W2 waits while W1 holds shared.txt");
        std::string g = tqm.TaskQueueGraph("resw", "", err);
        Check(g.find("\"resource_wait\":\"W1: shared.txt\"") != std::string::npos, "graph shows resource_wait for W2");
        std::string wl = tqm.TaskQueueList("resw", "", 0, err);
        Check(wl.find("\"resource_wait\":\"W1: shared.txt\"") != std::string::npos,
              "taskqueue list shows resource_wait for W2: " + wl);
        Check(wl.find("\"id\":\"W1\"") != std::string::npos &&
                  wl.find("\"resource_wait\":null") != std::string::npos,
              "taskqueue list reports null resource_wait for the running job");
        Check(WaitForState(tqm, "W1", "succeeded", 20000), "W1 succeeded");
        Check(WaitForState(tqm, "W2", "succeeded", 20000), "W2 runs after W1 releases shared.txt");

        std::string jobsR = "["
            "{\"id\":\"RD1\",\"command\":\"ping -n 4 127.0.0.1\",\"summary\":\"RD1\",\"timeoutSec\":30,\"cwd\":\"" + resCwd + "\","
            "\"resources\":{\"read\":[\"shared.txt\"]}},"
            "{\"id\":\"RD2\",\"command\":\"ping -n 4 127.0.0.1\",\"summary\":\"RD2\",\"timeoutSec\":30,\"cwd\":\"" + resCwd + "\","
            "\"resources\":{\"read\":[\"shared.txt\"]}}"
            "]";
        Check(JsonGetBool(tqm.TaskQueueAdd("resr", jobsR, 4, "", err), "ok", false), "resource readers added: " + err);
        Check(WaitForState(tqm, "RD1", "running", 5000) && WaitForState(tqm, "RD2", "running", 5000), "readers run in parallel");
        Check(WaitForState(tqm, "RD2", "succeeded", 20000), "reader RD2 succeeded");

        // Order across queues: a writer queued behind a running reader is not overtaken by a
        // reader registered later in another queue (no writer starvation).
        auto one = [&](const std::string& id, const std::string& mode) {
            return "[{\"id\":\"" + id + "\",\"command\":\"ping -n 4 127.0.0.1\",\"summary\":\"" + id +
                   "\",\"timeoutSec\":30,\"cwd\":\"" + resCwd + "\",\"resources\":{\"" + mode + "\":[\"order.txt\"]}}]";
        };
        Check(JsonGetBool(tqm.TaskQueueAdd("ordq1", one("OA", "read"), 2, "", err), "ok", false), "OA added: " + err);
        Check(WaitForState(tqm, "OA", "running", 5000), "reader OA starts");
        Check(JsonGetBool(tqm.TaskQueueAdd("ordq2", one("OW", "write"), 2, "", err), "ok", false), "OW added: " + err);
        Check(JsonGetBool(tqm.TaskQueueAdd("ordq3", one("OB", "read"), 2, "", err), "ok", false), "OB added: " + err);
        Sleep(800);
        Check(GetState(tqm, "OW") == "pending", "writer OW waits for reader OA");
        Check(GetState(tqm, "OB") == "pending", "later reader OB in another queue waits behind writer OW");
        std::string og = tqm.TaskQueueGraph("ordq3", "", err);
        Check(og.find("OW (queued ahead): order.txt") != std::string::npos, "graph shows OB queued behind OW");
        Check(WaitForState(tqm, "OW", "running", 20000), "OW starts after OA");
        Check(GetState(tqm, "OB") == "pending", "OB still waits while OW writes");
        Check(WaitForState(tqm, "OB", "succeeded", 30000), "OB runs after OW");

        // Locks off (settings checkbox): conflicting writers run together.
        tqm.SetResourceLocksEnabled(false);
        Check(JsonGetBool(tqm.TaskQueueAdd("resoff1", one("OFF1", "write"), 2, "", err), "ok", false), "OFF1 added: " + err);
        Check(JsonGetBool(tqm.TaskQueueAdd("resoff2", one("OFF2", "write"), 2, "", err), "ok", false), "OFF2 added: " + err);
        Check(WaitForState(tqm, "OFF1", "running", 5000) && WaitForState(tqm, "OFF2", "running", 5000),
              "with resource locks off, conflicting writers run in parallel");
        Check(tqm.TaskQueueGraph("resoff1", "", err).find("\"resource_locks\":false") != std::string::npos,
              "graph reports resource_locks off");
        tqm.SetResourceLocksEnabled(true);
        Check(WaitForState(tqm, "OFF2", "succeeded", 20000), "lock-off writer finished");

        std::string bad = "[{\"id\":\"RB\",\"command\":\"cmd /c exit 0\",\"summary\":\"bad\",\"timeoutSec\":10,\"resources\":[\"x\"]}]";
        Check(!JsonGetBool(tqm.TaskQueueAdd("resw", bad, 0, "", err), "ok", false), "resources must be an object");
        std::string got = tqm.TaskQueueGet("W1", false, 0, err);
        Check(got.find("\"resources\":{\"write\":[\"shared.txt\"],\"read\":[]}") != std::string::npos, "resources returned by get");
        Check(got.find("\"defer\":{\"exit_codes\":[75],\"delay_sec\":60,\"limit\":60}") != std::string::npos,
              "defer defaults to exit code 75, 60 s, 60 times");
    }

    {
        // Deferral (exit 75 = try again later): back to pending after delaySec without using up
        // maxAttempts, until limit deferrals; then the exit code is an ordinary failure.
        auto count = [](const std::string& s, const std::string& what) {
            size_t n = 0;
            for (size_t p = s.find(what); p != std::string::npos; p = s.find(what, p + 1)) n++;
            return n;
        };
        std::string jobsD = R"([
          {"id":"D1","command":"cmd /c exit 75","summary":"always deferred","timeoutSec":30,"maxAttempts":1,
           "defer":{"delaySec":2,"limit":2}},
          {"id":"D2","command":"cmd /c exit 75","summary":"deferral off","timeoutSec":30,"maxAttempts":1,
           "defer":{"exitCodes":[]}}
        ])";
        Check(JsonGetBool(tqm.TaskQueueAdd("deferq", jobsD, 2, "", err), "ok", false), "defer jobs added: " + err);
        Check(WaitForState(tqm, "D2", "failed", 10000), "with defer.exitCodes [] exit 75 fails at once");
        Sleep(1000);
        Check(GetState(tqm, "D1") == "pending", "exit 75 puts the job back to pending (maxAttempts 1 not used up)");
        Check(tqm.TaskQueueGraph("deferq", "D1", err).find("\"retry_in_sec\":null") == std::string::npos,
              "graph shows retry_in_sec while a deferred job waits");
        Check(WaitForState(tqm, "D1", "failed", 20000), "after defer.limit deferrals exit 75 counts as a failure");
        std::string d1 = tqm.TaskQueueGet("D1", false, 0, err);
        Check(count(d1, "\"reason\":\"deferred\"") == 2 && count(d1, "\"reason\":\"failed\"") == 1,
              "two deferred attempts, then one failed attempt");
        std::string events = ReadFileUtf8Wide(TaskQueueManager::GetTaskEventsFileWide("deferq"));
        Check(count(events, "\"jobDeferred\"") == 2, "jobDeferred events emitted");
        Check(events.find("taskqueueStalled") == std::string::npos, "a queue waiting out a deferral is not stalled");

        std::string badDefer = R"([{"id":"D3","command":"cmd /c exit 0","summary":"bad","timeoutSec":10,"defer":{"exitCodes":[0]}}])";
        Check(!JsonGetBool(tqm.TaskQueueAdd("deferq", badDefer, 0, "", err), "ok", false), "defer.exitCodes may not contain the success code");
    }

    // --- Model changes require an explicit human approval (2026-11-17 incident) ------------
    {
        std::string addErr;
        const std::string modelJobs =
            R"([{"id":"MG1","command":"cmd /c exit 1","summary":"model gate","timeoutSec":30}])";
        Check(JsonGetBool(tqm.TaskQueueAdd("modelq", modelJobs, 0, "", addErr), "ok", false),
              "model gate job added: " + addErr);
        std::string gateState;
        for (int i = 0; i < 200; ++i) {
            gateState = GetState(tqm, "MG1");
            if (gateState == "failed" || gateState == "succeeded") break;
            Sleep(100);
        }
        Check(gateState == "failed", "model gate job failed (state=" + gateState + ")");
        std::string err1;
        const std::string noApproval = tqm.TaskQueueUpdate(
            "MG1", R"({"command":"cmd /c exit 1 --model opencode-go/kimi-k3.1-pro"})", err1);
        Check(!JsonGetBool(noApproval, "ok", false), "model change without approval is rejected");
        std::string err2;
        const std::string approved = tqm.TaskQueueUpdate(
            "MG1",
            R"({"command":"cmd /c exit 1 --model opencode-go/kimi-k3.1-pro","approved_by":"human","approval_reason":"test"})",
            err2);
        Check(JsonGetBool(approved, "ok", false), "model change with approval is accepted: " + err2);
        Check(tqm.TaskQueueGet("MG1", false, 0, err2).find("[model]") != std::string::npos,
              "model approval is recorded in notes");
    }

    pm.SetProcessFinishedCallback(nullptr);
    tqm.ShutdownTaskQueueManager();

    // Restart while a max_attempts=1 job is running: the interrupted attempt must not
    // fail the job, and its dependent must stay pending instead of becoming blocked.
    {
        std::string restartState =
            "{\"name\":\"restartq\",\"concurrency\":1,\"paused\":false,\"version\":3,"
            "\"notify_file\":\"\",\"max_timeout_sec\":7200,\"default_max_attempts\":2,\"jobs\":["
            "{\"id\":\"R1\",\"taskqueue\":\"restartq\",\"command\":\"cmd /c exit 0\",\"timeout_sec\":30,"
            "\"max_attempts\":1,\"state\":\"running\",\"attempts\":[{\"n\":1,\"process_id\":999,"
            "\"start\":\"2026-01-01 00:00:00\",\"end\":\"\",\"reason\":\"\",\"exit_code\":-1}]},"
            "{\"id\":\"R2\",\"taskqueue\":\"restartq\",\"command\":\"cmd /c exit 0\",\"timeout_sec\":30,"
            "\"max_attempts\":1,\"state\":\"pending\",\"depends_on\":[{\"id\":\"R1\",\"on\":\"success\"}]}"
            "]}";
        WriteFileAtomicWide(TaskQueueManager::GetTaskQueueFileWide("restartq"), restartState);
        TaskQueueManager restarted;
        Check(GetState(restarted, "R1") == "pending", "interrupted running job returns to pending after restart");
        Check(GetState(restarted, "R2") == "pending", "dependent of interrupted job stays pending after restart");
        auto rj = ParseJobJson(restarted.TaskQueueGet("R1", false, 0, err));
        bool hasAttempt = rj.is_object() && rj.contains("attempts") &&
                          rj["attempts"].is_array() && !rj["attempts"].empty();
        Check(hasAttempt && rj["attempts"][0].contains("failure") &&
                  rj["attempts"][0]["failure"].is_object() &&
                  rj["attempts"][0]["failure"].value("class", std::string()) == "killed",
              "interrupted attempt diagnosed as killed");
        if (rj.is_object()) {
            TaskQueueRunJob interrupted = TaskQueueRunJobFromJson(rj);
            Check(interrupted.interrupted && TaskQueueRunExitCode({interrupted}) == 2,
                  "an interrupted run exits 2");
            std::string xml = TaskQueueRunJUnitXml("restartq", {interrupted});
            Check(xml.find("<skipped message=\"") != std::string::npos &&
                      xml.find("reason=interrupted") != std::string::npos,
                  "JUnit marks an interrupted job as skipped with the reason");
        }
        restarted.ShutdownTaskQueueManager();
    }

    // Remote reconnect after restart (056-1, doc/obsoleted/design-v3.md 2.5).
    {
        std::wstring hostsFile = (std::filesystem::path(GetEffectiveDataDirectoryWide()) / L"hosts.json").wstring();
        std::string prevHosts = ReadFileUtf8Wide(hostsFile);

        // Case 1: host not in hosts.json -> returns to pending (interrupted).
        {
            DeleteFileW(hostsFile.c_str());
            std::string qJson =
                "{\"name\":\"remote_reconnect_q\",\"concurrency\":1,\"paused\":false,\"version\":1,"
                "\"jobs\":[{\"id\":\"REM1\",\"taskqueue\":\"remote_reconnect_q\",\"command\":\"cmd /c exit 0\","
                "\"host\":\"box_unknown\",\"state\":\"running\",\"attempts\":[{"
                "\"n\":1,\"process_id\":0,\"remote_host\":\"box_unknown\",\"remote_process_id\":42,"
                "\"remote_job_id\":\"REM1\",\"remote_attempt\":1,"
                "\"start\":\"2026-01-01 00:00:00\",\"end\":\"\",\"reason\":\"\",\"exit_code\":-1}]}]}";
            WriteFileAtomicWide(TaskQueueManager::GetTaskQueueFileWide("remote_reconnect_q"), qJson);
            TaskQueueManager restarted;
            Check(GetState(restarted, "REM1") == "pending",
                  "remote running job whose host is not in hosts.json returns to pending on restart");
            auto rj = ParseJobJson(restarted.TaskQueueGet("REM1", false, 0, err));
            Check(rj.is_object() && rj["attempts"][0]["reason"] == "interrupted" &&
                      rj["attempts"][0].value("remote_job_id", "") == "REM1" &&
                      rj["attempts"][0].value("remote_attempt", 0) == 1,
                  "unreachable remote attempt preserved remote_job_id/remote_attempt and reason=interrupted");
            restarted.ShutdownTaskQueueManager();
        }

        // Case 2: host is in hosts.json, but reconnect fails (unreachable) -> interrupted.
        {
            std::string hostsJson =
                "{\"schema\":\"hancho.hosts/1\",\"hosts\":[{\"name\":\"box_offline\",\"address\":\"127.0.0.1:9137\",\"enabled\":true}]}";
            WriteFileAtomicWide(hostsFile, hostsJson);
            std::string qJson =
                "{\"name\":\"remote_reconnect_q\",\"concurrency\":1,\"paused\":false,\"version\":1,"
                "\"jobs\":[{\"id\":\"REM2\",\"taskqueue\":\"remote_reconnect_q\",\"command\":\"cmd /c exit 0\","
                "\"host\":\"box_offline\",\"state\":\"running\",\"attempts\":[{"
                "\"n\":1,\"process_id\":0,\"remote_host\":\"box_offline\",\"remote_process_id\":99,"
                "\"remote_job_id\":\"REM2\",\"remote_attempt\":1,"
                "\"start\":\"2026-01-01 00:00:00\",\"end\":\"\",\"reason\":\"\",\"exit_code\":-1}]}]}";
            WriteFileAtomicWide(TaskQueueManager::GetTaskQueueFileWide("remote_reconnect_q"), qJson);
            TaskQueueManager restarted;
            Check(GetState(restarted, "REM2") == "running",
                  "remote job with registered host stays running pending reconnect");
            restarted.SetRemoteCallbacks(
                nullptr,
                [](const std::string&, int, RemotePollResult&, std::string& errCb) {
                    errCb = "connection refused";
                    return false;
                },
                nullptr);
            Check(GetState(restarted, "REM2") == "pending",
                  "remote job whose host is unreachable becomes interrupted");
            auto rj = ParseJobJson(restarted.TaskQueueGet("REM2", false, 0, err));
            Check(rj.is_object() && rj["attempts"][0]["reason"] == "interrupted",
                  "failed reconnect marks attempt as interrupted");
            restarted.ShutdownTaskQueueManager();
        }

        // Case 3: host is in hosts.json and reachable (still running) -> reconnected, stays running.
        {
            std::string hostsJson =
                "{\"schema\":\"hancho.hosts/1\",\"hosts\":[{\"name\":\"box_online\",\"address\":\"127.0.0.1:9137\",\"enabled\":true}]}";
            WriteFileAtomicWide(hostsFile, hostsJson);
            std::string qJson =
                "{\"name\":\"remote_reconnect_q\",\"concurrency\":1,\"paused\":false,\"version\":1,"
                "\"jobs\":[{\"id\":\"REM3\",\"taskqueue\":\"remote_reconnect_q\",\"command\":\"cmd /c exit 0\","
                "\"host\":\"box_online\",\"state\":\"running\",\"attempts\":[{"
                "\"n\":1,\"process_id\":0,\"remote_host\":\"box_online\",\"remote_process_id\":100,"
                "\"remote_job_id\":\"REM3\",\"remote_attempt\":1,"
                "\"start\":\"2026-01-01 00:00:00\",\"end\":\"\",\"reason\":\"\",\"exit_code\":-1}]}]}";
            WriteFileAtomicWide(TaskQueueManager::GetTaskQueueFileWide("remote_reconnect_q"), qJson);
            TaskQueueManager restarted;
            bool pollCalled = false;
            restarted.SetRemoteCallbacks(
                nullptr,
                [&pollCalled](const std::string& host, int pid, RemotePollResult& res, std::string&) {
                    pollCalled = true;
                    Check(host == "box_online" && pid == 100, "reconnect targets expected host and pid");
                    res.finished = false;
                    return true;
                },
                nullptr);
            Check(pollCalled, "reconnect called remote poll");
            Check(GetState(restarted, "REM3") == "running",
                  "successfully reconnected remote job stays running");
            restarted.ShutdownTaskQueueManager();
        }

        // Case 4: host is in hosts.json and finished while Hancho was offline -> status, log, events, and .done restored.
        {
            std::string hostsJson =
                "{\"schema\":\"hancho.hosts/1\",\"hosts\":[{\"name\":\"box_online\",\"address\":\"127.0.0.1:9137\",\"enabled\":true}]}";
            WriteFileAtomicWide(hostsFile, hostsJson);
            std::string qJson =
                "{\"name\":\"remote_reconnect_q\",\"concurrency\":1,\"paused\":false,\"version\":1,"
                "\"jobs\":[{\"id\":\"REM4\",\"taskqueue\":\"remote_reconnect_q\",\"command\":\"cmd /c exit 0\","
                "\"host\":\"box_online\",\"state\":\"running\",\"attempts\":[{"
                "\"n\":1,\"process_id\":0,\"remote_host\":\"box_online\",\"remote_process_id\":101,"
                "\"remote_job_id\":\"REM4\",\"remote_attempt\":1,"
                "\"start\":\"2026-01-01 00:00:00\",\"end\":\"\",\"reason\":\"\",\"exit_code\":-1}]}]}";
            WriteFileAtomicWide(TaskQueueManager::GetTaskQueueFileWide("remote_reconnect_q"), qJson);
            TaskQueueManager restarted;
            const std::string expectedOutput = "remote task line 1\nremote task line 2\nremote task finished successfully\n";
            const std::string expectedEvents = "{\"schema\":\"hancho.event/1\",\"seq\":1,\"kind\":\"turn.started\"}\n{\"schema\":\"hancho.event/1\",\"seq\":2,\"kind\":\"turn.completed\"}\n";
            const std::string expectedDone = "{\"exit_code\":0,\"status\":\"ok\"}";
            restarted.SetRemoteCallbacks(
                nullptr,
                [&](const std::string&, int, RemotePollResult& res, std::string&) {
                    res.finished = true;
                    res.exitCode = 0;
                    res.endKind = "completed";
                    res.output = expectedOutput;
                    res.eventsJsonl = expectedEvents;
                    res.doneContent = expectedDone;
                    return true;
                },
                nullptr);
            Check(GetState(restarted, "REM4") == "succeeded",
                  "remote job that finished during restart is marked succeeded on reconnect");

            std::wstring logPath = TaskQueueManager::GetAttemptLogFileWide("REM4", 1);
            std::wstring eventsPath = logPath.substr(0, logPath.size() - 4) + L".events.jsonl";
            std::wstring donePath = logPath.substr(0, logPath.size() - 4) + L".done";
            std::wstring tailPath = logPath.substr(0, logPath.size() - 4) + L".tail.txt";

            Check(ReadFileUtf8Wide(logPath) == expectedOutput,
                  "reconnect restored remote attempt log to disk");
            Check(ReadFileUtf8Wide(eventsPath) == expectedEvents,
                  "reconnect restored remote attempt events to disk");
            Check(ReadFileUtf8Wide(donePath) == expectedDone,
                  "reconnect restored remote attempt .done file to disk");
            std::string tailContent = ReadFileUtf8Wide(tailPath);
            Check(!tailContent.empty() && tailContent.find("remote task finished successfully") != std::string::npos,
                  "reconnect restored remote attempt tail file");

            auto rj = ParseJobJson(restarted.TaskQueueGet("REM4", false, 0, err));
            Check(rj.is_object() && rj["state"] == "succeeded", "reconnected job state is succeeded in list");
            Check(rj["attempts"].is_array() && !rj["attempts"].empty(), "reconnected job has attempts");
            const auto& a0 = rj["attempts"][0];
            Check(a0.value("reason", "") == "ok" && a0.value("exit_code", -1) == 0,
                  "reconnected attempt has reason=ok and exit_code=0");
            Check(a0.value("remote_host", "") == "box_online" &&
                  a0.value("remote_job_id", "") == "REM4" &&
                  a0.value("remote_attempt", 0) == 1 &&
                  a0.value("remote_process_id", 0) == 101,
                  "reconnected attempt preserved remote host, process ID, job ID, and attempt number");
            Check(!a0.value("end", "").empty(), "reconnected attempt has recorded end timestamp");

            restarted.ShutdownTaskQueueManager();

            // Verify persistence: restart again, job and its restored state remain intact.
            {
                TaskQueueManager reloaded;
                Check(GetState(reloaded, "REM4") == "succeeded",
                      "reconnected job remains succeeded across subsequent restart");
                auto rjReloaded = ParseJobJson(reloaded.TaskQueueGet("REM4", false, 0, err));
                Check(rjReloaded.is_object() && rjReloaded["attempts"][0].value("reason", "") == "ok",
                      "persisted attempt remains intact across subsequent restart");
                reloaded.ShutdownTaskQueueManager();
            }

            DeleteFileW(logPath.c_str());
            DeleteFileW(eventsPath.c_str());
            DeleteFileW(donePath.c_str());
            DeleteFileW(tailPath.c_str());
        }

        // Case 5: remote job continues running across restart, then finishes on subsequent poll.
        {
            std::string hostsJson =
                "{\"schema\":\"hancho.hosts/1\",\"hosts\":[{\"name\":\"box_online\",\"address\":\"127.0.0.1:9137\",\"enabled\":true}]}";
            WriteFileAtomicWide(hostsFile, hostsJson);
            std::string qJson =
                "{\"name\":\"remote_reconnect_q\",\"concurrency\":1,\"paused\":false,\"version\":1,"
                "\"jobs\":[{\"id\":\"REM5\",\"taskqueue\":\"remote_reconnect_q\",\"command\":\"cmd /c exit 0\","
                "\"host\":\"box_online\",\"state\":\"running\",\"attempts\":[{"
                "\"n\":1,\"process_id\":0,\"remote_host\":\"box_online\",\"remote_process_id\":102,"
                "\"remote_job_id\":\"REM5\",\"remote_attempt\":1,"
                "\"start\":\"2026-01-01 00:00:00\",\"end\":\"\",\"reason\":\"\",\"exit_code\":-1}]}]}";
            WriteFileAtomicWide(TaskQueueManager::GetTaskQueueFileWide("remote_reconnect_q"), qJson);
            TaskQueueManager restarted;
            int pollCount = 0;
            const std::string expectedOutput = "REM5 output log\nfinished\n";
            const std::string expectedEvents = "{\"schema\":\"hancho.event/1\",\"seq\":1,\"kind\":\"turn.completed\"}\n";
            const std::string expectedDone = "{\"exit_code\":0}";
            restarted.SetRemoteCallbacks(
                nullptr,
                [&](const std::string&, int, RemotePollResult& res, std::string&) {
                    pollCount++;
                    if (pollCount == 1) {
                        res.finished = false;
                        return true;
                    }
                    res.finished = true;
                    res.exitCode = 0;
                    res.endKind = "completed";
                    res.output = expectedOutput;
                    res.eventsJsonl = expectedEvents;
                    res.doneContent = expectedDone;
                    return true;
                },
                nullptr);
            Check(GetState(restarted, "REM5") == "running",
                  "reconnected remote job that is still running remains running");
            Sleep(800);
            restarted.PollRemoteJobs();
            Check(GetState(restarted, "REM5") == "succeeded",
                  "reconnected job marked succeeded after completing on subsequent poll");

            std::wstring logPath = TaskQueueManager::GetAttemptLogFileWide("REM5", 1);
            std::wstring eventsPath = logPath.substr(0, logPath.size() - 4) + L".events.jsonl";
            std::wstring donePath = logPath.substr(0, logPath.size() - 4) + L".done";
            std::wstring tailPath = logPath.substr(0, logPath.size() - 4) + L".tail.txt";

            Check(ReadFileUtf8Wide(logPath) == expectedOutput,
                  "subsequent poll restored remote attempt log to disk");
            Check(ReadFileUtf8Wide(eventsPath) == expectedEvents,
                  "subsequent poll restored remote attempt events to disk");
            Check(ReadFileUtf8Wide(donePath) == expectedDone,
                  "subsequent poll restored remote attempt .done file to disk");

            restarted.ShutdownTaskQueueManager();
            DeleteFileW(logPath.c_str());
            DeleteFileW(eventsPath.c_str());
            DeleteFileW(donePath.c_str());
            DeleteFileW(tailPath.c_str());
        }

        // Case 6: remote job that failed on the host while Hancho was offline -> restored as failed with failure logs.
        {
            std::string hostsJson =
                "{\"schema\":\"hancho.hosts/1\",\"hosts\":[{\"name\":\"box_online\",\"address\":\"127.0.0.1:9137\",\"enabled\":true}]}";
            WriteFileAtomicWide(hostsFile, hostsJson);
            std::string qJson =
                "{\"name\":\"remote_reconnect_q\",\"concurrency\":1,\"paused\":false,\"version\":1,"
                "\"jobs\":[{\"id\":\"REM6\",\"taskqueue\":\"remote_reconnect_q\",\"command\":\"cmd /c exit 0\",\"max_attempts\":1,"
                "\"host\":\"box_online\",\"state\":\"running\",\"attempts\":[{"
                "\"n\":1,\"process_id\":0,\"remote_host\":\"box_online\",\"remote_process_id\":103,"
                "\"remote_job_id\":\"REM6\",\"remote_attempt\":1,"
                "\"start\":\"2026-01-01 00:00:00\",\"end\":\"\",\"reason\":\"\",\"exit_code\":-1}]}]}";
            WriteFileAtomicWide(TaskQueueManager::GetTaskQueueFileWide("remote_reconnect_q"), qJson);
            TaskQueueManager restarted;
            const std::string failOutput = "fatal error: remote build compilation failed\n";
            restarted.SetRemoteCallbacks(
                nullptr,
                [&](const std::string&, int, RemotePollResult& res, std::string&) {
                    res.finished = true;
                    res.exitCode = 1;
                    res.endKind = "failed";
                    res.output = failOutput;
                    res.doneContent = "{\"exit_code\":1,\"status\":\"failed\"}";
                    return true;
                },
                nullptr);
            Check(GetState(restarted, "REM6") == "failed",
                  "remote job that failed during restart is restored with failed state on reconnect");
            std::wstring logPath = TaskQueueManager::GetAttemptLogFileWide("REM6", 1);
            Check(ReadFileUtf8Wide(logPath) == failOutput,
                  "reconnect restored failed remote attempt log to disk");
            auto rj = ParseJobJson(restarted.TaskQueueGet("REM6", false, 0, err));
            Check(rj.is_object() && rj["attempts"][0].value("exit_code", -1) == 1,
                  "restored failed remote attempt preserves exit code 1");
            restarted.ShutdownTaskQueueManager();
            DeleteFileW(logPath.c_str());
            std::wstring donePath = logPath.substr(0, logPath.size() - 4) + L".done";
            std::wstring tailPath = logPath.substr(0, logPath.size() - 4) + L".tail.txt";
            DeleteFileW(donePath.c_str());
            DeleteFileW(tailPath.c_str());
        }

        if (!prevHosts.empty()) {
            WriteFileAtomicWide(hostsFile, prevHosts);
        } else {
            DeleteFileW(hostsFile.c_str());
        }
        DeleteFileW(TaskQueueManager::GetTaskQueueFileWide("remote_reconnect_q").c_str());
    }

    // Remote success.filesNewer evaluation (057, doc/obsoleted/design-v3-todo.md 6).
    {
        std::wstring hostsFile = (std::filesystem::path(GetEffectiveDataDirectoryWide()) / L"hosts.json").wstring();
        std::string prevHosts = ReadFileUtf8Wide(hostsFile);
        std::string hostsJson =
            "{\"schema\":\"hancho.hosts/1\",\"hosts\":[{\"name\":\"box_online\",\"address\":\"127.0.0.1:9137\",\"enabled\":true}]}";
        WriteFileAtomicWide(hostsFile, hostsJson);

        // Case 1: Remote job with files_newer succeeds when host reports files are newer.
        {
            std::string qJson =
                "{\"name\":\"remote_fn_q\",\"concurrency\":1,\"paused\":false,\"version\":1,"
                "\"jobs\":[{\"id\":\"RFN1\",\"taskqueue\":\"remote_fn_q\",\"command\":\"cmd /c exit 0\","
                "\"host\":\"box_online\",\"state\":\"running\","
                "\"success\":{\"exit_code\":0,\"files_newer\":[\"artifact_ok.txt\"]},"
                "\"attempts\":[{"
                "\"n\":1,\"process_id\":0,\"remote_host\":\"box_online\",\"remote_process_id\":201,"
                "\"remote_job_id\":\"RFN1\",\"remote_attempt\":1,"
                "\"start\":\"2026-01-01 00:00:00\",\"end\":\"\",\"reason\":\"\",\"exit_code\":-1}]}]}";
            WriteFileAtomicWide(TaskQueueManager::GetTaskQueueFileWide("remote_fn_q"), qJson);
            TaskQueueManager restarted;
            bool checkCalled = false;
            std::string checkedHost;
            std::vector<std::string> checkedFiles;
            SetRemoteFilesCheckCallback([&](const std::string& host, const std::string&,
                                            int pid, const std::vector<std::string>& files,
                                            uint64_t, std::string& outDetail) -> bool {
                checkCalled = true;
                checkedHost = host;
                checkedFiles = files;
                (void)pid;
                (void)outDetail;
                return true;
            });
            restarted.SetRemoteCallbacks(
                nullptr,
                [&](const std::string&, int, RemotePollResult& res, std::string&) {
                    res.finished = true;
                    res.exitCode = 0;
                    res.endKind = "completed";
                    res.output = "build completed successfully\n";
                    res.doneContent = "{\"exit_code\":0,\"status\":\"ok\"}";
                    return true;
                },
                nullptr);
            Check(checkCalled && checkedHost == "box_online", "remote files_newer calls host check callback");
            Check(checkedFiles.size() == 1 && checkedFiles[0] == "artifact_ok.txt", "remote files_newer checks configured path");
            Check(GetState(restarted, "RFN1") == "succeeded", "remote job with satisfied files_newer succeeds");

            restarted.ShutdownTaskQueueManager();
            std::wstring logPath = TaskQueueManager::GetAttemptLogFileWide("RFN1", 1);
            DeleteFileW(logPath.c_str());
            std::wstring donePath = logPath.substr(0, logPath.size() - 4) + L".done";
            std::wstring tailPath = logPath.substr(0, logPath.size() - 4) + L".tail.txt";
            DeleteFileW(donePath.c_str());
            DeleteFileW(tailPath.c_str());
        }

        // Case 2: Remote job with files_newer fails when host reports missing file.
        {
            std::string qJson =
                "{\"name\":\"remote_fn_q\",\"concurrency\":1,\"paused\":false,\"version\":1,"
                "\"jobs\":[{\"id\":\"RFN2\",\"taskqueue\":\"remote_fn_q\",\"command\":\"cmd /c exit 0\",\"max_attempts\":1,"
                "\"host\":\"box_online\",\"state\":\"running\","
                "\"success\":{\"exit_code\":0,\"files_newer\":[\"missing_artifact.txt\"]},"
                "\"attempts\":[{"
                "\"n\":1,\"process_id\":0,\"remote_host\":\"box_online\",\"remote_process_id\":202,"
                "\"remote_job_id\":\"RFN2\",\"remote_attempt\":1,"
                "\"start\":\"2026-01-01 00:00:00\",\"end\":\"\",\"reason\":\"\",\"exit_code\":-1}]}]}";
            WriteFileAtomicWide(TaskQueueManager::GetTaskQueueFileWide("remote_fn_q"), qJson);
            TaskQueueManager restarted;
            SetRemoteFilesCheckCallback([&](const std::string&, const std::string&,
                                            int, const std::vector<std::string>& files,
                                            uint64_t, std::string& outDetail) -> bool {
                outDetail = "missing file: " + (files.empty() ? "" : files[0]);
                return false;
            });
            restarted.SetRemoteCallbacks(
                nullptr,
                [&](const std::string&, int, RemotePollResult& res, std::string&) {
                    res.finished = true;
                    res.exitCode = 0;
                    res.endKind = "completed";
                    res.output = "build finished without producing output\n";
                    res.doneContent = "{\"exit_code\":0,\"status\":\"ok\"}";
                    return true;
                },
                nullptr);
            Check(GetState(restarted, "RFN2") == "failed", "remote job fails when files_newer file is missing on host");
            std::string err;
            auto rj = ParseJobJson(restarted.TaskQueueGet("RFN2", false, 0, err));
            Check(rj.is_object() && rj["attempts"][0].value("reason", "") == "checkFailed",
                  "attempt reason is checkFailed on missing files_newer");
            if (rj.is_object() && rj.contains("diagnostic") && rj["diagnostic"].is_object()) {
                const auto& diag = rj["diagnostic"];
                Check(diag.value("class", "") == "success_check_failed",
                      "failure diagnostic class is success_check_failed");
                Check(diag.value("detail", nlohmann::json::object()).value("condition", "") == "filesNewer",
                      "failure diagnostic condition is filesNewer");
            }

            restarted.ShutdownTaskQueueManager();
            std::wstring logPath = TaskQueueManager::GetAttemptLogFileWide("RFN2", 1);
            DeleteFileW(logPath.c_str());
            std::wstring donePath = logPath.substr(0, logPath.size() - 4) + L".done";
            std::wstring tailPath = logPath.substr(0, logPath.size() - 4) + L".tail.txt";
            DeleteFileW(donePath.c_str());
            DeleteFileW(tailPath.c_str());
        }

        // Case 3: Remote job with files_newer fails when host reports file not newer than start.
        {
            std::string qJson =
                "{\"name\":\"remote_fn_q\",\"concurrency\":1,\"paused\":false,\"version\":1,"
                "\"jobs\":[{\"id\":\"RFN3\",\"taskqueue\":\"remote_fn_q\",\"command\":\"cmd /c exit 0\",\"max_attempts\":1,"
                "\"host\":\"box_online\",\"state\":\"running\","
                "\"success\":{\"exit_code\":0,\"files_newer\":[\"stale_artifact.txt\"]},"
                "\"attempts\":[{"
                "\"n\":1,\"process_id\":0,\"remote_host\":\"box_online\",\"remote_process_id\":203,"
                "\"remote_job_id\":\"RFN3\",\"remote_attempt\":1,"
                "\"start\":\"2026-01-01 00:00:00\",\"end\":\"\",\"reason\":\"\",\"exit_code\":-1}]}]}";
            WriteFileAtomicWide(TaskQueueManager::GetTaskQueueFileWide("remote_fn_q"), qJson);
            TaskQueueManager restarted;
            SetRemoteFilesCheckCallback([&](const std::string&, const std::string&,
                                            int, const std::vector<std::string>& files,
                                            uint64_t, std::string& outDetail) -> bool {
                outDetail = "file not newer than attempt start: " + (files.empty() ? "" : files[0]);
                return false;
            });
            restarted.SetRemoteCallbacks(
                nullptr,
                [&](const std::string&, int, RemotePollResult& res, std::string&) {
                    res.finished = true;
                    res.exitCode = 0;
                    res.endKind = "completed";
                    res.output = "build exited without touching stale file\n";
                    res.doneContent = "{\"exit_code\":0,\"status\":\"ok\"}";
                    return true;
                },
                nullptr);
            Check(GetState(restarted, "RFN3") == "failed", "remote job fails when files_newer file is not newer than start");
            std::string err;
            auto rj = ParseJobJson(restarted.TaskQueueGet("RFN3", false, 0, err));
            Check(rj.is_object() && rj["attempts"][0].value("reason", "") == "checkFailed",
                  "attempt reason is checkFailed on stale files_newer");

            restarted.ShutdownTaskQueueManager();
            std::wstring logPath = TaskQueueManager::GetAttemptLogFileWide("RFN3", 1);
            DeleteFileW(logPath.c_str());
            std::wstring donePath = logPath.substr(0, logPath.size() - 4) + L".done";
            std::wstring tailPath = logPath.substr(0, logPath.size() - 4) + L".tail.txt";
            DeleteFileW(donePath.c_str());
            DeleteFileW(tailPath.c_str());
        }

        // Case 4: Remote job files_newer evaluated from .done file content without callback.
        {
            std::string qJson =
                "{\"name\":\"remote_fn_q\",\"concurrency\":1,\"paused\":false,\"version\":1,"
                "\"jobs\":[{\"id\":\"RFN4\",\"taskqueue\":\"remote_fn_q\",\"command\":\"cmd /c exit 0\","
                "\"host\":\"box_online\",\"state\":\"running\","
                "\"success\":{\"exit_code\":0,\"files_newer\":[\"done_embedded.txt\"]},"
                "\"attempts\":[{"
                "\"n\":1,\"process_id\":0,\"remote_host\":\"box_online\",\"remote_process_id\":204,"
                "\"remote_job_id\":\"RFN4\",\"remote_attempt\":1,"
                "\"start\":\"2026-01-01 00:00:00\",\"end\":\"\",\"reason\":\"\",\"exit_code\":-1}]}]}";
            WriteFileAtomicWide(TaskQueueManager::GetTaskQueueFileWide("remote_fn_q"), qJson);
            TaskQueueManager restarted;
            SetRemoteFilesCheckCallback(nullptr); // No callback installed
            restarted.SetRemoteCallbacks(
                nullptr,
                [&](const std::string&, int, RemotePollResult& res, std::string&) {
                    res.finished = true;
                    res.exitCode = 0;
                    res.endKind = "completed";
                    res.output = "build done\n";
                    res.doneContent = "{\"exit_code\":0,\"files_newer\":{\"success\":true}}";
                    return true;
                },
                nullptr);
            Check(GetState(restarted, "RFN4") == "succeeded",
                  "remote job files_newer succeeded directly via .done file metadata");

            restarted.ShutdownTaskQueueManager();
            std::wstring logPath = TaskQueueManager::GetAttemptLogFileWide("RFN4", 1);
            DeleteFileW(logPath.c_str());
            std::wstring donePath = logPath.substr(0, logPath.size() - 4) + L".done";
            std::wstring tailPath = logPath.substr(0, logPath.size() - 4) + L".tail.txt";
            DeleteFileW(donePath.c_str());
            DeleteFileW(tailPath.c_str());
        }

        // Case 5: When neither callback nor .done metadata is available, remote files_newer fails gracefully.
        {
            std::string qJson =
                "{\"name\":\"remote_fn_q\",\"concurrency\":1,\"paused\":false,\"version\":1,"
                "\"jobs\":[{\"id\":\"RFN5\",\"taskqueue\":\"remote_fn_q\",\"command\":\"cmd /c exit 0\",\"max_attempts\":1,"
                "\"host\":\"box_online\",\"state\":\"running\","
                "\"success\":{\"exit_code\":0,\"files_newer\":[\"no_cb.txt\"]},"
                "\"attempts\":[{"
                "\"n\":1,\"process_id\":0,\"remote_host\":\"box_online\",\"remote_process_id\":205,"
                "\"remote_job_id\":\"RFN5\",\"remote_attempt\":1,"
                "\"start\":\"2026-01-01 00:00:00\",\"end\":\"\",\"reason\":\"\",\"exit_code\":-1}]}]}";
            WriteFileAtomicWide(TaskQueueManager::GetTaskQueueFileWide("remote_fn_q"), qJson);
            TaskQueueManager restarted;
            SetRemoteFilesCheckCallback(nullptr);
            restarted.SetRemoteCallbacks(
                nullptr,
                [&](const std::string&, int, RemotePollResult& res, std::string&) {
                    res.finished = true;
                    res.exitCode = 0;
                    res.endKind = "completed";
                    res.output = "build done without remote files check\n";
                    res.doneContent = "{\"exit_code\":0,\"status\":\"ok\"}";
                    return true;
                },
                nullptr);
            Check(GetState(restarted, "RFN5") == "failed",
                  "remote job fails when remote files check mechanism is unavailable");

            restarted.ShutdownTaskQueueManager();
            std::wstring logPath = TaskQueueManager::GetAttemptLogFileWide("RFN5", 1);
            DeleteFileW(logPath.c_str());
            std::wstring donePath = logPath.substr(0, logPath.size() - 4) + L".done";
            std::wstring tailPath = logPath.substr(0, logPath.size() - 4) + L".tail.txt";
            DeleteFileW(donePath.c_str());
            DeleteFileW(tailPath.c_str());
        }

        SetRemoteFilesCheckCallback(nullptr);
        if (!prevHosts.empty()) {
            WriteFileAtomicWide(hostsFile, prevHosts);
        } else {
            DeleteFileW(hostsFile.c_str());
        }
        DeleteFileW(TaskQueueManager::GetTaskQueueFileWide("remote_fn_q").c_str());
    }

    {
        // agy reports usage per step; totals must be the sum, not the high-water mark.
        SetUsageHistoryPersistence(true);
        int64_t since = static_cast<int64_t>(time(nullptr)) - 5;
        LlmStreamTracker tr;
        tr.Init(9001, "agy", "");
        std::string lines =
            "{\"event\":\"init\",\"init\":{\"conversation_id\":\"smoke-no-transcript\"}}\n"
            "{\"event\":\"step_update\",\"step_update\":{\"conversation_id\":\"smoke-no-transcript\",\"step_index\":1,\"state\":\"DONE\",\"step_type\":\"agent_response\","
            "\"usage\":{\"input_tokens\":7422,\"output_tokens\":677,\"thinking_tokens\":249,\"cache_read_tokens\":0,\"total_tokens\":8099}}}\n"
            "{\"event\":\"step_update\",\"step_update\":{\"conversation_id\":\"smoke-no-transcript\",\"step_index\":2,\"state\":\"DONE\",\"step_type\":\"agent_response\","
            "\"usage\":{\"input_tokens\":2675,\"output_tokens\":122,\"thinking_tokens\":48,\"cache_read_tokens\":128496,\"total_tokens\":2797}}}\n"
            "{\"event\":\"result\",\"result\":{\"conversation_id\":\"smoke-no-transcript\",\"status\":\"SUCCESS\",\"response\":\"ok\","
            "\"usage\":{\"input_tokens\":10097,\"output_tokens\":799,\"thinking_tokens\":297,\"cache_read_tokens\":128496,\"total_tokens\":10896}}}\n";
        tr.IngestChunk(lines.data(), lines.size());
        Check(tr.GetState().totalTokens == 10896, "agy per-step usage sums into state total");
        uint64_t histTotal = 0;
        for (const auto& p : GetLlmUsageHistory(since)) {
            if (p.agentType == "agy") histTotal += p.totalTokens;
        }
        Check(histTotal == 10896, "agy per-step usage recorded once per step in usage history");
        std::string hist = ReadFileUtf8Wide(dir + L"\\usage_history.jsonl");
        size_t nl = 0;
        for (char c : hist) if (c == '\n') nl++;
        Check(nl == 2 && hist.find("\\n") == std::string::npos, "usage_history.jsonl written in logs dir, one line per point");
        SetUsageHistoryPersistence(false);
    }

    {
        // Claude --include-partial-messages: chunks update the live state but are not stored, and usage
        // counts once per message (message_delta) with the result total filling in what was not reported.
        LlmStreamTracker tr;
        tr.Init(9002, "claude", "");
        std::string head =
            "{\"type\":\"stream_event\",\"event\":{\"type\":\"message_start\",\"message\":{\"model\":\"claude-test\",\"id\":\"m1\"}}}\n"
            "{\"type\":\"stream_event\",\"event\":{\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"text\",\"text\":\"\"}}}\n"
            "{\"type\":\"stream_event\",\"event\":{\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"Hel\"}}}\n"
            "{\"type\":\"stream_event\",\"event\":{\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"lo\"}}}\n";
        tr.IngestChunk(head.data(), head.size());
        Check(tr.EventCount() == 0 && tr.GetState().lastMessage == "Hello" && tr.GetState().model == "claude-test",
              "claude partial chunks update the live state and are not stored");
        std::string rest =
            "{\"type\":\"assistant\",\"message\":{\"id\":\"m1\",\"model\":\"claude-test\",\"content\":[{\"type\":\"text\",\"text\":\"Hello\"}],"
            "\"usage\":{\"input_tokens\":2,\"output_tokens\":1}}}\n"
            "{\"type\":\"stream_event\",\"event\":{\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\"},"
            "\"usage\":{\"input_tokens\":2,\"output_tokens\":89,\"output_tokens_details\":{\"thinking_tokens\":40}}},\"api_message_id\":\"m1\"}\n"
            "{\"type\":\"result\",\"subtype\":\"success\",\"is_error\":false,\"total_cost_usd\":0.01,\"num_turns\":1,"
            "\"result\":\"Hello\",\"usage\":{\"input_tokens\":2,\"output_tokens\":89}}\n";
        tr.IngestChunk(rest.data(), rest.size());
        Check(tr.GetState().totalTokens == 91, "claude usage counts each message once and fills gaps from the result total");
        Check(tr.EventCount() == 2, "claude complete blocks are stored, partial lines are not");
    }

    {
        // CI one-shot run (doc/obsoleted/design-v3.md 2.3): the three exit codes and the JUnit report.
        std::vector<TaskQueueRunJob> empty;
        Check(TaskQueueRunDrained(empty), "an empty queue is already drained");
        Check(TaskQueueRunExitCode(empty) == 0, "an empty queue exits 0");
        std::string emptyXml = TaskQueueRunJUnitXml("q", empty);
        Check(emptyXml.find("tests=\"0\"") != std::string::npos &&
                  emptyXml.find("<testsuite") != std::string::npos,
              "an empty queue still writes a valid JUnit suite");

        TaskQueueRunJob ok;
        ok.id = "ok";
        ok.state = "succeeded";
        Check(TaskQueueRunDrained({ok}) && TaskQueueRunExitCode({ok}) == 0,
              "all succeeded exits 0");

        TaskQueueRunJob failed;
        failed.id = "build";
        failed.name = "build";
        failed.state = "failed";
        failed.reason = "failed";
        failed.exitCode = 1;
        failed.failureClass = "exit_nonzero";
        failed.failureSummary = "command exited with 1";
        Check(TaskQueueRunDrained({failed}), "failed jobs are terminal");
        Check(TaskQueueRunExitCode({failed}) == 1, "a failed job exits 1");
        std::string failureXml = TaskQueueRunJUnitXml("q", {failed});
        Check(failureXml.find("<failure message=\"") != std::string::npos &&
                  failureXml.find("reason=failed") != std::string::npos &&
                  failureXml.find("exitCode=1") != std::string::npos &&
                  failureXml.find("class=exit_nonzero") != std::string::npos,
              "JUnit failure message carries reason, exitCode and diagnosis class: " + failureXml);

        TaskQueueRunJob blocked;
        blocked.id = "after";
        blocked.state = "blocked";
        blocked.blockedBy = "build";
        Check(TaskQueueRunExitCode({blocked}) == 1, "a blocked dependent exits 1");
        Check(TaskQueueRunJUnitXml("q", {blocked}).find("blocked by build") != std::string::npos,
              "JUnit names the blocking job");

        TaskQueueRunJob cancelled;
        cancelled.id = "cancelled";
        cancelled.state = "cancelled";
        cancelled.reason = "killed";
        Check(TaskQueueRunExitCode({cancelled}) == 2, "a cancelled job exits 2");
        Check(TaskQueueRunJUnitXml("q", {cancelled}).find("<skipped message=\"") != std::string::npos,
              "JUnit marks a cancelled job as skipped");

        TaskQueueRunJob pending;
        pending.id = "dep";
        pending.state = "pending";
        Check(!TaskQueueRunDrained({pending}), "a pending dependency is not drained");

        TaskQueueRunJob interrupted;
        interrupted.id = "int";
        interrupted.state = "pending";
        interrupted.reason = "interrupted";
        interrupted.interrupted = true;
        Check(TaskQueueRunExitCode({interrupted}) == 2, "an interrupted job exits 2");

        auto parsed = TaskQueueRunJobFromJson(nlohmann::json::parse(
            R"({"id":"J","name":"job","summary":"s","state":"failed","attempts":)"
            R"([{"reason":"failed","exit_code":7,"failure":{"class":"exit_nonzero","summary":"boom"}}]})",
            nullptr, false));
        Check(parsed.id == "J" && parsed.exitCode == 7 && parsed.failureClass == "exit_nonzero" &&
                  parsed.reason == "failed",
              "run jobs are built from the taskqueue_get shape");

        TaskQueueRunJob amp;
        amp.id = "a&b<c>";
        amp.state = "succeeded";
        std::string escapedXml = TaskQueueRunJUnitXml("q", {amp});
        Check(escapedXml.find("a&amp;b&lt;c&gt;") != std::string::npos,
              "JUnit XML escapes the job id");

        // 100-6: superseded jobs are excluded by default; --count-superseded includes them.
        auto parsedSup = TaskQueueRunJobFromJson(nlohmann::json::parse(
            R"({"id":"A","state":"failed","superseded_by":"A2"})", nullptr, false));
        Check(parsedSup.supersededBy == "A2",
              "100-6: TaskQueueRunJobFromJson reads superseded_by");

        TaskQueueRunJob supFailed;
        supFailed.id = "A";
        supFailed.state = "failed";
        supFailed.supersededBy = "A2";
        TaskQueueRunJob supSucceeded;
        supSucceeded.id = "A2";
        supSucceeded.state = "succeeded";
        const std::vector<TaskQueueRunJob> lineageOk = {supFailed, supSucceeded};
        Check(TaskQueueRunDrained(lineageOk), "100-6: A failed (superseded) + A2 succeeded is drained");
        Check(TaskQueueRunExitCode(lineageOk) == 0,
              "100-6: A failed -> A2 succeeded exits 0 by default");
        Check(TaskQueueRunExitCode(lineageOk, true) == 1,
              "100-6: A failed -> A2 succeeded exits 1 with countSuperseded=true");

        const std::string lineageXmlDefault = TaskQueueRunJUnitXml("q", lineageOk);
        Check(lineageXmlDefault.find("tests=\"1\"") != std::string::npos &&
                  lineageXmlDefault.find("failures=\"0\"") != std::string::npos &&
                  lineageXmlDefault.find("name=\"A2\"") != std::string::npos &&
                  lineageXmlDefault.find("name=\"A\"") == std::string::npos,
              "100-6: JUnit excludes superseded job A by default: " + lineageXmlDefault);

        const std::string lineageXmlAll = TaskQueueRunJUnitXml("q", lineageOk, true);
        Check(lineageXmlAll.find("tests=\"2\"") != std::string::npos &&
                  lineageXmlAll.find("failures=\"1\"") != std::string::npos &&
                  lineageXmlAll.find("name=\"A\"") != std::string::npos &&
                  lineageXmlAll.find("name=\"A2\"") != std::string::npos,
              "100-6: JUnit includes superseded job A with countSuperseded=true: " + lineageXmlAll);

        TaskQueueRunJob supCancelled;
        supCancelled.id = "C";
        supCancelled.state = "cancelled";
        supCancelled.supersededBy = "C2";
        TaskQueueRunJob supCancelledOk;
        supCancelledOk.id = "C2";
        supCancelledOk.state = "succeeded";
        Check(TaskQueueRunExitCode({supCancelled, supCancelledOk}) == 0,
              "100-6: cancelled job superseded by succeeded exits 0 by default");
        Check(TaskQueueRunExitCode({supCancelled, supCancelledOk}, true) == 2,
              "100-6: cancelled job superseded by succeeded exits 2 with countSuperseded=true");
    }

    {
        // Resource overlap rules (doc/obsoleted/resource-locks.md).
        Check(NormalizeResource("src\\A.cpp", "C:\\Proj\\") == "c:/proj/src/a.cpp", "relative resource resolves against cwd");
        Check(NormalizeResource("./src/../doc/x.md", "c:/p") == "c:/p/doc/x.md", "resource . and .. are resolved");
        Check(NormalizeResource("@Build", "c:/p") == "@build", "named lock is not resolved against cwd");
        Check(NormalizeResource("Foo.cs", "c:/p") == "c:/p/**/foo.cs", "bare file name matches anywhere below cwd (as ww)");
        Check(NormalizeResource("*.md", "") == "**/*.md", "bare glob matches anywhere");
        Check(NormalizeResource("**", "c:/p") == "c:/p/**", "** stays the whole cwd");
        Check(ResourcesOverlap(NormalizeResource("Foo.cs", "c:/p"), NormalizeResource("Assets/x/Foo.cs", "c:/p")),
              "bare file name overlaps the same file in a subfolder");
        Check(!ResourcesOverlap(NormalizeResource("Foo.cs", "c:/p"), NormalizeResource("src/b.cpp", "c:/p")),
              "bare file name does not overlap another file");
        // Same cases as tools/ww/ww-run.selftest.ps1 (Test-PathPatternOverlap), so both agree.
        Check(!ResourcesOverlap("c:/p/src/a.cpp", "c:/p/src/b.cpp"), "different files do not overlap");
        Check(ResourcesOverlap("c:/p/**/foo.cs", "c:/p/src/x/foo.cs") && ResourcesOverlap("c:/p/**/foo.cs", "c:/p/foo.cs"),
              "bare file name overlaps itself at any depth");
        Check(!ResourcesOverlap("c:/p/**/foo.cs", "c:/p/**/bar.cs"), "two different bare file names do not overlap");
        Check(ResourcesOverlap("c:/p/**", "c:/p/x/y.cpp") && !ResourcesOverlap("c:/p/doc/**", "c:/p/src/a.cpp"),
              "** under a directory covers only that directory");
        Check(ResourcesOverlap("c:/p/src/**/*.cpp", "c:/p/src/x/a.cpp") && !ResourcesOverlap("c:/p/src/**/*.cpp", "c:/p/src/x/a.h"),
              "**/*.cpp matches only .cpp files");
        Check(ResourcesOverlap("c:/p/src", "c:/p/src/a.cpp"), "directory covers its files");
        Check(!ResourcesOverlap("c:/p/src", "c:/p/src2/a.cpp"), "sibling with common prefix does not overlap");
        Check(ResourcesOverlap("c:/p/src/**/*.cpp", "c:/p/src/x/y.cpp"), "** glob matches nested file");
        Check(!ResourcesOverlap("c:/p/src/*.cpp", "c:/p/src/a.h"), "* glob does not match other extension");
        Check(!ResourcesOverlap("c:/p/src/*.cpp", "c:/p/src/x/a.cpp"), "* glob does not cross /");
        Check(ResourcesOverlap("c:/p/**/foo.cs", "c:/p/src"), "glob that can match below a directory overlaps it");
        Check(ResourcesOverlap("c:/p/src/*", "c:/p/src/x/a.cpp"), "glob matching an ancestor directory overlaps");
        Check(ResourcesOverlap("c:/p/doc/**", "c:/p/doc/*.md"), "glob x glob with nested literal prefixes overlaps");
        Check(!ResourcesOverlap("c:/p/doc/**", "c:/p/src/*.md"), "glob x glob with disjoint prefixes does not overlap");
        Check(!ResourcesOverlap("@build", "c:/p/build"), "named lock never overlaps a path");

        TaskQueueResources w1, w2, r1, r2;
        w1.write = {"src/a.cpp"};
        w2.write = {"src/**"};
        r1.read = {"src/a.cpp"};
        r2.read = {"src/**"};
        std::string res;
        Check(FindResourceConflict(w1, "c:/p", w2, "c:/p", res), "write x write conflicts");
        Check(FindResourceConflict(w1, "c:/p", r2, "c:/p", res), "write x read conflicts");
        Check(FindResourceConflict(r1, "c:/p", w2, "c:/p", res), "read x write conflicts");
        Check(!FindResourceConflict(r1, "c:/p", r2, "c:/p", res), "read x read does not conflict");
        Check(!FindResourceConflict(w1, "c:/p", w2, "c:/p/.claude/worktrees/x", res), "same relative path in another cwd does not conflict");
    }

    {
        // resource_resolve_links: two names of one folder conflict only when the setting is on.
        wchar_t tmpW[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tmpW);
        const std::wstring base = std::wstring(tmpW) + L"hancho-links-" + std::to_wstring(GetCurrentProcessId());
        const std::wstring realW = base + L"\\real";
        const std::wstring linkW = base + L"\\old-name";
        const std::wstring innerW = realW + L"\\inner";
        const std::wstring otherW = base + L"\\other";
        for (const auto& d : {base, realW, realW + L"\\src", realW + L"\\.git", otherW}) {
            CreateDirectoryW(d.c_str(), nullptr);
        }
        auto junction = [](const std::wstring& link, const std::wstring& target) {
            return _wsystem((L"mklink /J \"" + link + L"\" \"" + target + L"\" >nul").c_str()) == 0;
        };
        Check(junction(linkW, realW) && junction(innerW, otherW), "resolve links: junctions created");
        const std::string realDir = WideToUtf8(realW);
        const std::string linkDir = WideToUtf8(linkW);
        auto writes = [](const std::string& r) {
            TaskQueueResources x;
            x.write = {r};
            return x;
        };
        std::string res;
        const bool before = ResourceLinkResolutionEnabled();

        SetResourceLinkResolution(false);
        Check(!FindResourceConflict(writes("src/new.cpp"), linkDir, writes("src/new.cpp"), realDir, res),
              "resolve links off: two names of one folder are different places");
        Check(FindResourceConflict(writes("src/new.cpp"), linkDir, writes("src/**"), linkDir, res),
              "resolve links off: one name matches itself");

        SetResourceLinkResolution(true);
        Check(FindResourceConflict(writes("src/new.cpp"), linkDir, writes("src/new.cpp"), realDir, res) &&
                  res == "src/new.cpp",
              "resolve links on: a file that does not exist yet conflicts under both names");
        Check(FindResourceConflict(writes("src/**"), linkDir, writes(realDir + "\\src\\a.cpp"), "", res),
              "resolve links on: a glob under the link matches the real path");
        Check(!FindResourceConflict(writes("src/a.cpp"), linkDir, writes("src/b.cpp"), realDir, res),
              "resolve links on: different files still do not conflict");
        Check(FindResourceConflict(writes("@editor:{root}"), linkDir + "\\src", writes("@editor:{root}"), realDir, res),
              "resolve links on: {root} is one checkout under both names");
        Check(FindResourceConflict(writes("**"), realDir, writes("inner/a.cpp"), realDir, res),
              "resolve links on: a conflict of the written names is kept for a link inside the scope");
        Check(!FindResourceConflict(writes("src/a.cpp"), linkDir, "box", writes("src/a.cpp"), realDir, "box", res),
              "resolve links on: remote paths are not resolved");
        Check(NormalizeResource("src/a.cpp", linkDir) == NormalizeResource(linkDir + "/src/a.cpp", ""),
              "resolve links on: the written form is unchanged");

        SetResourceLinkResolution(before);
        RemoveDirectoryW(innerW.c_str());
        RemoveDirectoryW(linkW.c_str());
        std::error_code ec;
        std::filesystem::remove_all(std::filesystem::path(base), ec);
    }

    {
        // Scoped named locks: @name:{root} is one lock per git checkout / worktree.
        wchar_t tmpW[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tmpW);
        std::wstring base = std::wstring(tmpW) + L"hancho-root-" + std::to_wstring(GetCurrentProcessId());
        CreateDirectoryW(base.c_str(), nullptr);
        CreateDirectoryW((base + L"/main").c_str(), nullptr);
        CreateDirectoryW((base + L"/main/.git").c_str(), nullptr);
        CreateDirectoryW((base + L"/main/sub").c_str(), nullptr);
        CreateDirectoryW((base + L"/wt").c_str(), nullptr);
        WriteFileAtomicWide(base + L"/wt/.git", "gitdir: elsewhere\n");
        CreateDirectoryW((base + L"/wt/sub").c_str(), nullptr);
        std::string mainSub = WideToUtf8(base + L"/main/sub");
        std::string mainDir = WideToUtf8(base + L"/main");
        std::string wtSub = WideToUtf8(base + L"/wt/sub");
        std::string rootMain = NormalizeResource("@Editor:{root}", mainSub);
        Check(rootMain == "@editor:" + NormalizeResource(mainDir, ""), "{root} becomes the git top level: " + rootMain);
        Check(NormalizeResource("@editor:{root}", mainDir) == rootMain, "{root} is the same from the top and a subfolder");
        Check(NormalizeResource("@editor:{root}", wtSub) != rootMain, "a worktree (.git file) is its own root");
        Check(NormalizeResource("@editor:{cwd}", mainSub) == "@editor:" + NormalizeResource(mainSub, ""), "{cwd} becomes the cwd");
        Check(NormalizeResource("@editor:{root}", "c:/no/such/dir", "remotebox") == "@editor:c:/no/such/dir",
              "{root} on a remote host stays the cwd");
        TaskQueueResources e1;
        e1.write = {"@editor:{root}"};
        std::string res;
        Check(FindResourceConflict(e1, mainSub, e1, mainDir, res), "same checkout -> scoped locks conflict");
        Check(!FindResourceConflict(e1, mainSub, e1, wtSub, res), "different worktrees -> scoped locks do not conflict");
        TaskQueueResources g1;
        g1.write = {"@editor"};
        Check(FindResourceConflict(g1, mainSub, g1, wtSub, res), "unscoped named lock still conflicts across worktrees");
    }

    {
        // Test report parser (success.testReport).
        TestReportSummary sum;
        Check(ParseTestReport("<testsuites><testsuite><testcase classname=\"a.B\" name=\"x\"/>"
                              "<testcase name=\"y\"><skipped/></testcase>"
                              "<testcase classname=\"a.B\" name=\"z &amp; w\"><error/></testcase></testsuite></testsuites>", sum) &&
              sum.total == 3 && sum.failed == 1 && sum.skipped == 1 &&
              sum.failedNames.size() == 1 && sum.failedNames[0] == "a.B.z & w",
              "JUnit: total, skipped and failed names");
        Check(ParseTestReport("<test-run><test-suite><test-case fullname=\"N.T.Pass\" result=\"Passed\"/>"
                              "<test-case fullname=\"N.T.Bad\" result=\"Failed\"><failure/></test-case>"
                              "<test-case fullname=\"N.T.Skip\" result=\"Skipped\"/></test-suite></test-run>", sum) &&
              sum.total == 3 && sum.failed == 1 && sum.skipped == 1 && sum.failedNames[0] == "N.T.Bad",
              "NUnit 3: result attribute");
        Check(ParseTestReport("<test-results><test-case name=\"Old.Ok\" executed=\"True\" result=\"Success\"/>"
                              "<test-case name=\"Old.Fail\" executed=\"True\" result=\"Failure\"/></test-results>", sum) &&
              sum.total == 2 && sum.failed == 1 && sum.failedNames[0] == "Old.Fail",
              "NUnit 2: Success / Failure");
        Check(!ParseTestReport("<testsuite tests=\"0\"></testsuite>", sum), "a report without test cases is rejected");
        Check(!ParseTestReport("not xml at all", sum), "garbage is rejected");
    }

    {
        // Hancho auto-notes test (doc/obsoleted/design-v3.md 3.4, task 053)
        std::wstring autoRecDir = dir + L"\\memory\\records";
        EnsureDirectoryWide(autoRecDir);

        // Rule 1: Same job name failed 3 times consecutively with same failure classification.
        AppendToLogFileWide(autoRecDir + L"\\2026-11.jsonl",
            "{\"schema\":\"hancho.memory.run/1\",\"id\":\"rr_auto_1\",\"jobId\":\"j_a1\","
            "\"jobName\":\"build\",\"taskqueue\":\"main\",\"attempt\":1,\"outcome\":\"failed\","
            "\"failure\":{\"class\":\"success_check_failed\",\"summary\":\"filesNewer missing\"},"
            "\"start\":\"2026-11-10T11:00:00Z\",\"durationSec\":10}\r\n"
            "{\"schema\":\"hancho.memory.run/1\",\"id\":\"rr_auto_2\",\"jobId\":\"j_a2\","
            "\"jobName\":\"build\",\"taskqueue\":\"main\",\"attempt\":1,\"outcome\":\"failed\","
            "\"failure\":{\"class\":\"success_check_failed\",\"summary\":\"filesNewer missing\"},"
            "\"start\":\"2026-11-10T11:05:00Z\",\"durationSec\":10}\r\n"
            "{\"schema\":\"hancho.memory.run/1\",\"id\":\"rr_auto_3\",\"jobId\":\"j_a3\","
            "\"jobName\":\"build\",\"taskqueue\":\"main\",\"attempt\":1,\"outcome\":\"failed\","
            "\"failure\":{\"class\":\"success_check_failed\",\"summary\":\"filesNewer missing\"},"
            "\"start\":\"2026-11-10T11:10:00Z\",\"durationSec\":10}\r\n");

        int n1 = CheckAndRecordAutoNotes("build", 0);
        Check(n1 == 1, "auto-notes: 3 consecutive failures trigger Rule 1");

        // Verify retrieval via search
        memory::Query q;
        q.kinds = {"note"};
        q.jobName = "build";
        std::string sres = memory::SearchJson(q);
        auto sj = nlohmann::json::parse(sres, nullptr, false);
        Check(sj.value("ok", false) && sj.value("totalMatched", 0) >= 1, "memory search finds auto note");

        // Verify note contents
        std::string noteId;
        if (sj.contains("results") && !sj["results"].empty()) {
            noteId = sj["results"][0].value("id", "");
            std::string text = sj["results"][0].value("summary", sj["results"][0].value("text", ""));
            Check(text.find("build failed 3 times in a row: success_check_failed (filesNewer)") != std::string::npos,
                  "Rule 1 text matches expected wording");
        }
        if (!noteId.empty()) {
            std::string noteJson = memory::GetJson(noteId, "note");
            auto nj = nlohmann::json::parse(noteJson, nullptr, false);
            std::string authorType;
            if (nj.contains("document") && nj["document"].is_object()) {
                if (nj["document"].contains("author") && nj["document"]["author"].is_object()) {
                    authorType = nj["document"]["author"].value("type", "");
                }
            } else if (nj.contains("author") && nj["author"].is_object()) {
                authorType = nj["author"].value("type", "");
            }
            Check(authorType == "hancho", "auto-note author is hancho");
            auto docObj = nj.contains("document") ? nj["document"] : nj;
            auto sources = docObj.value("sources", nlohmann::json::array());
            Check(sources.size() == 3 && sources[0] == "rr_auto_1" && sources[2] == "rr_auto_3",
                  "auto-note sources has 3 RunRecord ids");
        }

        // Rule 1 continuing: 4th consecutive failure should NOT create duplicate note
        AppendToLogFileWide(autoRecDir + L"\\2026-11.jsonl",
            "{\"schema\":\"hancho.memory.run/1\",\"id\":\"rr_auto_4\",\"jobId\":\"j_a4\","
            "\"jobName\":\"build\",\"taskqueue\":\"main\",\"attempt\":1,\"outcome\":\"failed\","
            "\"failure\":{\"class\":\"success_check_failed\",\"summary\":\"filesNewer missing\"},"
            "\"start\":\"2026-11-10T11:15:00Z\",\"durationSec\":10}\r\n");
        int n1_dup = CheckAndRecordAutoNotes("build", 0);
        Check(n1_dup == 0, "auto-notes: 4th consecutive failure does not duplicate note");

        // Rule 2: Duration exceeds 80% timeout across consecutive attempts
        AppendToLogFileWide(autoRecDir + L"\\2026-11.jsonl",
            "{\"schema\":\"hancho.memory.run/1\",\"id\":\"rr_slow_1\",\"jobId\":\"j_s1\","
            "\"jobName\":\"test\",\"taskqueue\":\"main\",\"attempt\":1,\"outcome\":\"succeeded\","
            "\"exitCode\":0,\"durationSec\":1600,\"timeoutSec\":1800,"
            "\"start\":\"2026-11-10T12:00:00Z\"}\r\n"
            "{\"schema\":\"hancho.memory.run/1\",\"id\":\"rr_slow_2\",\"jobId\":\"j_s2\","
            "\"jobName\":\"test\",\"taskqueue\":\"main\",\"attempt\":1,\"outcome\":\"succeeded\","
            "\"exitCode\":0,\"durationSec\":1700,\"timeoutSec\":1800,"
            "\"start\":\"2026-11-10T12:30:00Z\"}\r\n");

        int n2 = CheckAndRecordAutoNotes("test", 1800);
        Check(n2 == 1, "auto-notes: consecutive slow attempts trigger Rule 2");

        q.jobName = "test";
        sres = memory::SearchJson(q);
        sj = nlohmann::json::parse(sres, nullptr, false);
        if (sj.contains("results") && !sj["results"].empty()) {
            std::string text = sj["results"][0].value("summary", sj["results"][0].value("text", ""));
            Check(text.find("test is close to its timeout") != std::string::npos &&
                  text.find("/ limit 1800 s)") != std::string::npos,
                  "Rule 2 text matches p90 and timeout limit wording");
        }

        // Rule 2 continuing: 3rd consecutive slow attempt does not duplicate note
        AppendToLogFileWide(autoRecDir + L"\\2026-11.jsonl",
            "{\"schema\":\"hancho.memory.run/1\",\"id\":\"rr_slow_3\",\"jobId\":\"j_s3\","
            "\"jobName\":\"test\",\"taskqueue\":\"main\",\"attempt\":1,\"outcome\":\"succeeded\","
            "\"exitCode\":0,\"durationSec\":1650,\"timeoutSec\":1800,"
            "\"start\":\"2026-11-10T13:00:00Z\"}\r\n");
        int n2_dup = CheckAndRecordAutoNotes("test", 1800);
        Check(n2_dup == 0, "auto-notes: continuing slow attempts do not duplicate note");

        // Rule 3: Success after failure (diff of filesEdited)
        AppendToLogFileWide(autoRecDir + L"\\2026-11.jsonl",
            "{\"schema\":\"hancho.memory.run/1\",\"id\":\"rr_fix_1\",\"jobId\":\"j_f1\","
            "\"jobName\":\"lint\",\"taskqueue\":\"main\",\"attempt\":1,\"outcome\":\"failed\","
            "\"exitCode\":1,\"filesEdited\":[\"src/foo.cpp\"],"
            "\"failure\":{\"class\":\"exit_nonzero\",\"summary\":\"lint error\"},"
            "\"start\":\"2026-11-10T14:00:00Z\",\"durationSec\":5}\r\n"
            "{\"schema\":\"hancho.memory.run/1\",\"id\":\"rr_fix_2\",\"jobId\":\"j_f2\","
            "\"jobName\":\"lint\",\"taskqueue\":\"main\",\"attempt\":1,\"outcome\":\"succeeded\","
            "\"exitCode\":0,\"filesEdited\":[\"src/foo.cpp\",\"src/bar.cpp\"],"
            "\"start\":\"2026-11-10T14:05:00Z\",\"durationSec\":5}\r\n");

        int n3 = CheckAndRecordAutoNotes("lint", 0);
        Check(n3 == 1, "auto-notes: success after failure triggers Rule 3");

        q.jobName = "lint";
        sres = memory::SearchJson(q);
        sj = nlohmann::json::parse(sres, nullptr, false);
        if (sj.contains("results") && !sj["results"].empty()) {
            std::string text = sj["results"][0].value("summary", sj["results"][0].value("text", ""));
            Check(text.find("lint succeeded after a failure. Files possibly fixed: src/bar.cpp") != std::string::npos,
                  "Rule 3 text lists filesEdited diff");
        }

        // Verify memory_brief includes the auto-notes
        memory::BriefOptions bo;
        bo.jobName = "build";
        memory::BriefResult brief = memory::BuildBrief(bo);
        Check(brief.ok, "memory brief succeeds with auto-notes");
        Check(brief.text.find("Related notes") != std::string::npos &&
              brief.text.find("build failed 3 times in a row") != std::string::npos,
              "memory brief includes auto-notes in Related notes");
    }

    {
        // 072-1 Plain run state (runs outside a queue)
        std::string jid1 = TaskQueueManager::IssuePlainJobId(1234, "build");
        std::string jid2 = TaskQueueManager::IssuePlainJobId(1234, "build");
        Check(jid1.find("j_plain_") == 0 && jid1.find("build_1234_") != std::string::npos, "IssuePlainJobId formats correctly with name and pid");
        Check(jid1 != jid2, "IssuePlainJobId generates unique sequence numbers");

        // RecordPlainRun test
        TaskQueueManager plainTqm;
        PlainRunState run;
        run.jobId = "j_plain_manual_1";
        run.name = "deploy";
        run.command = "deploy.cmd --prod";
        run.cwd = "D:/wsgit/app";
        run.start = "2026-11-10 15:00:00";
        run.end = "2026-11-10 15:01:00";
        run.exitCode = 0;
        run.processId = 555;
        std::string recErr;
        bool ok = plainTqm.RecordPlainRun(run, recErr);
        Check(ok, "RecordPlainRun succeeds");
        std::wstring plainFilePath = PathJoinWide(GetLogsDirectoryWide(), L"taskqueues\\plain.json");
        Check(std::filesystem::exists(plainFilePath), "plain.json exists on disk");

        // Verify plain.json contents
        std::string plainJson = ReadFileUtf8Wide(plainFilePath);
        auto parsedPlain = nlohmann::json::parse(plainJson, nullptr, false);
        Check(!parsedPlain.is_discarded() && parsedPlain.value("name", "") == "plain", "plain.json has name 'plain'");
        bool foundJob = false;
        if (parsedPlain.contains("jobs") && parsedPlain["jobs"].is_array()) {
            for (const auto& j : parsedPlain["jobs"]) {
                if (j.value("id", "") == "j_plain_manual_1") {
                    foundJob = true;
                    Check(j.value("command", "") == "deploy.cmd --prod", "plain job command preserved");
                    Check(j.value("state", "") == "succeeded", "plain job exit 0 has state succeeded");
                    auto atts = j.value("attempts", nlohmann::json::array());
                    Check(atts.size() == 1 && atts[0].value("exit_code", -1) == 0 && atts[0].value("process_id", 0) == 555,
                          "plain job attempt facts preserved");
                    break;
                }
            }
        }
        Check(foundJob, "j_plain_manual_1 found in plain.json");

        // OnProcessFinished with an unqueued PID automatically records plain run
        plainTqm.OnProcessFinished(8888, 1, "failed");
        plainJson = ReadFileUtf8Wide(plainFilePath);
        parsedPlain = nlohmann::json::parse(plainJson, nullptr, false);
        bool foundUnqueued = false;
        if (parsedPlain.contains("jobs") && parsedPlain["jobs"].is_array()) {
            for (const auto& j : parsedPlain["jobs"]) {
                auto atts = j.value("attempts", nlohmann::json::array());
                if (!atts.empty() && atts[0].value("process_id", 0) == 8888) {
                    foundUnqueued = true;
                    Check(j.value("state", "") == "failed", "unqueued exit 1 has state failed");
                    Check(atts[0].value("exit_code", 0) == 1, "attempt exit_code 1");
                    break;
                }
            }
        }
        Check(foundUnqueued, "unqueued process finished is automatically recorded into plain.json");

        // Existing queue isolation: retry --failed ignores plain queue
        std::string retryErr;
        std::string retryResp = plainTqm.TaskQueueRetryFailed("", 0, false, false, retryErr);
        Check(retryResp.find("j_plain_") == std::string::npos, "TaskQueueRetryFailed ignores plain jobs");
    }

    // --- Suspend after a job and all other work become idle --------------------------------
    tqm.ShutdownTaskQueueManager();
    {
        std::wstring powerDir = dir + L"_power";
        CreateDirectoryW(powerDir.c_str(), nullptr);
        SetDataDirectoryOverride(powerDir);

        TaskQueueManager powerTqm;
        ProcessManager powerPm;
        powerTqm.SetProcessManager(&powerPm);
        powerPm.SetProcessFinishedCallback([&powerTqm](int pid, int ec, const std::string& kind) {
            powerTqm.OnProcessFinished(pid, ec, kind);
        });
        std::atomic<int> fired{0};
        std::atomic<int> shutDowns{0};
        powerTqm.SetSuspendCallback([&fired, &shutDowns](const std::string&, const std::string&,
                                                         const std::string& action) {
            fired.fetch_add(1);
            if (action == "shutdown") shutDowns.fetch_add(1);
        });

        std::string err;
        const std::string jobs = R"([
          {"id":"PW1","command":"cmd /c exit 0","summary":"final job","timeoutSec":30,"suspendWhenDone":true,"suspendDelaySec":1},
          {"id":"PW_HOLD","command":"cmd /c ping -n 4 127.0.0.1","summary":"other running","timeoutSec":30},
          {"id":"PW_DEP","command":"cmd /c exit 0","summary":"other pending","timeoutSec":30,"dependsOn":["PW_HOLD"]}
        ])";
        Check(JsonGetBool(powerTqm.TaskQueueAdd("powerq", jobs, 3, "", err), "ok", false),
              "power: jobs registered: " + err);
        Check(WaitForState(powerTqm, "PW1", "succeeded", 10000), "power: armed job finished");
        Sleep(1200);
        Check(fired.load() == 0, "power: waits for other jobs");
        Check(WaitForState(powerTqm, "PW_HOLD", "succeeded", 15000), "power: other job finished");
        Check(WaitForState(powerTqm, "PW_DEP", "succeeded", 15000), "power: dependent job finished");
        uint64_t powerStart = GetNowTickMs();
        while (fired.load() == 0 && GetNowTickMs() - powerStart < 8000) Sleep(100);
        Check(fired.load() == 1, "power: fires after all work is idle");
        std::string getResp = powerTqm.TaskQueueGet("PW1", false, 0, err);
        Check(!JsonGetBool(getResp, "suspend_when_done", true), "power: flag cleared after firing");

        const std::string cancelJob =
            R"([{"id":"PW2","command":"cmd /c ping -n 4 127.0.0.1","summary":"cancel me","timeoutSec":30,"suspendWhenDone":true,"suspendDelaySec":1}])";
        Check(JsonGetBool(powerTqm.TaskQueueAdd("powerq2", cancelJob, 0, "", err), "ok", false),
              "power: cancel job added");
        Check(WaitForState(powerTqm, "PW2", "running", 10000), "power: cancel job running");
        std::string cancelResp = powerTqm.ClearPowerWhenDone(err);
        Check(JsonGetInt(cancelResp, "cleared", 0) == 1, "power: cancel clears the armed flag");
        Check(!JsonGetBool(powerTqm.PowerStatusJson(), "armed", true),
              "power: status reports not armed");
        int firedBefore = fired.load();
        Check(WaitForState(powerTqm, "PW2", "succeeded", 15000), "power: cancel job finished");
        Sleep(1500);
        Check(fired.load() == firedBefore, "power: cancel prevents suspend");

        // A shutdown request arms the same monitor but runs the shutdown action.
        const std::string shutJob =
            R"([{"id":"PW3","command":"cmd /c exit 0","summary":"shutdown job","timeoutSec":30,"shutdownWhenDone":true,"shutdownDelaySec":1}])";
        Check(JsonGetBool(powerTqm.TaskQueueAdd("powerq3", shutJob, 0, "", err), "ok", false),
              "power: shutdown job added");
        Check(WaitForState(powerTqm, "PW3", "succeeded", 15000), "power: shutdown job finished");
        uint64_t shutStart = GetNowTickMs();
        while (shutDowns.load() == 0 && GetNowTickMs() - shutStart < 8000) Sleep(100);
        Check(shutDowns.load() == 1, "power: shutdown fires with the shutdown action");
        const std::string shutStatus = powerTqm.PowerStatusJson();
        Check(!JsonGetBool(shutStatus, "armed", true), "power: shutdown flag cleared");

        powerTqm.SetSuspendCallback(nullptr);
        powerPm.SetProcessFinishedCallback(nullptr);
        powerTqm.ShutdownTaskQueueManager();
        powerTqm.SetProcessManager(nullptr);
        SetDataDirectoryOverride(dir);
    }

    // --- 090-2 Hang Detection tests ------------------------------------------
    {
        TaskQueueManager hangTqm;
        ProcessManager hangPm;
        hangTqm.SetProcessManager(&hangPm);
        hangPm.SetProcessFinishedCallback([&hangTqm](int pid, int ec, const std::string& kind) {
            hangTqm.OnProcessFinished(pid, ec, kind);
        });

        // Test 3: Worker idle defaults: dummy worker without explicit idle receives default 180s/600s
        std::string defWorkerJson =
            R"([{"id":"DW_DEF","command":"cmd /c exit 0","summary":"default idle worker","agent":"claude","timeoutSec":30}])";
        Check(JsonGetBool(hangTqm.TaskQueueAdd("defq", defWorkerJson, 0, "", err), "ok", false),
              "default worker added: " + err);
        std::string dwGet = hangTqm.TaskQueueGet("DW_DEF", false, 0, err);
        Check(dwGet.find("\"first_event_sec\":180") != std::string::npos,
              "worker without idle receives default first_event_sec 180: " + dwGet);
        Check(dwGet.find("\"output_sec\":600") != std::string::npos,
              "worker without idle receives default output_sec 600: " + dwGet);

        // Dummy worker with idle: 0 explicitly set does NOT inherit defaults (remains 0)
        std::string zeroWorkerJson =
            R"([{"id":"DW_ZERO","command":"cmd /c exit 0","summary":"disabled idle worker","agent":"claude","idle":0,"timeoutSec":30}])";
        Check(JsonGetBool(hangTqm.TaskQueueAdd("defq", zeroWorkerJson, 0, "", err), "ok", false),
              "zero worker added: " + err);
        std::string zwGet = hangTqm.TaskQueueGet("DW_ZERO", false, 0, err);
        Check(zwGet.find("\"first_event_sec\":0") != std::string::npos,
              "worker with idle: 0 keeps first_event_sec 0: " + zwGet);
        Check(zwGet.find("\"output_sec\":0") != std::string::npos,
              "worker with idle: 0 keeps output_sec 0: " + zwGet);

        // Test 4: Legacy job JSON compatibility: non-worker or job without first_event_sec parses with firstEventSec == 0
        std::string legJson =
            R"([{"id":"DW_LEG","command":"cmake --build .","summary":"cmake build","timeoutSec":30}])";
        Check(JsonGetBool(hangTqm.TaskQueueAdd("defq", legJson, 0, "", err), "ok", false),
              "legacy non-worker added: " + err);
        std::string legGet = hangTqm.TaskQueueGet("DW_LEG", false, 0, err);
        Check(legGet.find("\"first_event_sec\":0") != std::string::npos,
              "non-worker keeps first_event_sec 0: " + legGet);

        // Test with config.json override for worker_idle_defaults
        {
            std::wstring cfgFile = PathJoinWide(GetEffectiveDataDirectoryWide(), L"config.json");
            std::string oldCfg = ReadFileUtf8Wide(cfgFile);
            WriteFileAtomicWide(cfgFile,
                R"({"taskqueue":{"worker_idle_defaults":{"first_event_sec":75,"output_sec":350}}})");
            std::string cfgWorkerJson =
                R"([{"id":"DW_CFG","command":"cmd /c exit 0","summary":"cfg idle worker","agent":"claude","timeoutSec":30}])";
            Check(JsonGetBool(hangTqm.TaskQueueAdd("defq", cfgWorkerJson, 0, "", err), "ok", false),
                  "cfg worker added: " + err);
            std::string cfgGet = hangTqm.TaskQueueGet("DW_CFG", false, 0, err);
            Check(cfgGet.find("\"first_event_sec\":75") != std::string::npos,
                  "worker idle defaults honored from config.json first_event_sec: " + cfgGet);
            Check(cfgGet.find("\"output_sec\":350") != std::string::npos,
                  "worker idle defaults honored from config.json output_sec: " + cfgGet);
            if (!oldCfg.empty()) {
                WriteFileAtomicWide(cfgFile, oldCfg);
            } else {
                DeleteFileW(cfgFile.c_str());
            }
        }

        // Test 1: Startup hang triggers: sleep dummy worker without emitting JSON terminates via firstEventSec as startup_timed_out
        std::string hang1Json =
            R"JSON([{"id":"HANG1","name":"claude","command":"cmd /c ping -n 10 127.0.0.1 >nul","summary":"hang worker","idle":{"first_event_sec":2},"timeoutSec":30,"maxAttempts":1}])JSON";
        Check(JsonGetBool(hangTqm.TaskQueueAdd("hangq", hang1Json, 0, "", err), "ok", false),
              "hang1 added: " + err);
        Check(WaitForState(hangTqm, "HANG1", "failed", 10000), "hang1 failed via startup_timed_out");
        std::string h1Resp = hangTqm.TaskQueueGet("HANG1", false, 0, err);
        auto h1Json = ParseJobJson(h1Resp);
        Check(h1Json.is_object() && !h1Json["attempts"].empty(), "hang1 has attempt record");
        if (h1Json.is_object() && !h1Json["attempts"].empty()) {
            const auto& att = h1Json["attempts"][0];
            Check(att.value("reason", "") == "startup_timed_out",
                  "hang1 attempt reason is startup_timed_out (got " + att.value("reason", "") + ")");
            Check(att.contains("failure") && att["failure"].is_object(), "hang1 has failure diagnostic");
            if (att.contains("failure") && att["failure"].is_object()) {
                Check(att["failure"].value("class", "") == "startup_hang",
                      "hang1 failure class is startup_hang (got " + att["failure"].value("class", "") + ")");
                const auto& detail = att["failure"].value("detail", nlohmann::json::object());
                Check(detail.value("endKind", "") == "startup_timed_out",
                      "hang1 failure detail endKind is startup_timed_out");
                Check(detail.value("idleFirstEventSec", 0) == 2,
                      "hang1 failure detail idleFirstEventSec is 2");
                Check(detail.contains("processTree") && detail["processTree"].is_array(),
                      "hang1 failure detail contains processTree snapshot");
                if (detail.contains("processTree") && detail["processTree"].is_array()) {
                    Check(!detail["processTree"].empty(),
                          "hang1 processTree snapshot captured running processes");
                }
            }
        }

        // Test 2: Raw output does not prevent startup hang: emitting raw non-JSON text still terminates via firstEventSec
        std::wstring chatterBat = dir + L"\\chatter.bat";
        WriteFileAtomicWide(chatterBat, "@echo off\r\n:loop\r\necho chatter\r\nping -n 2 127.0.0.1 >nul\r\ngoto loop\r\n");
        std::string chatterCmd = "cmd /c \"" + WideToUtf8(chatterBat) + "\"";
        std::string hang2Json =
            R"JSON([{"id":"HANG2","name":"claude","command":")JSON" + JsonEscape(chatterCmd) +
            R"JSON( --json-stream","summary":"raw chatter worker","idle":{"first_event_sec":2},"timeoutSec":30,"maxAttempts":1}])JSON";
        Check(JsonGetBool(hangTqm.TaskQueueAdd("hangq", hang2Json, 0, "", err), "ok", false),
              "hang2 added: " + err);
        Check(WaitForState(hangTqm, "HANG2", "failed", 10000), "hang2 failed despite raw non-JSON output");
        std::string h2Resp = hangTqm.TaskQueueGet("HANG2", false, 0, err);
        auto h2Json = ParseJobJson(h2Resp);
        if (h2Json.is_object() && !h2Json["attempts"].empty()) {
            const auto& att = h2Json["attempts"][0];
            Check(att.value("reason", "") == "startup_timed_out",
                  "hang2 attempt reason is startup_timed_out with raw output");
            if (att.contains("failure") && att["failure"].is_object()) {
                Check(att["failure"].value("class", "") == "startup_hang",
                      "hang2 failure class is startup_hang");
            }
        }

        hangPm.SetProcessFinishedCallback(nullptr);
        hangTqm.ShutdownTaskQueueManager();
        hangTqm.SetProcessManager(nullptr);
    }

    // 090-3: takeover / complete with recorded decision and dependent propagation.
    {
        TaskQueueManager toTqm;
        ProcessManager toPm;
        toTqm.SetProcessManager(&toPm);
        toPm.SetProcessFinishedCallback([&toTqm](int pid, int ec, const std::string& kind) {
            toTqm.OnProcessFinished(pid, ec, kind);
        });
        // A separate queue lets us hold jobs pending while the takeover record is made.
        Check(JsonGetBool(toTqm.TaskQueueAdd("tkq",
              R"([{"id":"TK-INIT","command":"cmd /c exit 0","summary":"init","timeoutSec":30,"maxAttempts":1}])",
              0, "", err), "ok", false), "tkq init job added: " + err);
        Check(JsonGetBool(toTqm.TaskQueuePause("tkq", true, err), "ok", false), "tkq paused: " + err);
        std::string tkJobs = R"([
            {"id":"TK-A","command":"cmd /c exit 0","summary":"taken over A","timeoutSec":30,"maxAttempts":1},
            {"id":"TK-B","command":"cmd /c exit 0","summary":"dependent B","timeoutSec":30,"maxAttempts":1,"depends_on":["TK-A"]},
            {"id":"TK-C","command":"cmd /c exit 0","summary":"taken over C","timeoutSec":30,"maxAttempts":1},
            {"id":"TK-D","command":"cmd /c exit 0","summary":"dependent D","timeoutSec":30,"maxAttempts":1,"depends_on":["TK-C"]}
        ])";
        Check(JsonGetBool(toTqm.TaskQueueAdd("tkq", tkJobs, 0, "", err), "ok", false),
              "takeover jobs added: " + err);
        Check(GetState(toTqm, "TK-A") == "pending", "TK-A starts pending");
        Check(GetState(toTqm, "TK-B") == "pending", "TK-B starts pending");

        // A succeeded job cannot be taken over.
        Check(JsonGetBool(toTqm.TaskQueueAdd("tkokq",
              R"([{"id":"TK-OK","command":"cmd /c exit 0","summary":"ok","timeoutSec":30,"maxAttempts":1}])",
              0, "", err), "ok", false), "TK-OK added: " + err);
        Check(WaitForState(toTqm, "TK-OK", "succeeded", 10000), "TK-OK succeeded");
        std::string errSucceeded;
        std::string respSucceeded = toTqm.TaskQueueTakeover("TK-OK", "cli", "because", errSucceeded);
        Check(!JsonGetBool(respSucceeded, "ok", false) && !errSucceeded.empty(),
              "takeover rejects a succeeded job: " + errSucceeded);

        // reason is mandatory.
        std::string errNoReason;
        std::string respNoReason = toTqm.TaskQueueTakeover("TK-A", "cli", "", errNoReason);
        Check(!JsonGetBool(respNoReason, "ok", false) && !errNoReason.empty(),
              "takeover rejects a missing reason: " + errNoReason);

        // Take over TK-A and inspect the recorded decision.
        std::string errTake;
        std::string respTake = toTqm.TaskQueueTakeover("TK-A", "cli", "supervisor handles this", errTake);
        Check(JsonGetBool(respTake, "ok", false) && errTake.empty(), "takeover TK-A: " + errTake);
        Check(GetState(toTqm, "TK-A") == "takenOver", "TK-A is takenOver");
        auto tkA = ParseJobJson(toTqm.TaskQueueGet("TK-A", false, 0, err));
        Check(tkA.contains("takeover") && tkA["takeover"].value("by", "") == "cli" &&
              tkA["takeover"].value("reason", "") == "supervisor handles this" &&
              !tkA["takeover"].value("at", "").empty(),
              "takeover record has by/reason/at");

        // Complete is required with a reason; dependents must not advance before it.
        std::string errNoCompleteReason;
        std::string respNoCompleteReason =
            toTqm.TaskQueueComplete("TK-A", "", "succeeded", "", errNoCompleteReason);
        Check(!JsonGetBool(respNoCompleteReason, "ok", false) && !errNoCompleteReason.empty(),
              "complete rejects a missing reason: " + errNoCompleteReason);
        Sleep(300);
        Check(GetState(toTqm, "TK-B") == "pending", "TK-B stays pending before complete");

        std::string errComplete;
        std::string respComplete = toTqm.TaskQueueComplete(
            "TK-A", "reports/tk-a.md", "succeeded", "done by supervisor", errComplete);
        Check(JsonGetBool(respComplete, "ok", false) && errComplete.empty(), "complete TK-A: " + errComplete);
        tkA = ParseJobJson(toTqm.TaskQueueGet("TK-A", false, 0, err));
        Check(GetState(toTqm, "TK-A") == "takenOver", "TK-A stays takenOver after complete");
        Check(tkA["takeover"].value("result", "") == "succeeded" &&
              !tkA["takeover"].value("completed_at", "").empty() &&
              tkA["takeover"].value("report", "") == "reports/tk-a.md" &&
              tkA["takeover"].value("completion_reason", "") == "done by supervisor",
              "complete record has result/completed_at/report/completion_reason");

        // A failed takeover result blocks its dependent.
        Check(JsonGetBool(toTqm.TaskQueueTakeover("TK-C", "cli", "supervisor stops delegation", errTake),
                          "ok", false), "takeover TK-C: " + errTake);
        Check(JsonGetBool(toTqm.TaskQueueComplete("TK-C", "", "failed", "unresolved", errComplete),
                          "ok", false), "complete TK-C failed: " + errComplete);

        // Resume the queue: B advances on the succeeded takeover, D is blocked by the failed one.
        Check(JsonGetBool(toTqm.TaskQueuePause("tkq", false, err), "ok", false), "tkq resumed: " + err);
        Check(WaitForState(toTqm, "TK-B", "succeeded", 10000),
              "TK-B succeeded after takeover completed with succeeded result");
        Check(WaitForState(toTqm, "TK-D", "blocked", 10000),
              "TK-D blocked after takeover completed with failed result");

        TaskQueueCounts counts = toTqm.GetJobCounts();
        Check(counts.takenOver >= 2, "counts include takenOver jobs");
        toPm.SetProcessFinishedCallback(nullptr);
        toTqm.ShutdownTaskQueueManager();
        toTqm.SetProcessManager(nullptr);
    }

    // ------------------------------------------------------------------
    // 091-6: shared engine health / circuit breaker
    // ------------------------------------------------------------------
    {
        namespace eh = engine_health;
        const std::wstring dataDir = PathJoinWide(dir, L"0916-smoke");  // per run: parallel runs must not share it
        EnsureDirectoryWide(dataDir);
        SetDataDirectoryOverride(dataDir);
        WriteFileAtomicWide(PathJoinWide(dataDir, L"config.json"),
            R"({"engine_health":{"probe_initial_sec":1,"probe_max_sec":2,"probe_timeout_sec":3}})");
        WriteFileAtomicWide(PathJoinWide(dataDir, L"engines.json"),
            R"({"engines":{"okdummy":{"command":"cmd /c echo OK","stream":"dummy","models":["m1","m2","m4","m9"]},)"
            R"("hangdummy":{"command":"cmd /c ping -n 5 127.0.0.1 >nul","stream":"dummy","models":["m1"]}},)"
            R"("default":"okdummy"})");
        const std::wstring healthPath = eh::DefaultPath();
        RemoveFileWide(healthPath);
        RemoveFileWide(eh::EventsPath());
        RemoveFileWide(PathJoinWide(dataDir, L"probes.json"));
        RemoveFileWide(PathJoinWide(dataDir, L"llms.json"));
        RemoveFileWide(PathJoinWide(PathJoinWide(dataDir, L"taskqueues"), L"eh.json"));
        const eh::Settings settings = eh::LoadSettings();
        Check(settings.probeInitialSec == 1 && settings.probeMaxSec == 2 &&
              settings.probeTimeoutSec == 3, "0916: shortened config keys are read");
        const int64_t t0 = eh::NowEpochMs();

        // (1) startup_hang marks an engine down and writes engineDown.
        Check(eh::MarkDown(healthPath, "hangdummy", "m1", "startup_hang", "no events", t0, 0, settings),
              "0916: startup_hang marks engine down");
        eh::Store store;
        std::string errH;
        Check(eh::Load(healthPath, store, errH), "0916: state file loads: " + errH);
        Check(eh::IsDown(store, "hangdummy", "m1"), "0916: engine is down");
        const eh::Entry* downEntry = eh::Find(store, "hangdummy", "m1");
        Check(downEntry && downEntry->reason == "startup_hang" && downEntry->probeCount == 0 &&
              downEntry->nextProbeAtMs >= t0 + 900, "0916: down fields since/reason/nextProbeAt");
        Check(!eh::ProbeDue(*downEntry, t0) && eh::ProbeDue(*downEntry, t0 + 1100),
              "0916: nextProbeAt gates the first probe");
        Check(ReadFileUtf8Wide(eh::EventsPath()).find("\"engineDown\"") != std::string::npos,
              "0916: engineDown event is written");

        // (4) backoff doubles from 1s to 2s after a failed probe, preserving initial down reason.
        Check(eh::RecordFailedProbe(healthPath, "hangdummy", "m1", "probe_failed", "still silent",
                                    t0 + 1100, settings), "0916: failed probe recorded");
        Check(eh::Load(healthPath, store, errH), "0916: state reloads after probe");
        downEntry = eh::Find(store, "hangdummy", "m1");
        Check(downEntry && downEntry->probeCount == 1 &&
              downEntry->reason == "startup_hang" &&
              downEntry->lastProbeFailure == "probe_failed" &&
              downEntry->nextProbeAtMs >= t0 + 1100 + 1900,
              "0916: backoff interval doubles and keeps initial down reason");

        // (4b) manual probe sync marks a down engine healthy.
        Check(eh::IsEngineDown(healthPath, "hangdummy", "m1"), "0916: IsEngineDown reports true");
        eh::SyncManualProbe(healthPath, "hangdummy", "m1", true, "", "ok", t0 + 1200, settings);
        Check(!eh::IsEngineDown(healthPath, "hangdummy", "m1"),
              "0916: SyncManualProbe(ok) recovers engine");
        Check(eh::MarkDown(healthPath, "hangdummy", "m1", "startup_hang", "no events", t0, 0, settings),
              "0916: re-mark hangdummy down for persistence check");

        // (5) explicit retryAt holds probing even after nextProbeAt.
        Check(eh::MarkDown(healthPath, "okdummy", "m2", "rate_limited", "quota exhausted",
                           t0, t0 + 60000, settings), "0916: rate_limited marks engine down");
        Check(eh::Load(healthPath, store, errH), "0916: state reloads for retryAt");
        const eh::Entry* quotaEntry = eh::Find(store, "okdummy", "m2");
        Check(quotaEntry && quotaEntry->retryAtMs == t0 + 60000 &&
              !eh::ProbeDue(*quotaEntry, t0 + 5000), "0916: no probe before retryAt");

        // (7) a fresh Load sees the persisted state.
        eh::Store restored;
        Check(eh::Load(healthPath, restored, errH) && eh::IsDown(restored, "hangdummy", "m1") &&
              eh::IsDown(restored, "okdummy", "m2"), "0916: state survives a fresh load");
        Check(ReadFileUtf8Wide(healthPath).find("\"nextProbeAt\"") != std::string::npos,
              "0916: state file has the documented fields");

        // (6) manual --reset equivalent.
        Check(eh::Reset(healthPath, "okdummy", "m2", eh::NowEpochMs()), "0916: reset succeeds");
        Check(eh::Load(healthPath, store, errH) && !eh::IsDown(store, "okdummy", "m2"),
              "0916: reset returns the engine to healthy");
        Check(ReadFileUtf8Wide(eh::EventsPath()).find("\"engineRecovered\"") != std::string::npos,
              "0916: engineRecovered event is written");

        // Diagnosis context: recent success + another 0-event failure => quota_suspected.
        TaskQueueFailureInput diagIn;
        diagIn.engine = "opencode";
        diagIn.model = "opencode-go/deepseek-v4.1-flash";
        diagIn.endKind = "startup_timed_out";
        diagIn.recentSuccess = true;
        diagIn.otherZeroEventFailure = true;
        diagIn.engineDown = true;
        TaskQueueFailureDiagnostic diag = ClassifyTaskQueueFailure(diagIn);
        bool hasQuota = false, hasEngineDown = false;
        for (const auto& c : diag.likelyCauses) if (c.id == "quota_suspected") hasQuota = true;
        for (const auto& s : diag.nextSteps) if (s.action == "engine_down") hasEngineDown = true;
        Check(diag.failureClass == "startup_hang" && hasQuota,
              "0916: quota_suspected added to likelyCauses");
        Check(hasEngineDown, "0916: engine_down added to nextSteps");

        // (1/2) held job does not start; a different engine is unaffected.
        TaskQueueManager ehTqm;
        ProcessManager ehPm;
        ehTqm.SetProcessManager(&ehPm);
        ehPm.SetProcessFinishedCallback([&ehTqm](int pid, int ec, const std::string& kind) {
            ehTqm.OnProcessFinished(pid, ec, kind);
        });
        eh::MarkDown(healthPath, "hangdummy", "m1", "startup_hang", "no events",
                     eh::NowEpochMs(), 0, settings);
        std::string errAdd;
        const std::string addHeld = ehTqm.TaskQueueAdd("eh",
            R"([{"id":"EH-HELD","summary":"held","command":"cmd /c echo OK -Engine hangdummy -Model m1","timeout_sec":10,"max_attempts":2}])",
            1, "", errAdd);
        Check(JsonGetBool(addHeld, "ok", false), "0916: held job added: " + errAdd + " " + addHeld);
        const std::string addOther = ehTqm.TaskQueueAdd("eh",
            R"([{"id":"EH-OTHER","summary":"other","command":"cmd /c echo OK -Engine okdummy -Model m9","timeout_sec":10,"max_attempts":1}])",
            1, "", errAdd);
        Check(JsonGetBool(addOther, "ok", false), "0916: other-engine job added: " + errAdd + " " + addOther);
        Sleep(700);
        Check(GetState(ehTqm, "EH-HELD") == "pending", "0916: down engine's job stays pending");
        // The scheduler tick writes the hold reason asynchronously; poll for it (up to 5 s)
        // instead of relying on the fixed 700 ms sleep above, which is flaky under load.
        std::string heldJson;
        bool sawHoldReason = false;
        for (int attempt = 0; attempt < 50 && !sawHoldReason; ++attempt) {
            heldJson = ehTqm.TaskQueueGet("EH-HELD", false, 0, errAdd);
            sawHoldReason = heldJson.find("engine down: hangdummy/m1") != std::string::npos;
            if (!sawHoldReason) Sleep(100);
        }
        Check(sawHoldReason, "0916: list shows the hold reason");
        Check(WaitForState(ehTqm, "EH-OTHER", "succeeded", 8000),
              "0916: other engine's job succeeds");
        Check(eh::Reset(healthPath, "hangdummy", "m1", eh::NowEpochMs()),
              "0916: manual recovery of hangdummy");
        Check(WaitForState(ehTqm, "EH-HELD", "succeeded", 8000),
              "0916: held job starts after recovery");

        // (3) core auto-probe: down engine recovers and the waiting job is released.
        eh::MarkDown(healthPath, "okdummy", "m4", "startup_hang", "no events",
                     eh::NowEpochMs(), 0, settings);
        const std::string addProbe = ehTqm.TaskQueueAdd("eh",
            R"([{"id":"EH-PROBE","summary":"probe","command":"cmd /c echo OK -Engine okdummy -Model m4","timeout_sec":10,"max_attempts":1}])",
            1, "", errAdd);
        Check(JsonGetBool(addProbe, "ok", false), "0916: auto-probe job added: " + errAdd + " " + addProbe);
        Check(WaitForState(ehTqm, "EH-PROBE", "succeeded", 12000),
              "0916: core probe restores health and starts the waiting job");
        Check(eh::Load(healthPath, store, errH) && !eh::IsDown(store, "okdummy", "m4"),
              "0916: engine is healthy after the successful probe");

        // (3b) immediate probe on assignment when nextProbeAt<=now && retryAt<=now.
        {
            const int64_t nowImm = eh::NowEpochMs();
            Check(eh::MarkDown(healthPath, "okdummy", "m4", "startup_hang", "no events",
                               nowImm - 5000, 0, settings),
                  "0916: mark okdummy/m4 down in the past (nextProbeAt <= now)");
            Check(eh::Load(healthPath, store, errH) && eh::IsDown(store, "okdummy", "m4"),
                  "0916: okdummy/m4 is down before immediate probe");
            Check(eh::ProbeEngineIfDue(healthPath, "okdummy", "m4", nowImm, settings),
                  "0916: ProbeEngineIfDue probes immediately and recovers healthy engine");
            Check(eh::Load(healthPath, store, errH) && !eh::IsDown(store, "okdummy", "m4"),
                  "0916: okdummy/m4 is healthy after ProbeEngineIfDue");

            // Respects retryAt > now even when nextProbeAt <= now.
            Check(eh::MarkDown(healthPath, "okdummy", "m4", "rate_limited", "quota",
                               nowImm - 5000, nowImm + 60000, settings),
                  "0916: mark okdummy/m4 down with future retryAt");
            Check(!eh::ProbeEngineIfDue(healthPath, "okdummy", "m4", nowImm, settings),
                  "0916: ProbeEngineIfDue does not probe before retryAt");
            Check(eh::Load(healthPath, store, errH) && eh::IsDown(store, "okdummy", "m4"),
                  "0916: okdummy/m4 stays down when retryAt > now");
            Check(eh::Reset(healthPath, "okdummy", "m4", eh::NowEpochMs()),
                  "0916: reset okdummy/m4 after retryAt check");

            // Scheduler assignment path: job on a due-down engine recovers immediately without switching.
            Check(eh::MarkDown(healthPath, "okdummy", "m4", "startup_hang", "no events",
                               eh::NowEpochMs() - 5000, 0, settings),
                  "0916: mark okdummy/m4 down with due nextProbeAt for scheduler assignment");
            const std::string addImm = ehTqm.TaskQueueAdd("eh",
                R"([{"id":"EH-IMM-PROBE","summary":"imm-probe","command":"cmd /c echo OK -Engine okdummy -Model m4","timeout_sec":10,"max_attempts":1}])",
                1, "", errAdd);
            Check(JsonGetBool(addImm, "ok", false), "0916: immediate-probe job added: " + errAdd + " " + addImm);
            Check(WaitForState(ehTqm, "EH-IMM-PROBE", "succeeded", 8000),
                  "0916: due-down engine probed immediately on assignment and job succeeds");
            Check(eh::Load(healthPath, store, errH) && !eh::IsDown(store, "okdummy", "m4"),
                  "0916: okdummy/m4 is healthy after scheduler immediate probe");
        }

        // (18) approved worker-list switch on a down engine, and engine_switch:false.
        const std::wstring llmPath = llm::DefaultPath();
        RemoveFileWide(llmPath);
        llm::Add(llmPath, "worker", "swA", "mA", "", 1, true, "", "dashboard", "");
        llm::Add(llmPath, "worker", "swB", "mB", "", 2, true, "", "dashboard", "");
        llm::Add(llmPath, "worker", "swC", "mC", "", 3, true, "", "dashboard", "");
        llm::Add(llmPath, "worker", "swD", "mD", "", 4, true, "", "dashboard", "");
        eh::MarkDown(healthPath, "swA", "mA", "startup_hang", "no events",
                     eh::NowEpochMs(), 0, settings);
        const std::string addSwitch = ehTqm.TaskQueueAdd("eh",
            R"([{"id":"EH-SWITCH","summary":"switch","command":"cmd /c echo OK -Engine swA -Model mA","timeout_sec":10,"max_attempts":1}])",
            1, "", errAdd);
        Check(JsonGetBool(addSwitch, "ok", false), "0916: switch job added: " + errAdd + " " + addSwitch);
        Check(WaitForState(ehTqm, "EH-SWITCH", "succeeded", 10000),
              "0916: job switches to the next approved worker-list candidate");
        const nlohmann::json switched = ParseJobJson(ehTqm.TaskQueueGet("EH-SWITCH", false, 0, errAdd));
        Check(switched.value("command", "").find("swB") != std::string::npos &&
              switched.value("notes", "").find("worker list #2") != std::string::npos,
              "0916: switch records the approving list row in job notes");

        eh::MarkDown(healthPath, "swC", "mC", "startup_hang", "no events",
                     eh::NowEpochMs(), 0, settings);
        const std::string addNoSwitch = ehTqm.TaskQueueAdd("eh",
            R"([{"id":"EH-NOSWITCH","summary":"no switch","command":"cmd /c echo OK -Engine swC -Model mC","timeout_sec":10,"max_attempts":1,"engine_switch":false}])",
            1, "", errAdd);
        Check(JsonGetBool(addNoSwitch, "ok", false), "0916: no-switch job added: " + errAdd + " " + addNoSwitch);
        Sleep(700);
        Check(GetState(ehTqm, "EH-NOSWITCH") == "pending",
              "0916: engine_switch:false keeps the job held on its down engine");

        // 2026-12-23: switching must rewrite -Engine/-Model individually and must not
        // corrupt a model name that contains the engine name (claude -> agy inside
        // claude-haiku-5-5 used to produce agy-haiku-5-5).
        llm::Add(llmPath, "worker", "claude", "claude-haiku-5-5", "", 5, true, "", "dashboard", "");
        llm::Add(llmPath, "worker", "agy", "agy-other", "", 6, true, "", "dashboard", "");
        eh::MarkDown(healthPath, "claude", "claude-haiku-5-5", "startup_hang", "no events",
                     eh::NowEpochMs(), 0, settings);
        const std::string addModelSwitch = ehTqm.TaskQueueAdd("eh",
            R"([{"id":"EH-MODELSWITCH","summary":"model switch","command":"cmd /c echo OK -Engine claude -Model claude-haiku-5-5","timeout_sec":10,"max_attempts":1}])",
            1, "", errAdd);
        Check(JsonGetBool(addModelSwitch, "ok", false),
              "2026-12-23: model-switch job added: " + errAdd + " " + addModelSwitch);
        Check(WaitForState(ehTqm, "EH-MODELSWITCH", "succeeded", 10000),
              "2026-12-23: model-switch job succeeds on the candidate");
        const nlohmann::json modelSwitched =
            ParseJobJson(ehTqm.TaskQueueGet("EH-MODELSWITCH", false, 0, errAdd));
        const std::string modelCmd = modelSwitched.value("command", "");
        Check(modelCmd.find("-Engine agy") != std::string::npos &&
              modelCmd.find("-Model agy-other") != std::string::npos &&
              modelCmd.find("agy-haiku-5-5") == std::string::npos,
              "2026-12-23: engine switch keeps the model name intact: " + modelCmd);

        auto waitForCommand = [&](const std::string& id, const std::string& needle, bool present,
                                  int timeoutMs) {
            uint64_t start = GetNowTickMs();
            nlohmann::json j;
            while (static_cast<int>(GetNowTickMs() - start) < timeoutMs) {
                std::string e;
                j = ParseJobJson(ehTqm.TaskQueueGet(id, false, 0, e));
                const bool has = j.is_object() &&
                                 j.value("command", std::string()).find(needle) != std::string::npos;
                if (has == present) return j;
                Sleep(100);
            }
            std::string e;
            return ParseJobJson(ehTqm.TaskQueueGet(id, false, 0, e));
        };

        // 2026-12-23: a switched job that has not started returns to its original engine/model
        // when a manual probe marks the original engine healthy again.
        Check(JsonGetBool(ehTqm.TaskQueuePause("eh", true, errAdd), "ok", false),
              "2026-12-23: pause eh for restore test: " + errAdd);
        eh::MarkDown(healthPath, "claude", "claude-haiku-5-5", "startup_hang", "no events",
                     eh::NowEpochMs(), 0, settings);
        const std::string addRestore = ehTqm.TaskQueueAdd("eh",
            R"([{"id":"EH-RESTORE","summary":"restore","command":"cmd /c echo OK -Engine claude -Model claude-haiku-5-5","timeout_sec":10,"max_attempts":1}])",
            1, "", errAdd);
        Check(JsonGetBool(addRestore, "ok", false),
              "2026-12-23: restore job added: " + errAdd + " " + addRestore);
        nlohmann::json restoreSwitched = waitForCommand("EH-RESTORE", "-Engine agy", true, 6000);
        Check(restoreSwitched.value("command", std::string()).find("-Model agy-other") != std::string::npos,
              "2026-12-23: restore test first switches to the candidate");
        eh::SyncManualProbe(healthPath, "claude", "claude-haiku-5-5", true, "", "ok",
                            eh::NowEpochMs(), settings);
        nlohmann::json restoredJob = waitForCommand("EH-RESTORE", "-Engine claude", true, 6000);
        Check(restoredJob.value("command", std::string()).find("-Model claude-haiku-5-5") != std::string::npos &&
              restoredJob.value("state", std::string()) == "pending",
              "2026-12-23: manual probe restores the pending job's engine/model");
        Check(restoredJob.value("notes", std::string()).find("[engineRestore]") != std::string::npos &&
              restoredJob.value("notes", std::string()).find("claude/claude-haiku-5-5") != std::string::npos,
              "2026-12-23: restore appends a note");
        Check(JsonGetBool(ehTqm.TaskQueuePause("eh", false, errAdd), "ok", false),
              "2026-12-23: unpause eh after manual restore: " + errAdd);
        Check(WaitForState(ehTqm, "EH-RESTORE", "succeeded", 8000),
              "2026-12-23: restored job runs on the original engine");

        // 2026-12-23: the same restore happens after an automatic probe recovers the engine.
        llm::Add(llmPath, "worker", "okdummy", "m4", "", 7, true, "", "dashboard", "");
        llm::Add(llmPath, "worker", "agy", "agy-auto", "", 8, true, "", "dashboard", "");
        eh::Settings autoProbeSettings = settings;
        autoProbeSettings.probeInitialSec = 2;
        eh::MarkDown(healthPath, "okdummy", "m4", "startup_hang", "no events",
                     eh::NowEpochMs(), 0, autoProbeSettings);
        Check(JsonGetBool(ehTqm.TaskQueuePause("eh", true, errAdd), "ok", false),
              "2026-12-23: pause eh for auto-probe restore: " + errAdd);
        const std::string addAutoRestore = ehTqm.TaskQueueAdd("eh",
            R"([{"id":"EH-RESTORE-AUTO","summary":"auto restore","command":"cmd /c echo OK -Engine okdummy -Model m4","timeout_sec":10,"max_attempts":1}])",
            1, "", errAdd);
        Check(JsonGetBool(addAutoRestore, "ok", false),
              "2026-12-23: auto-restore job added: " + errAdd + " " + addAutoRestore);
        nlohmann::json autoSwitched = waitForCommand("EH-RESTORE-AUTO", "-Model agy-auto", true, 6000);
        Check(autoSwitched.value("command", std::string()).find("-Engine agy") != std::string::npos,
              "2026-12-23: auto-restore job switches while paused");
        nlohmann::json autoRestored = waitForCommand("EH-RESTORE-AUTO", "-Engine okdummy", true, 12000);
        Check(autoRestored.value("command", std::string()).find("-Model m4") != std::string::npos &&
              autoRestored.value("state", std::string()) == "pending",
              "2026-12-23: automatic probe restores the pending job's engine/model");
        Check(!eh::IsEngineDown(healthPath, "okdummy", "m4"),
              "2026-12-23: automatic probe recovered okdummy/m4");
        Check(JsonGetBool(ehTqm.TaskQueuePause("eh", false, errAdd), "ok", false),
              "2026-12-23: unpause eh after auto restore: " + errAdd);
        Check(WaitForState(ehTqm, "EH-RESTORE-AUTO", "succeeded", 8000),
              "2026-12-23: auto-restored job runs on the original engine");

        // 2026-12-23: a job that already started on the switched engine is not rewritten when
        // the original engine recovers, and a finished switched job is not rewritten either.
        const std::wstring slowBatW = PathJoinWide(dataDir, L"slow_switch.cmd");
        WriteFileAtomicWide(slowBatW, "@echo off\r\nping -n 8 127.0.0.1 >nul\r\necho OK\r\n");
        eh::MarkDown(healthPath, "okdummy", "m4", "startup_hang", "no events",
                     eh::NowEpochMs(), 0, autoProbeSettings);
        nlohmann::json runningJob = nlohmann::json::array({{
            {"id", "EH-RUNNING"},
            {"summary", "running switch"},
            {"command", "cmd /c " + WideToUtf8(slowBatW) + " -Engine okdummy -Model m4"},
            {"timeout_sec", 30},
            {"max_attempts", 1},
        }});
        const std::string addRunning = ehTqm.TaskQueueAdd("eh", runningJob.dump(), 1, "", errAdd);
        Check(JsonGetBool(addRunning, "ok", false),
              "2026-12-23: running-switch job added: " + errAdd + " " + addRunning);
        Check(WaitForState(ehTqm, "EH-RUNNING", "running", 5000),
              "2026-12-23: running-switch job starts on the switched engine");
        {
            uint64_t start = GetNowTickMs();
            while (eh::IsEngineDown(healthPath, "okdummy", "m4") &&
                   static_cast<int>(GetNowTickMs() - start) < 6000) {
                Sleep(100);
            }
        }
        Check(!eh::IsEngineDown(healthPath, "okdummy", "m4"),
              "2026-12-23: original engine recovers while the switched job runs");
        const nlohmann::json runningNow =
            ParseJobJson(ehTqm.TaskQueueGet("EH-RUNNING", false, 0, errAdd));
        Check(runningNow.value("state", std::string()) == "running" &&
              runningNow.value("command", std::string()).find("-Model agy-auto") != std::string::npos,
              "2026-12-23: a running switched job is not restored");
        Check(WaitForState(ehTqm, "EH-RUNNING", "succeeded", 14000),
              "2026-12-23: running-switch job succeeds on the switched engine");
        const nlohmann::json finishedNow =
            ParseJobJson(ehTqm.TaskQueueGet("EH-RUNNING", false, 0, errAdd));
        Check(finishedNow.value("command", std::string()).find("-Model agy-auto") != std::string::npos,
              "2026-12-23: a finished switched job is not restored");

        // Plain commands with no engine/model are never held.
        const std::string addPlain = ehTqm.TaskQueueAdd("eh",
            R"([{"id":"EH-PLAIN","summary":"plain","command":"cmd /c echo OK","timeout_sec":10,"max_attempts":1}])",
            1, "", errAdd);
        Check(JsonGetBool(addPlain, "ok", false), "0916: plain job added: " + errAdd + " " + addPlain);
        Check(WaitForState(ehTqm, "EH-PLAIN", "succeeded", 8000),
              "0916: plain job without engine/model is unaffected");
        ehPm.SetProcessFinishedCallback(nullptr);
        ehTqm.ShutdownTaskQueueManager();
        ehTqm.SetProcessManager(nullptr);
        SetDataDirectoryOverride(dir);
    }

    // ------------------------------------------------------------------
    // 2026-12-23: failure classification, terminal unusable state, accurate hold reasons
    // ------------------------------------------------------------------
    {
        namespace eh = engine_health;
        const std::wstring dataDir = PathJoinWide(dir, L"20261223-smoke");  // per run: parallel runs must not share it
        EnsureDirectoryWide(dataDir);
        SetDataDirectoryOverride(dataDir);
        WriteFileAtomicWide(PathJoinWide(dataDir, L"config.json"),
            R"({"engine_health":{"probe_initial_sec":1,"probe_max_sec":2,"probe_timeout_sec":3,"probe_max_failures":2}})");
        WriteFileAtomicWide(PathJoinWide(dataDir, L"engines.json"),
            R"({"engines":{"okdummy":{"command":"cmd /c echo OK","stream":"dummy","models":["m1","m2"]},)"
            R"("hangdummy":{"command":"cmd /c ping -n 5 127.0.0.1 >nul","stream":"dummy","models":["m1"]}},)"
            R"("default":"okdummy"})");
        const std::wstring healthPath = eh::DefaultPath();
        const std::wstring eventsPath = eh::EventsPath();
        RemoveFileWide(healthPath);
        RemoveFileWide(eventsPath);
        RemoveFileWide(PathJoinWide(PathJoinWide(dataDir, L"taskqueues"), L"eh23.json"));
        const eh::Settings settings = eh::LoadSettings();
        Check(settings.maxProbeFailures == 2, "1223: probe_max_failures config is read");
        const int64_t t0 = eh::NowEpochMs();

        // (1) idle_stall is job-local: not down-worthy, no engineDown event.
        Check(!eh::IsDownWorthyFailure("idle_stall"), "1223: idle_stall is not down-worthy");
        Check(eh::IsDownWorthyFailure("startup_hang") && eh::IsDownWorthyFailure("probe_failed") &&
              eh::IsDownWorthyFailure("rate_limited") && eh::IsDownWorthyFailure("quota"),
              "1223: startup_hang, probe_failed and rate-limit/quota stay down-worthy");
        {
            TaskQueueFailureInput in;
            in.engine = "okdummy";
            in.model = "m1";
            in.endKind = "idle_timed_out";
            in.idleOutputSec = 60;
            in.idleCpuSec = 30;
            in.events.push_back(nlohmann::json::parse(
                R"({"schema":"hancho.event/1","seq":1,"ts":"2026-12-23T10:00:00Z","kind":"tool.call",)"
                R"("data":{"activity":"build","target":"app"}})"));
            in.lastActivity = "build";
            in.lastActivitySinceSec = 5;
            const TaskQueueFailureDiagnostic d = ClassifyTaskQueueFailure(in);
            Check(d.failureClass == "idle_stall", "1223: classifier reports idle_stall");
            Check(!eh::MarkDown(healthPath, in.engine, in.model, d.failureClass, "no output",
                                t0, 0, settings),
                  "1223: idle_stall does not mark the engine down");
            eh::Store idleStore;
            std::string errIdle;
            Check(eh::Load(healthPath, idleStore, errIdle) &&
                  !eh::IsDown(idleStore, in.engine, in.model),
                  "1223: engine stays available after idle_stall");
            Check(ReadFileUtf8Wide(eventsPath).find("\"engineDown\"") == std::string::npos,
                  "1223: idle_stall does not write engineDown");
        }

        // (3) HoldReason() formats sinceMs as stable local time, not the current clock.
        {
            const int64_t knownSinceMs = ParseTimestampStrToEpoch("2026-12-23 10:11:12") * 1000;
            eh::Entry e;
            e.engine = "okdummy";
            e.model = "m2";
            e.status = "down";
            e.sinceMs = knownSinceMs;
            e.reason = "startup_hang";
            const std::string reason1 = e.HoldReason();
            Sleep(1100);
            const std::string reason2 = e.HoldReason();
            Check(reason1.find("2026-12-23 10:11:12") != std::string::npos &&
                  reason1.find("engine down: okdummy/m2") != std::string::npos,
                  "1223: HoldReason formats since from sinceMs: " + reason1);
            Check(reason1 == reason2, "1223: HoldReason since stays stable across reads");
        }

        // (2) Probe limit reaches terminal unusable; probing stops; reset recovers.
        Check(eh::MarkDown(healthPath, "hangdummy", "m1", "startup_hang", "no events",
                           t0, 0, settings), "1223: startup_hang marks engine down");
        Check(eh::RecordFailedProbe(healthPath, "hangdummy", "m1", "probe_failed", "still silent",
                                    t0 + 1100, settings), "1223: first failed probe recorded");
        eh::Store store;
        std::string errH;
        Check(eh::Load(healthPath, store, errH) && eh::IsDown(store, "hangdummy", "m1") &&
              eh::Find(store, "hangdummy", "m1")->status == "down" &&
              !eh::ProbeDue(*eh::Find(store, "hangdummy", "m1"), t0 + 2600),
              "1223: first failed probe keeps status down");
        Check(eh::RecordFailedProbe(healthPath, "hangdummy", "m1", "probe_failed", "model missing",
                                    t0 + 3100, settings), "1223: second failed probe reaches the limit");
        Check(eh::Load(healthPath, store, errH), "1223: state reloads after probe limit");
        const eh::Entry* unusable = eh::Find(store, "hangdummy", "m1");
        Check(unusable && unusable->status == "unusable" && unusable->probeCount == 2 &&
              unusable->nextProbeAtMs == 0 && unusable->retryAtMs == 0,
              "1223: probe limit sets unusable and clears nextProbeAt");
        Check(eh::IsDown(store, "hangdummy", "m1") && eh::IsEngineDown(healthPath, "hangdummy", "m1"),
              "1223: unusable is unavailable everywhere");
        Check(!eh::ProbeDue(*unusable, t0 + 86400000), "1223: unusable is never probe-due");
        Check(ReadFileUtf8Wide(eventsPath).find("\"engineUnusable\"") != std::string::npos,
              "1223: engineUnusable event is written");
        Check(!eh::MarkDown(healthPath, "hangdummy", "m1", "startup_hang", "later failure",
                            t0 + 4000, 0, settings),
              "1223: later MarkDown does not silently revive unusable");
        Check(eh::Load(healthPath, store, errH) &&
              eh::Find(store, "hangdummy", "m1")->status == "unusable",
              "1223: unusable survives a fresh load and MarkDown");
        Check(eh::ProbeEngineIfDue(healthPath, "hangdummy", "m1", t0 + 86400000, settings),
              "1223: ProbeEngineIfDue does not auto-probe unusable");
        const eh::ProbeRunResult noProbes =
            eh::RunDueHealthProbes(healthPath, t0 + 86400000, settings);
        Check(noProbes.probed == 0, "1223: RunDueHealthProbes skips unusable entries");
        Check(eh::Load(healthPath, store, errH) &&
              eh::Find(store, "hangdummy", "m1")->status == "unusable",
              "1223: unusable still terminal after auto-probe passes");

        // (3) HoldReason() on unusable explains probing stopped, last failure and initial reason.
        const std::string unusableReason = eh::Find(store, "hangdummy", "m1")->HoldReason();
        Check(unusableReason.find("engine unusable: hangdummy/m1") != std::string::npos &&
              unusableReason.find("probing stopped") != std::string::npos &&
              unusableReason.find("probe limit") != std::string::npos &&
              unusableReason.find("2 failed probes") != std::string::npos &&
              unusableReason.find("last probe failure: probe_failed") != std::string::npos &&
              unusableReason.find("initial reason: startup_hang") != std::string::npos,
              "1223: unusable HoldReason is accurate: " + unusableReason);

        // Held job stays held; manual reset recovers it.
        TaskQueueManager uTqm;
        ProcessManager uPm;
        uTqm.SetProcessManager(&uPm);
        uPm.SetProcessFinishedCallback([&uTqm](int pid, int ec, const std::string& kind) {
            uTqm.OnProcessFinished(pid, ec, kind);
        });
        std::string errAdd;
        const std::string addUnusable = uTqm.TaskQueueAdd("eh23",
            R"([{"id":"EH23-UNUSABLE","summary":"unusable","command":"cmd /c echo OK -Engine hangdummy -Model m1",)"
            R"("timeout_sec":10,"max_attempts":1,"engine_switch":false}])",
            1, "", errAdd);
        Check(JsonGetBool(addUnusable, "ok", false),
              "1223: unusable job added: " + errAdd + " " + addUnusable);
        Sleep(700);
        Check(GetState(uTqm, "EH23-UNUSABLE") == "pending",
              "1223: job on unusable engine stays held");
        const std::string unusableJson = uTqm.TaskQueueGet("EH23-UNUSABLE", false, 0, errAdd);
        Check(unusableJson.find("engine unusable: hangdummy/m1") != std::string::npos &&
              unusableJson.find("probing stopped") != std::string::npos,
              "1223: job hold_reason reports unusable and stopped probing");
        Check(eh::Reset(healthPath, "hangdummy", "m1", eh::NowEpochMs()),
              "1223: manual reset recovers unusable engine");
        Check(eh::Load(healthPath, store, errH) && !eh::IsDown(store, "hangdummy", "m1"),
              "1223: status is healthy after manual reset");
        Check(WaitForState(uTqm, "EH23-UNUSABLE", "succeeded", 8000),
              "1223: held job starts after manual reset");
        uPm.SetProcessFinishedCallback(nullptr);
        uTqm.ShutdownTaskQueueManager();
        uTqm.SetProcessManager(nullptr);
        SetDataDirectoryOverride(dir);
    }

    // Task lineage data layer (100-1): `supersedes` links a redo to the failed job it replaces.
    {
        const std::string lineageState =
            "{\"name\":\"lineageq\",\"concurrency\":1,\"paused\":false,\"version\":1,"
            "\"notify_file\":\"\",\"max_timeout_sec\":7200,\"default_max_attempts\":1,\"jobs\":["
            "{\"id\":\"LA\",\"taskqueue\":\"lineageq\",\"summary\":\"a\",\"command\":\"cmd /c exit 1\","
            "\"timeout_sec\":30,\"max_attempts\":1,\"state\":\"failed\"},"
            "{\"id\":\"LS\",\"taskqueue\":\"lineageq\",\"summary\":\"s\",\"command\":\"cmd /c exit 0\","
            "\"timeout_sec\":30,\"max_attempts\":1,\"state\":\"succeeded\"},"
            "{\"id\":\"LP\",\"taskqueue\":\"lineageq\",\"summary\":\"p\",\"command\":\"cmd /c exit 0\","
            "\"timeout_sec\":30,\"max_attempts\":1,\"state\":\"pending\",\"paused\":true},"
            "{\"id\":\"LBT\",\"taskqueue\":\"lineageq\",\"summary\":\"bt\",\"command\":\"cmd /c exit 1\","
            "\"timeout_sec\":30,\"max_attempts\":1,\"state\":\"failed\",\"bt\":{\"id\":\"btx\",\"node\":\"n\",\"run\":1}}"
            "]}";
        WriteFileAtomicWide(TaskQueueManager::GetTaskQueueFileWide("lineageq"), lineageState);
        std::string errL;
        TaskQueueManager lq;
        ProcessManager lqPm;
        lq.SetProcessManager(&lqPm);
        lqPm.SetProcessFinishedCallback([&lq](int pid, int ec, const std::string& kind) {
            lq.OnProcessFinished(pid, ec, kind);
        });
        auto addRaw = [&](TaskQueueManager& target, const std::string& jobs) {
            std::string e;
            return target.TaskQueueAdd("lineageq", jobs, 1, "", e);
        };

        // Without `supersedes` the three lineage keys stay out of the output.
        const std::string addPlain = addRaw(lq,
            R"J([{"id":"LN","summary":"n","command":"cmd /c exit 1","timeout_sec":30,"max_attempts":1}])J");
        Check(JsonGetBool(addPlain, "ok", false) && addPlain.find("\"lineage\"") == std::string::npos,
              "100-1: plain add has no lineage in its response");
        const nlohmann::json plainJob = ParseJobJson(lq.TaskQueueGet("LN", false, 0, errL));
        Check(plainJob.is_object() && !plainJob.contains("supersedes") && !plainJob.contains("task_id") &&
                  !plainJob.contains("superseded_by"),
              "100-1: plain job JSON has no lineage keys");

        // A camelCase `supersedes` redoes the failed job LA. task_id / superseded_by are ignored.
        const std::string addRedo = addRaw(lq,
            R"J([{"id":"LB","summary":"redo a","command":"cmd /c exit 1","timeout_sec":30,"max_attempts":1,)J"
            R"J("supersedes":"LA","task_id":"ZZ","superseded_by":"ZZ"}])J");
        Check(JsonGetBool(addRedo, "ok", false), "100-1: redo add accepted: " + addRedo);
        const nlohmann::json redoResp = nlohmann::json::parse(addRedo, nullptr, false);
        Check(redoResp.is_object() && redoResp.contains("lineage") && redoResp["lineage"].size() == 1 &&
                  redoResp["lineage"][0].value("id", "") == "LB" &&
                  redoResp["lineage"][0].value("supersedes", "") == "LA" &&
                  redoResp["lineage"][0].value("task_id", "") == "LA",
              "100-1: add response reports the lineage link");
        Check(WaitForState(lq, "LB", "failed", 8000), "100-1: redo job LB finishes");
        const nlohmann::json laJob = ParseJobJson(lq.TaskQueueGet("LA", false, 0, errL));
        const nlohmann::json lbJob = ParseJobJson(lq.TaskQueueGet("LB", false, 0, errL));
        Check(lbJob.value("supersedes", "") == "LA" && lbJob.value("task_id", "") == "LA" &&
                  !lbJob.contains("superseded_by"),
              "100-1: LB records supersedes LA and task_id LA, ignoring caller task_id/superseded_by");
        Check(laJob.value("superseded_by", "") == "LB" && !laJob.contains("supersedes"),
              "100-1: LA records superseded_by LB");

        // The lineage survives a save and reload.
        lqPm.SetProcessFinishedCallback(nullptr);
        lq.ShutdownTaskQueueManager();
        lq.SetProcessManager(nullptr);
        TaskQueueManager reloadedL;
        ProcessManager reloadedPm;
        reloadedL.SetProcessManager(&reloadedPm);
        reloadedPm.SetProcessFinishedCallback([&reloadedL](int pid, int ec, const std::string& kind) {
            reloadedL.OnProcessFinished(pid, ec, kind);
        });
        const nlohmann::json laReloaded = ParseJobJson(reloadedL.TaskQueueGet("LA", false, 0, errL));
        const nlohmann::json lbReloaded = ParseJobJson(reloadedL.TaskQueueGet("LB", false, 0, errL));
        Check(laReloaded.value("superseded_by", "") == "LB" &&
                  lbReloaded.value("supersedes", "") == "LA" && lbReloaded.value("task_id", "") == "LA",
              "100-1: lineage survives save and reload");

        // Superseding the older LA takes over the newest job LB: the chain stays one line.
        const std::string addChain = addRaw(reloadedL,
            R"J([{"id":"LC","summary":"redo again","command":"cmd /c exit 1","timeout_sec":30,"max_attempts":1,"supersedes":"LA"}])J");
        Check(JsonGetBool(addChain, "ok", false), "100-1: chained redo accepted: " + addChain);
        const nlohmann::json chainResp = nlohmann::json::parse(addChain, nullptr, false);
        Check(chainResp.is_object() && chainResp.contains("lineage") &&
                  chainResp["lineage"][0].value("supersedes", "") == "LB" &&
                  chainResp["lineage"][0].value("task_id", "") == "LA",
              "100-1: stale target is rewritten to the newest job of the lineage");
        Check(WaitForState(reloadedL, "LC", "failed", 8000), "100-1: chained job LC finishes");
        const nlohmann::json lbChained = ParseJobJson(reloadedL.TaskQueueGet("LB", false, 0, errL));
        const nlohmann::json lcChained = ParseJobJson(reloadedL.TaskQueueGet("LC", false, 0, errL));
        Check(lbChained.value("superseded_by", "") == "LC" && lcChained.value("supersedes", "") == "LB" &&
                  lcChained.value("task_id", "") == "LA",
              "100-1: LB.superseded_by == LC, LC.supersedes == LB, task_id stays LA");

        // Invalid links are rejected, and nothing is added.
        const char* errorCases[][2] = {
            {R"J([{"id":"LE1","summary":"e","command":"cmd /c exit 1","timeout_sec":30,"max_attempts":1,"supersedes":"LS"}])J",
             "can only supersede"},
            {R"J([{"id":"LE1","summary":"e","command":"cmd /c exit 1","timeout_sec":30,"max_attempts":1,"supersedes":"LP"}])J",
             "can only supersede"},
            {R"J([{"id":"LE1","summary":"e","command":"cmd /c exit 1","timeout_sec":30,"max_attempts":1,"supersedes":"NOPE"}])J",
             "unknown supersedes job"},
            {R"J([{"id":"LE1","summary":"e","command":"cmd /c exit 1","timeout_sec":30,"max_attempts":1,"supersedes":"LBT"}])J",
             "use bt_retry"},
            {R"J([{"id":"LE1","summary":"e","command":"cmd /c exit 1","timeout_sec":30,"max_attempts":1},)J"
             R"J({"id":"LE2","summary":"e","command":"cmd /c exit 1","timeout_sec":30,"max_attempts":1,"supersedes":"LE1"}])J",
             "must name an existing job"},
            {R"J([{"id":"LE1","summary":"e","command":"cmd /c exit 1","timeout_sec":30,"max_attempts":1,"supersedes":"LC"},)J"
             R"J({"id":"LE2","summary":"e","command":"cmd /c exit 1","timeout_sec":30,"max_attempts":1,"supersedes":"LC"}])J",
             "already superseded"},
        };
        for (const auto& errCase : errorCases) {
            const std::string resp = addRaw(reloadedL, errCase[0]);
            Check(!JsonGetBool(resp, "ok", true) && resp.find(errCase[1]) != std::string::npos,
                  std::string("100-1: rejected with '") + errCase[1] + "': " + resp);
        }
        Check(GetState(reloadedL, "LE1").empty() && GetState(reloadedL, "LE2").empty(),
              "100-1: rejected links add no jobs");
        Check(ParseJobJson(reloadedL.TaskQueueGet("LA", false, 0, errL)).value("superseded_by", "") == "LB",
              "100-1: rejected links do not change the lineage");

        // The redo reason (100-1 5b): kept on the job, reported in the response, survives a reload.
        const std::string addReason = addRaw(reloadedL,
            R"J([{"id":"LD","summary":"redo with reason","command":"cmd /c exit 1","timeout_sec":30,"max_attempts":1,"supersedes":"LC","supersede_reason":"the path was wrong"}])J");
        Check(JsonGetBool(addReason, "ok", false), "100-1: redo with reason accepted: " + addReason);
        const nlohmann::json reasonResp = nlohmann::json::parse(addReason, nullptr, false);
        Check(reasonResp.is_object() && reasonResp.contains("lineage") &&
                  reasonResp["lineage"][0].value("reason", "") == "the path was wrong" &&
                  reasonResp.contains("warnings") && reasonResp["warnings"].empty(),
              "100-1: lineage response carries the reason and no warning");
        Check(WaitForState(reloadedL, "LD", "failed", 8000), "100-1: reason job LD finishes");
        reloadedPm.SetProcessFinishedCallback(nullptr);
        reloadedL.ShutdownTaskQueueManager();
        reloadedL.SetProcessManager(nullptr);
        TaskQueueManager finalL;
        ProcessManager finalPm;
        finalL.SetProcessManager(&finalPm);
        finalPm.SetProcessFinishedCallback([&finalL](int pid, int ec, const std::string& kind) {
            finalL.OnProcessFinished(pid, ec, kind);
        });
        Check(ParseJobJson(finalL.TaskQueueGet("LD", false, 0, errL)).value("supersede_reason", "") ==
                  "the path was wrong",
              "100-1: supersede_reason survives save and reload");

        // Redoing LD without a reason still succeeds, with a warning.
        const std::string addNoReason = addRaw(finalL,
            R"J([{"id":"LE3","summary":"redo no reason","command":"cmd /c exit 1","timeout_sec":30,"max_attempts":1,"supersedes":"LD"}])J");
        Check(JsonGetBool(addNoReason, "ok", false), "100-1: redo without reason still accepted: " + addNoReason);
        const nlohmann::json noReasonResp = nlohmann::json::parse(addNoReason, nullptr, false);
        bool sawNoReasonWarning = false;
        if (noReasonResp.is_object() && noReasonResp.contains("warnings")) {
            for (const auto& w : noReasonResp["warnings"]) {
                if (w.value("job", "") == "LE3" && w.value("warning", "") == "supersede_without_reason")
                    sawNoReasonWarning = true;
            }
        }
        Check(sawNoReasonWarning, "100-1: missing reason gives a supersede_without_reason warning");

        // A reason without `supersedes` is dropped silently, even when it is longer than the limit.
        const std::string addDropped = addRaw(finalL,
            R"J([{"id":"LF","summary":"f","command":"cmd /c exit 1","timeout_sec":30,"max_attempts":1,"supersede_reason":")J" +
            std::string(2001, 'x') + R"J("}])J");
        Check(JsonGetBool(addDropped, "ok", false) && addDropped.find("\"lineage\"") == std::string::npos,
              "100-1: reason without supersedes is dropped, not an error");
        Check(!ParseJobJson(finalL.TaskQueueGet("LF", false, 0, errL)).contains("supersede_reason"),
              "100-1: dropped reason is not stored");

        // A reason over 2000 bytes on a redo is rejected, and nothing is added.
        const std::string addLong = addRaw(finalL,
            R"J([{"id":"LG","summary":"g","command":"cmd /c exit 1","timeout_sec":30,"max_attempts":1,"supersedes":"LD","supersede_reason":")J" +
            std::string(2001, 'x') + R"J("}])J");
        Check(!JsonGetBool(addLong, "ok", true) && addLong.find("supersede_reason exceeds 2000 bytes") != std::string::npos,
              "100-1: reason over 2000 bytes is rejected");
        Check(GetState(finalL, "LG").empty(), "100-1: rejected long reason adds no job");
        finalPm.SetProcessFinishedCallback(nullptr);
        finalL.ShutdownTaskQueueManager();
        finalL.SetProcessManager(nullptr);
    }

    // Task records (card 100-2a): a task is a Hancho record with its own id, state and log.
    {
        const std::string ts = std::to_string(GetNowEpochSec());
        const std::string tq = "taskq" + ts;
        std::string e;
        TaskQueueManager tm;
        ProcessManager tPm;
        tm.SetProcessManager(&tPm);
        tPm.SetProcessFinishedCallback([&tm](int pid, int ec, const std::string& kind) {
            tm.OnProcessFinished(pid, ec, kind);
        });
        auto parse = [](const std::string& s) { return nlohmann::json::parse(s, nullptr, false); };
        auto jobJson = [](const std::string& id, const std::string& command, const std::string& extra) {
            return "[{\"id\":\"" + id + "\",\"summary\":\"s\",\"command\":\"" + command +
                   "\",\"timeout_sec\":30,\"max_attempts\":1" + extra + "}]";
        };
        auto addTask = [&](const std::string& jobs, const std::string& task) {
            std::string err;
            return tm.TaskQueueAdd(tq, jobs, 1, "", err, "", task);
        };

        // Create: automatic and explicit ids, and the id and size checks.
        const nlohmann::json autoT = parse(tm.TaskCreate("first", "intent", "", "", e, kFallbackParams));
        Check(autoT.value("ok", false) && autoT.value("id", std::string()).rfind("task_", 0) == 0,
              "100-2a: task create picks an automatic task_ id");
        const std::string tA = "task_a" + ts;
        const std::string tB = "task_b" + ts;
        const std::string tC = "task_c" + ts;
        Check(parse(tm.TaskCreate("A", "", tA, "", e, kFallbackParams)).value("ok", false), "100-2a: task create with --id");
        Check(!parse(tm.TaskCreate("A again", "", tA, "", e, kFallbackParams)).value("ok", true), "100-2a: duplicate task id is rejected");
        Check(parse(tm.TaskCreate("B", "", tB, "", e, kFallbackParams)).value("ok", false), "100-2a: second task created");
        Check(parse(tm.TaskCreate("C", "", tC, "", e, kFallbackParams)).value("ok", false), "100-2a: third task created");
        Check(!parse(tm.TaskCreate("bad", "", "nope", "", e, kFallbackParams)).value("ok", true), "100-2a: task id must start with task_");
        Check(!parse(tm.TaskCreate("bad", "", "task_a b", "", e, kFallbackParams)).value("ok", true), "100-2a: task id rejects spaces");
        Check(!parse(tm.TaskCreate("bad", "", "task_" + std::string(60, 'x'), "", e, kFallbackParams)).value("ok", true),
              "100-2a: task id over 64 characters is rejected");
        Check(!parse(tm.TaskCreate(std::string(201, 'x'), "", "", "", e, kFallbackParams)).value("ok", true),
              "100-2a: title over 200 bytes is rejected");
        Check(!parse(tm.TaskCreate("big", std::string(16 * 1024 + 1, 'x'), "", "", e, kFallbackParams)).value("ok", true),
              "100-2a: intent over 16 KB is rejected");
        Check(tm.TaskState(tA).value("state", std::string()) == "open", "100-2a: a task with no jobs is open");

        // 20261208: a task whose only active job is paused is paused, not running.
        {
            const std::string pj = "TKP_" + ts;
            const std::string pTask = "task_p" + ts;
            Check(parse(tm.TaskCreate("P", "", pTask, "", e, kFallbackParams)).value("ok", false), "20261208: paused-state task created");
            Check(parse(addTask(jobJson(pj, "ping -n 30 127.0.0.1", ""), pTask)).value("ok", false),
                  "20261208: long job added to task P");
            Check(WaitForState(tm, pj, "running", 8000), "20261208: job in task P is running");
            Check(tm.TaskState(pTask).value("state", std::string()) == "running", "20261208: task with a running job is running");
            Check(parse(tm.TaskQueuePauseJob(pj, true, e)).value("ok", false), "20261208: pause the only job: " + e);
            const nlohmann::json ps = tm.TaskState(pTask);
            Check(ps.value("state", std::string()) == "paused" && ps.value("paused", false),
                  "20261208: all active work paused -> task paused: " + ps.dump());
            Check(parse(tm.TaskQueuePauseJob(pj, false, e)).value("ok", false), "20261208: resume the job: " + e);
            Check(tm.TaskState(pTask).value("state", std::string()) == "running", "20261208: resumed task is running again");
            std::string ce;
            tm.TaskQueueCancel(pj, ce);
        }

        // 20261208: mixed running + paused jobs in a single direction keep task state running (with paused:true).
        {
            const std::string pj1 = "TKPM1_" + ts;
            const std::string pj2 = "TKPM2_" + ts;
            const std::string pTask2 = "task_pm" + ts;
            Check(parse(tm.TaskCreate("PM", "", pTask2, "", e, kFallbackParams)).value("ok", false),
                  "20261208: mixed-pause task created");
            const std::string twoJobs =
                "[{\"id\":\"" + pj1 + "\",\"summary\":\"s1\",\"command\":\"ping -n 30 127.0.0.1\",\"timeout_sec\":30,\"max_attempts\":1},"
                "{\"id\":\"" + pj2 + "\",\"summary\":\"s2\",\"command\":\"ping -n 30 127.0.0.1\",\"timeout_sec\":30,\"max_attempts\":1}]";
            Check(parse(tm.TaskQueueAdd(tq + "_mix", twoJobs, 2, "", e, "", pTask2)).value("ok", false),
                  "20261208: two concurrent jobs added to task PM");
            Check(WaitForState(tm, pj1, "running", 8000) && WaitForState(tm, pj2, "running", 8000),
                  "20261208: both jobs in task PM are running");
            Check(parse(tm.TaskQueuePauseJob(pj1, true, e)).value("ok", false),
                  "20261208: pause first job while second keeps running");
            const nlohmann::json mixedState = tm.TaskState(pTask2);
            Check(mixedState.value("state", std::string()) == "running" && mixedState.value("paused", false),
                  "20261208: mixed running+paused direction keeps task running with paused:true: " + mixedState.dump());
            std::string ce;
            tm.TaskQueueCancel(pj1, ce);
            tm.TaskQueueCancel(pj2, ce);
        }

        // add --task: a failing job, then a redo that succeeds. The lineage decides the task state.
        const std::string j1 = "TK1_" + ts;
        const std::string j2 = "TK2_" + ts;
        Check(parse(addTask(jobJson(j1, "cmd /c exit 1", ""), tA)).value("ok", false), "100-2a: add --task to an open task");
        Check(WaitForState(tm, j1, "failed", 8000), "100-2a: first job of task A fails");
        Check(tm.TaskState(tA).value("state", std::string()) == "failed", "100-2a: a task whose latest job failed is failed");
        Check(parse(addTask(jobJson(j2, "cmd /c exit 0", ",\"supersedes\":\"" + j1 + "\",\"supersede_reason\":\"retry\""), tA))
                  .value("ok", false),
              "100-2a: redo joins task A");
        Check(WaitForState(tm, j2, "succeeded", 8000), "100-2a: redo in task A succeeds");
        Check(tm.TaskState(tA).value("state", std::string()) == "succeeded",
              "100-2a: the newest job of the lineage decides: succeeded");

        // A redo may not cross tasks: j4 belongs to C, and a redo of it under A is rejected.
        const std::string j4 = "TK4_" + ts;
        Check(parse(addTask(jobJson(j4, "cmd /c exit 1", ""), tC)).value("ok", false), "100-2a: job for task C added");
        Check(WaitForState(tm, j4, "failed", 8000), "100-2a: job of task C fails");
        const nlohmann::json cross = parse(addTask(jobJson("TK3_" + ts, "cmd /c exit 0",
                                                           ",\"supersedes\":\"" + j4 + "\""), tA));
        Check(!cross.value("ok", true) && cross.value("error", std::string()).find("belongs to task") != std::string::npos,
              "100-2a: supersedes a job of another task is rejected");

        // Closed, hidden, reserved and missing tasks take no job.
        Check(parse(tm.TaskClose(tB, "failed", "gave up", e)).value("ok", false), "100-2a: task B closed");
        Check(tm.TaskState(tB).value("state", std::string()) == "closed" &&
                  tm.TaskState(tB).value("result", std::string()) == "failed",
              "100-2a: a closed task reports its result");
        Check(!parse(addTask(jobJson("TK5_" + ts, "cmd /c exit 0", ""), tB)).value("ok", true),
              "100-2a: a closed task takes no new job");
        Check(!parse(tm.TaskClose(tB, "failed", "again", e)).value("ok", true), "100-2a: a closed task cannot close again");
        Check(parse(tm.TaskReopen(tB, "more work", e)).value("ok", false) && tm.TaskState(tB).value("state", std::string()) == "open",
              "100-2a: reopen returns the task to its computed state");
        Check(!parse(addTask(jobJson("TK6_" + ts, "cmd /c exit 0", ",\"hidden\":true"), tA)).value("ok", true),
              "100-2a: a hidden job cannot join a task");
        Check(!parse(addTask(jobJson("task_x" + ts, "cmd /c exit 0", ""), "")).value("ok", true),
              "100-2a: a job id starting with task_ is reserved");
        Check(!parse(addTask(jobJson("TK7_" + ts, "cmd /c exit 0", ""), "task_missing" + ts)).value("ok", true),
              "100-2a: a missing task takes no job");

        // Close A: the result is recorded, and a reopen goes back to the computed state.
        Check(parse(tm.TaskClose(tA, "succeeded", "all done", e)).value("ok", false), "100-2a: task A closed");
        Check(tm.TaskState(tA).value("state", std::string()) == "closed" &&
                  tm.TaskState(tA).value("result", std::string()) == "succeeded",
              "100-2a: closed task A reports succeeded");
        Check(parse(tm.TaskReopen(tA, "found more", e)).value("ok", false) &&
                  tm.TaskState(tA).value("state", std::string()) == "succeeded",
              "100-2a: reopened task A is succeeded again");

        // Removing the newest job keeps the state: the removed job stays on the task record.
        Check(parse(tm.TaskQueueRemove(j2, false, e)).value("ok", false), "100-2a: newest job removed");
        Check(tm.TaskState(tA).value("state", std::string()) == "succeeded",
              "100-2a: state survives removal of the newest job");
        const nlohmann::json shownA = parse(tm.TaskShow(tA, 0, e));
        Check(shownA.value("ok", false) && shownA["task"].value("removedJobs", nlohmann::json::array()).size() == 1,
              "100-2a: removed job is recorded on the task");

        // The log: the kinds written automatically, and the note from the supervisor.
        Check(parse(tm.TaskNote(tA, "checked the redo", "sess-1", e)).value("ok", false), "100-2a: task note accepted");
        const nlohmann::json logA = parse(tm.TaskShow(tA, 0, e));
        std::vector<std::string> kinds;
        for (const auto& entry : logA["log"]) kinds.push_back(entry.value("kind", std::string()));
        auto hasKind = [&kinds](const std::string& k) {
            return std::find(kinds.begin(), kinds.end(), k) != kinds.end();
        };
        Check(hasKind("created") && hasKind("job_added") && hasKind("superseded") && hasKind("note") &&
                  hasKind("closed") && hasKind("reopened"),
              "100-2a: log holds created, job_added, superseded, note, closed and reopened");

        // Task history: each attempt's end is logged with its result, and a job that gives up
        // is logged as job_failed (j1 failed with exit 1, then j2 succeeded).
        bool j1Failed = false, j1GaveUp = false, j2Ok = false;
        for (const auto& entry : logA["log"]) {
            const std::string kind = entry.value("kind", std::string());
            const std::string job = entry.value("job", std::string());
            if (kind == "attempt_finished" && job == j1 && entry.value("attempt", 0) == 1 &&
                entry.value("result", std::string()) == "failed" && entry.value("exitCode", -1) == 1 &&
                entry.value("text", std::string()).find("exit 1") != std::string::npos) {
                j1Failed = true;
            }
            if (kind == "job_failed" && job == j1) j1GaveUp = true;
            if (kind == "attempt_finished" && job == j2 && entry.value("result", std::string()) == "succeeded") {
                j2Ok = true;
            }
        }
        Check(j1Failed, "history: attempt_finished records the failed attempt with its exit code");
        Check(j1GaveUp, "history: job_failed records the job that gave up");
        Check(j2Ok, "history: attempt_finished records the succeeded attempt");

        // Save and reload: the state and the log come back.
        tPm.SetProcessFinishedCallback(nullptr);
        tm.ShutdownTaskQueueManager();
        tm.SetProcessManager(nullptr);
        TaskQueueManager reloaded;
        ProcessManager reloadPm;
        reloaded.SetProcessManager(&reloadPm);
        reloadPm.SetProcessFinishedCallback([&reloaded](int pid, int ec, const std::string& kind) {
            reloaded.OnProcessFinished(pid, ec, kind);
        });
        Check(reloaded.TaskState(tA).value("state", std::string()) == "succeeded" &&
                  parse(reloaded.TaskShow(tA, 0, e))["log"].size() == logA["log"].size(),
              "100-2a: task state and log survive save and reload");

        // Purge: only closed tasks older than the limit go.
        Check(parse(reloaded.TaskClose(tB, "failed", "old", e)).value("ok", false), "100-2a: task B closed for purge");
        Sleep(2100);
        Check(parse(reloaded.TaskPurgeOlderThan(1, e)).value("purged", 0) >= 1 &&
                  !parse(reloaded.TaskShow(tB, 0, e)).value("ok", true),
              "100-2a: purge removes an old closed task");
        Check(parse(reloaded.TaskShow(tA, 0, e)).value("ok", false), "100-2a: purge keeps an open task");
        reloadPm.SetProcessFinishedCallback(nullptr);
        reloaded.ShutdownTaskQueueManager();
        reloaded.SetProcessManager(nullptr);
    }

    {
        // 100-2b: a BT job of a task carries task_id; events carry it; the task log takes BT entries;
        // external taskqueue_add ignores a task_id in the job JSON; a hidden job cannot join a task.
        const std::string ts2 = std::to_string(GetCurrentProcessId());
        TaskQueueManager bm;
        ProcessManager bPm;
        bm.SetProcessManager(&bPm);
        bPm.SetProcessFinishedCallback([&bm](int pid, int ec, const std::string& kind) {
            bm.OnProcessFinished(pid, ec, kind);
        });
        std::string bErr;
        const std::string taskB = "task_bt" + ts2;
        Check(JsonGetBool(bm.TaskCreate("bt task", "", taskB, "", bErr, kFallbackParams), "ok", false),
              "100-2b: task for a BT created: " + bErr);

        TaskQueueBtRef btRef;
        btRef.id = "bt-task-" + ts2;
        btRef.node = "n1";
        btRef.run = 1;
        const std::string btJobId = "BTT1-" + ts2;
        const std::string btQueue = "btq-task-" + ts2;
        const std::string btJob = "{\"id\":\"" + btJobId + "\",\"command\":\"cmd /c exit 0\",\"summary\":\"bt task job\","
                                  "\"timeoutSec\":30,\"task_id\":\"" + taskB + "\"}";
        Check(JsonGetBool(bm.AddBtJob(btQueue, btJob, btRef, bErr), "ok", false),
              "100-2b: BT job with task_id added: " + bErr);
        Check(bm.TaskQueueGet(btJobId, false, 0, bErr).find("\"task_id\":\"" + taskB + "\"") != std::string::npos,
              "100-2b: the BT job belongs to the task");
        Check(WaitForState(bm, btJobId, "succeeded", 8000), "100-2b: BT job of the task succeeds");
        const std::string btEvents = ReadFileUtf8Wide(TaskQueueManager::GetTaskEventsFileWide(btQueue));
        Check(btEvents.find("\"task_id\":\"" + taskB + "\"") != std::string::npos,
              "100-2b: job events carry task_id");

        // The BT entries of the task log: written by TaskLog for a task with a record only.
        bm.TaskLog(taskB, "bt_started", "", btRef.id, "running", "");
        bm.TaskLog(taskB, "bt_finished", "", btRef.id, "succeeded", "");
        bm.TaskLog("task_nosuch" + ts2, "bt_started", "", btRef.id, "running", "");
        const nlohmann::json shownB = nlohmann::json::parse(bm.TaskShow(taskB, 0, bErr), nullptr, false);
        std::string btKinds;
        for (const auto& entry : shownB["log"]) btKinds += entry.value("kind", std::string()) + " ";
        Check(btKinds.find("bt_started") != std::string::npos && btKinds.find("bt_finished") != std::string::npos,
              "100-2b: task log holds bt_started and bt_finished");
        Check(!JsonGetBool(bm.TaskShow("task_nosuch" + ts2, 0, bErr), "ok", true),
              "100-2b: TaskLog does not create a record");

        // External add: task_id in the JSON is ignored (only the task argument links a job).
        const std::string extJob = "[{\"id\":\"EXT-" + ts2 + "\",\"command\":\"cmd /c exit 0\",\"summary\":\"x\","
                                   "\"timeout_sec\":30,\"max_attempts\":1,\"task_id\":\"" + taskB + "\"}]";
        Check(JsonGetBool(bm.TaskQueueAdd("btq-ext-" + ts2, extJob, 1, "", bErr), "ok", false),
              "100-2b: external job with a task_id JSON field added");
        Check(bm.TaskQueueGet("EXT-" + ts2, false, 0, bErr).find(taskB) == std::string::npos,
              "100-2b: external taskqueue_add ignores task_id");

        // A hidden job cannot belong to a task.
        const std::string hiddenJob = "{\"id\":\"HID-" + ts2 + "\",\"command\":\"cmd /c exit 0\",\"summary\":\"h\","
                                      "\"timeoutSec\":30,\"hidden\":true,\"task_id\":\"" + taskB + "\"}";
        TaskQueueBtRef hiddenRef = btRef;
        hiddenRef.id = "bt-hidden-" + ts2;
        Check(!JsonGetBool(bm.AddBtJob("btq-hid-" + ts2, hiddenJob, hiddenRef, bErr), "ok", true),
              "100-2b: a hidden BT job with a task_id is rejected");

        bPm.SetProcessFinishedCallback(nullptr);
        bm.ShutdownTaskQueueManager();
        bm.SetProcessManager(nullptr);
    }

    {
        // 100-3: automatic task log entries for takeover, takeover_completed, cancel, and close.
        auto parse = [](const std::string& raw) {
            nlohmann::json j = nlohmann::json::parse(raw, nullptr, false);
            return j.is_object() ? j : nlohmann::json::object();
        };
        auto countKind = [](const nlohmann::json& shown, const std::string& kind) {
            int n = 0;
            for (const auto& entry : shown.value("log", nlohmann::json::array())) {
                if (entry.value("kind", std::string()) == kind) ++n;
            }
            return n;
        };
        const std::string ts3 = std::to_string(GetCurrentProcessId());
        TaskQueueManager lm;
        ProcessManager lPm;
        lm.SetProcessManager(&lPm);
        lPm.SetProcessFinishedCallback([&lm](int pid, int ec, const std::string& kind) {
            lm.OnProcessFinished(pid, ec, kind);
        });
        std::string lErr;
        const std::string taskL = "task_log1003_" + ts3;
        const std::string qL = "lq-1003-" + ts3;
        Check(parse(lm.TaskCreate("100-3 log test", "", taskL, "", lErr, kFallbackParams)).value("ok", false),
              "100-3: task created");

        const std::string jTake = "L1003-TAKE-" + ts3;
        const std::string jCancel = "L1003-CAN-" + ts3;
        const std::string jClose = "L1003-CLS-" + ts3;
        const std::string jobsJson = "["
            "{\"id\":\"" + jTake + "\",\"command\":\"cmd /c exit 1\",\"summary\":\"take\",\"timeout_sec\":30,\"max_attempts\":1},"
            "{\"id\":\"" + jCancel + "\",\"command\":\"cmd /c exit 0\",\"summary\":\"cancel\",\"timeout_sec\":30,\"max_attempts\":1,\"depends_on\":[\"" + jTake + "\"]},"
            "{\"id\":\"" + jClose + "\",\"command\":\"cmd /c exit 0\",\"summary\":\"close\",\"timeout_sec\":30,\"max_attempts\":1,\"depends_on\":[\"" + jTake + "\"]}"
            "]";
        Check(parse(lm.TaskQueueAdd(qL, jobsJson, 1, "", lErr, "", taskL)).value("ok", false),
              "100-3: jobs added to task");
        Check(WaitForState(lm, jTake, "failed", 8000), "100-3: takeover target job fails");

        const nlohmann::json beforeTake = parse(lm.TaskShow(taskL, 0, lErr));
        Check(countKind(beforeTake, "takeover") == 0 && countKind(beforeTake, "takeover_completed") == 0 &&
                  countKind(beforeTake, "job_cancelled") == 0,
              "100-3: no takeover/cancel log entries yet");

        Check(parse(lm.TaskQueueCancel(jCancel, lErr)).value("ok", false), "100-3: job cancel succeeds");
        const nlohmann::json afterCancel = parse(lm.TaskShow(taskL, 0, lErr));
        Check(countKind(afterCancel, "job_cancelled") == 1,
              "100-3: job cancel logs 1 job_cancelled entry");

        Check(parse(lm.TaskQueueClose(jClose, lErr)).value("ok", false), "100-3: job close succeeds");
        const nlohmann::json afterClose = parse(lm.TaskShow(taskL, 0, lErr));
        Check(countKind(afterClose, "job_cancelled") == 2,
              "100-3: job close logs 1 more job_cancelled entry");

        Check(parse(lm.TaskQueueTakeover(jTake, "alice", "manual fix", lErr)).value("ok", false),
              "100-3: takeover succeeds");
        const nlohmann::json afterTake = parse(lm.TaskShow(taskL, 0, lErr));
        Check(countKind(afterTake, "takeover") == 1 &&
                  afterTake["log"].back().value("text", std::string()).find("alice") != std::string::npos &&
                  afterTake["log"].back().value("text", std::string()).find("manual fix") != std::string::npos,
              "100-3: takeover logs 1 takeover entry with by and reason");

        Check(parse(lm.TaskQueueComplete(jTake, "done", "succeeded", "fixed by hand", lErr)).value("ok", false),
              "100-3: takeover complete succeeds");
        const nlohmann::json afterComplete = parse(lm.TaskShow(taskL, 0, lErr));
        Check(countKind(afterComplete, "takeover_completed") == 1 &&
                  afterComplete["log"].back().value("text", std::string()).find("succeeded") != std::string::npos &&
                  afterComplete["log"].back().value("text", std::string()).find("fixed by hand") != std::string::npos,
              "100-3: takeover complete logs 1 takeover_completed entry with result and reason");

        lPm.SetProcessFinishedCallback(nullptr);
        lm.ShutdownTaskQueueManager();
        lm.SetProcessManager(nullptr);
    }

    {
        // 100-4: dependency resolution across supersedes + task summary & task filter in TaskQueueList/Get.
        auto parse = [](const std::string& raw) {
            nlohmann::json j = nlohmann::json::parse(raw, nullptr, false);
            return j.is_object() ? j : nlohmann::json::object();
        };
        const std::string ts4 = std::to_string(GetCurrentProcessId());
        TaskQueueManager dm;
        ProcessManager dPm;
        dm.SetProcessManager(&dPm);
        dPm.SetProcessFinishedCallback([&dm](int pid, int ec, const std::string& kind) {
            dm.OnProcessFinished(pid, ec, kind);
        });
        std::string dErr;
        const std::string taskNamed = "task_1004_" + ts4;
        const std::string qD = "dq-1004-" + ts4;
        Check(parse(dm.TaskCreate("100-4 named task", "test list & deps", taskNamed, "", dErr, kFallbackParams)).value("ok", false),
              "100-4: named task created");

        const std::string jA = "D1004-A-" + ts4;
        const std::string jB = "D1004-B-" + ts4;
        const std::string jA2 = "D1004-A2-" + ts4;
        const std::string jImp = "D1004-IMP-" + ts4;

        const std::string abJson = "["
            "{\"id\":\"" + jA + "\",\"command\":\"cmd /c exit 1\",\"summary\":\"A fails\",\"timeout_sec\":30,\"max_attempts\":1},"
            "{\"id\":\"" + jB + "\",\"command\":\"cmd /c exit 0\",\"summary\":\"B waits on A\",\"timeout_sec\":30,\"max_attempts\":1,\"depends_on\":[\"" + jA + "\"]}"
            "]";
        Check(parse(dm.TaskQueueAdd(qD, abJson, 1, "", dErr, "", taskNamed)).value("ok", false),
              "100-4: A and B added to named task");
        Check(WaitForState(dm, jA, "failed", 8000), "100-4: A fails");
        Check(WaitForState(dm, jB, "blocked", 8000), "100-4: B becomes blocked after A fails");

        // Add A2 superseding A; B should unblock and succeed once A2 succeeds.
        const std::string a2Json = "["
            "{\"id\":\"" + jA2 + "\",\"command\":\"cmd /c exit 0\",\"summary\":\"A2 succeeds\",\"timeout_sec\":30,\"max_attempts\":1,"
            "\"supersedes\":\"" + jA + "\",\"supersede_reason\":\"fix A\"}"
            "]";
        Check(parse(dm.TaskQueueAdd(qD, a2Json, 1, "", dErr, "", taskNamed)).value("ok", false),
              "100-4: A2 superseding A added");
        Check(WaitForState(dm, jA2, "succeeded", 8000), "100-4: A2 succeeds");
        Check(WaitForState(dm, jB, "succeeded", 8000), "100-4: B unblocks and succeeds after A2 succeeds");

        // Add an implicit-task job (no task argument).
        const std::string impJson = "[{\"id\":\"" + jImp + "\",\"command\":\"cmd /c exit 0\",\"summary\":\"implicit\",\"timeout_sec\":30,\"max_attempts\":1}]";
        Check(parse(dm.TaskQueueAdd(qD, impJson, 1, "", dErr)).value("ok", false),
              "100-4: implicit job added");
        Check(WaitForState(dm, jImp, "succeeded", 8000), "100-4: implicit job succeeds");

        // TaskQueueGet includes task object: with title for named task, without title for implicit task.
        const nlohmann::json getB = parse(dm.TaskQueueGet(jB, false, 0, dErr));
        Check(getB.value("ok", false) && getB.contains("job") && getB["job"].contains("task") &&
                  getB["job"]["task"].value("id", std::string()) == taskNamed &&
                  getB["job"]["task"].value("title", std::string()) == "100-4 named task" &&
                  getB["job"]["task"].value("state", std::string()) == "succeeded",
              "100-4: TaskQueueGet named task job carries task{id,title,state}");

        const nlohmann::json getImp = parse(dm.TaskQueueGet(jImp, false, 0, dErr));
        Check(getImp.value("ok", false) && getImp.contains("job") && getImp["job"].contains("task") &&
                  getImp["job"]["task"].value("id", std::string()) == jImp &&
                  !getImp["job"]["task"].contains("title") &&
                  getImp["job"]["task"].value("state", std::string()) == "succeeded",
              "100-4: TaskQueueGet implicit task job carries task{id,state} without title");

        // TaskQueueList with task filter returns only that task's jobs, each carrying task{...}.
        const nlohmann::json listNamed = parse(dm.TaskQueueList("", "", 0, dErr, "", "", false, taskNamed));
        Check(listNamed.value("ok", false) && listNamed["jobs"].size() == 3,
              "100-4: TaskQueueList task filter returns 3 jobs for named task");
        bool allNamedOk = true;
        for (const auto& j : listNamed["jobs"]) {
            if (!j.contains("task") || j["task"].value("id", std::string()) != taskNamed ||
                j["task"].value("title", std::string()) != "100-4 named task" ||
                j["task"].value("state", std::string()) != "succeeded") {
                allNamedOk = false;
            }
        }
        Check(allNamedOk, "100-4: TaskQueueList named task jobs all carry matching task field");

        const nlohmann::json listImp = parse(dm.TaskQueueList("", "", 0, dErr, "", "", false, jImp));
        Check(listImp.value("ok", false) && listImp["jobs"].size() == 1 &&
                  listImp["jobs"][0].value("id", std::string()) == jImp &&
                  listImp["jobs"][0].contains("task") &&
                  !listImp["jobs"][0]["task"].contains("title"),
              "100-4: TaskQueueList task filter returns only the implicit task job without title");

        dPm.SetProcessFinishedCallback(nullptr);
        dm.ShutdownTaskQueueManager();
        dm.SetProcessManager(nullptr);
    }

    // ------------------------------------------------------------------
    // Card 100-5: Dashboard task-lineage view pure row builder & TaskList version
    // ------------------------------------------------------------------
    {
        // 1. Compact result formatting
        Check(FormatTaskResultsCompact({"failed", "failed", "succeeded"}) == "\xE2\x9C\x97\xE2\x9C\x97\xE2\x9C\x93",
              "100-5: FormatTaskResultsCompact short (✗✗✓)");
        std::vector<std::string> many(6, "failed");
        many.push_back("succeeded");
        many.push_back("failed");
        many.push_back("succeeded");
        Check(FormatTaskResultsCompact(many, 8) == "\xE2\x9C\x97\xC3\x97" "6 \xE2\x9C\x93 \xE2\x9C\x97 \xE2\x9C\x93",
              "100-5: FormatTaskResultsCompact run-length (✗×6 ✓ ✗ ✓)");

        // 2. BuildTaskDisplayRows: 2-level Task view, auto-expand/collapse, implicit single job, superseded dimming, MoreJobs
        std::vector<nlohmann::json> tasks = {
            {{"id", "task_run"}, {"title", "Running task"}, {"state", "running"}, {"updatedAt", "2026-11-23T10:05:00Z"}},
            {{"id", "task_done"}, {"title", "Done task"}, {"state", "succeeded"}, {"updatedAt", "2026-11-23T10:04:00Z"}}
        };
        std::vector<nlohmann::json> jobs = {
            {{"id", "j_run"}, {"task_id", "task_run"}, {"state", "running"}, {"created_at", "2026-11-23T10:05:00Z"}},
            {{"id", "j_done_2"}, {"task_id", "task_done"}, {"state", "succeeded"}, {"supersedes", "j_done_1"}, {"created_at", "2026-11-23T10:04:00Z"}},
            {{"id", "j_done_1"}, {"task_id", "task_done"}, {"state", "failed"}, {"superseded_by", "j_done_2"}, {"created_at", "2026-11-23T10:03:00Z"}},
            {{"id", "j_imp"}, {"state", "succeeded"}, {"created_at", "2026-11-23T10:02:00Z"}},
            {{"id", "group:bt_1"}, {"state", "running"}, {"created_at", "2026-11-23T10:01:00Z"}}
        };

        TaskViewCounts counts;
        std::unordered_map<std::string, bool> overrides;
        std::unordered_set<std::string> showAll;
        auto rows = BuildTaskDisplayRows(jobs, tasks, /*taskViewMode=*/true, overrides, showAll, counts, 8);
        Check(counts.totalTasks == 3 && counts.runningTasks == 1 && counts.succeededTasks == 2,
              "100-5: TaskViewCounts counts explicit + implicit tasks (excluding pure virtual BT)");
        Check(counts.totalJobs == 4 && counts.runningJobs == 1 && counts.succeededJobs == 2 && counts.failedJobs == 1,
              "100-5: TaskViewCounts counts real jobs");

        // Expected order: task_run (heading, expanded) -> j_run (indent 1) -> task_done (heading, collapsed) -> j_imp (implicit, no heading, indent 0) -> group:bt_1 (indent 0)
        Check(rows.size() == 5, "100-5: collapsed succeeded task hides children; implicit single job has no heading");
        Check(rows[0].kind == TaskDisplayRowKind::TaskHeading && rows[0].taskId == "task_run" && rows[0].expanded,
              "100-5: running task auto-expanded");
        Check(rows[1].kind == TaskDisplayRowKind::Job && rows[1].jobId == "j_run" && rows[1].indent == 1,
              "100-5: child job indented");
        Check(rows[2].kind == TaskDisplayRowKind::TaskHeading && rows[2].taskId == "task_done" && !rows[2].expanded &&
                  rows[2].resultsCompact == "\xE2\x9C\x93\xE2\x9C\x97" && rows[2].jobCount == 2,
              "100-5: succeeded task auto-collapsed with compact result ✓✗ and jobCount=2");
        Check(rows[3].kind == TaskDisplayRowKind::Job && rows[3].jobId == "j_imp" && rows[3].indent == 0,
              "100-5: implicit single job renders flat without heading");
        Check(rows[4].kind == TaskDisplayRowKind::Job && rows[4].jobId == "group:bt_1" && rows[4].indent == 0,
              "100-5: virtual BT row renders flat");

        // Expand task_done via override: superseded job is marked isSuperseded=true
        overrides["task_done"] = true;
        auto expandedRows = BuildTaskDisplayRows(jobs, tasks, true, overrides, showAll, counts, 8);
        bool foundSuperseded = false;
        for (const auto& r : expandedRows) {
            if (r.kind == TaskDisplayRowKind::Job && r.jobId == "j_done_1" && r.isSuperseded &&
                r.supersededBy == "j_done_2" && r.indent == 1) {
                foundSuperseded = true;
            }
        }
        Check(foundSuperseded, "100-5: expanded task marks superseded failure with isSuperseded & supersededBy");

        // 3. 103-3: 3-level hierarchy (task -> direction -> job), DirectionHeading for >=2 jobs or BT,
        //    no DirectionHeading for 1-job jobs direction, task resultsCompact per direction.
        {
            std::vector<nlohmann::json> dTasks = {
                {{"id", "t_3lvl"}, {"title", "3-level task"}, {"state", "running"}, {"updatedAt", "2026-11-24T10:10:00Z"}}
            };
            std::vector<nlohmann::json> dJobs = {
                // Single-job jobs direction -> no DirectionHeading, indent = 1
                {{"id", "j_single"}, {"task_id", "t_3lvl"}, {"direction_id", "dir_single"}, {"state", "succeeded"}, {"created_at", "2026-11-24T10:01:00Z"}},
                // Multi-job jobs direction -> DirectionHeading at indent 1, jobs at indent 2
                {{"id", "j_multi_1"}, {"task_id", "t_3lvl"}, {"direction_id", "dir_multi"}, {"state", "failed"}, {"summary", "Batch 1"}, {"created_at", "2026-11-24T10:02:00Z"}},
                {{"id", "j_multi_2"}, {"task_id", "t_3lvl"}, {"direction_id", "dir_multi"}, {"state", "succeeded"}, {"summary", "Batch 2"}, {"created_at", "2026-11-24T10:03:00Z"}},
                // BT direction -> DirectionHeading at indent 1, child job at indent 2
                {{"id", "direction:dir_bt"}, {"task_id", "t_3lvl"}, {"direction_id", "dir_bt"}, {"state", "running"}, {"summary", "My BT"}, {"virtual", true}, {"created_at", "2026-11-24T10:04:00Z"}},
                {{"id", "j_bt_1"}, {"task_id", "t_3lvl"}, {"direction_id", "dir_bt"}, {"state", "running"}, {"bt", {{"id", "bt_x"}}}, {"created_at", "2026-11-24T10:05:00Z"}},
                // Implicit taskqueue add (2 jobs, no task_id) -> DirectionHeading at indent 0, jobs at indent 1
                {{"id", "j_imp_1"}, {"direction_id", "dir_imp"}, {"state", "running"}, {"summary", "Imp 1"}, {"created_at", "2026-11-24T10:06:00Z"}},
                {{"id", "j_imp_2"}, {"direction_id", "dir_imp"}, {"state", "pending"}, {"summary", "Imp 2"}, {"created_at", "2026-11-24T10:07:00Z"}}
            };
            TaskViewCounts dCounts;
            std::unordered_map<std::string, bool> dOv;
            std::unordered_set<std::string> dAll;
            auto dRows = BuildTaskDisplayRows(dJobs, dTasks, true, dOv, dAll, dCounts, 8);
            bool sawTask = false, sawSingle = false, sawMultiDir = false, sawMultiJob = false, sawBtDir = false, sawBtJob = false, sawImpDir = false, sawImpJob = false;
            std::vector<std::string> dirOrderSeen;
            for (const auto& r : dRows) {
                if (r.kind == TaskDisplayRowKind::DirectionHeading && r.taskId == "t_3lvl") {
                    dirOrderSeen.push_back(r.directionId);
                }
                if (r.kind == TaskDisplayRowKind::TaskHeading && r.taskId == "t_3lvl") {
                    // Newest first: dir_bt (▶), dir_multi (✗), dir_single (✓) -> ▶✗✓
                    sawTask = (r.indent == 0 && r.resultsCompact == "\xE2\x96\xB6\xE2\x9C\x97\xE2\x9C\x93");
                } else if (r.kind == TaskDisplayRowKind::Job && r.jobId == "j_single") {
                    sawSingle = (r.indent == 1);
                } else if (r.kind == TaskDisplayRowKind::DirectionHeading && r.directionId == "dir_multi") {
                    sawMultiDir = (r.indent == 1 && r.resultsCompact == "\xE2\x9C\x97\xE2\x9C\x93" && r.jobCount == 2);
                } else if (r.kind == TaskDisplayRowKind::Job && r.jobId == "j_multi_1") {
                    sawMultiJob = (r.indent == 2);
                } else if (r.kind == TaskDisplayRowKind::DirectionHeading && r.directionId == "dir_bt") {
                    sawBtDir = (r.indent == 1 && r.directionKind == "bt");
                } else if (r.kind == TaskDisplayRowKind::Job && r.jobId == "j_bt_1") {
                    sawBtJob = (r.indent == 2);
                } else if (r.kind == TaskDisplayRowKind::DirectionHeading && r.directionId == "dir_imp") {
                    sawImpDir = (r.indent == 0 && r.jobCount == 2);
                } else if (r.kind == TaskDisplayRowKind::Job && r.jobId == "j_imp_1") {
                    sawImpJob = (r.indent == 1);
                }
            }
            Check(sawTask, "103-3: TaskHeading has indent 0 and per-direction resultsCompact");
            Check(dirOrderSeen.size() == 2 && dirOrderSeen[0] == "dir_bt" && dirOrderSeen[1] == "dir_multi",
                  "103-3: directions are listed newest first");
            Check(sawSingle, "103-3: single-job jobs direction omits DirectionHeading (indent 1)");
            Check(sawMultiDir && sawMultiJob, "103-3: multi-job jobs direction has DirectionHeading (indent 1) and jobs (indent 2)");
            Check(sawBtDir && sawBtJob, "103-3: BT direction has DirectionHeading (indent 1) and jobs (indent 2)");
            Check(sawImpDir && sawImpJob, "103-3: implicit multi-job add has DirectionHeading (indent 0) and jobs (indent 1)");
        }

        // A running job must not get an end time, even if the task state says succeeded.
        {
            std::vector<nlohmann::json> eTasks = {
                {{"id", "t_end"}, {"title", "end time"}, {"state", "succeeded"}, {"updatedAt", "2026-11-27T10:10:00Z"}}
            };
            std::vector<nlohmann::json> eJobs = {
                {{"id", "e_run"}, {"task_id", "t_end"}, {"direction_id", "dir_end"},
                 {"state", "running"}, {"summary", "still running"}, {"created_at", "2026-11-27T10:00:00Z"}}
            };
            TaskViewCounts eCounts;
            std::unordered_map<std::string, bool> eOv;
            std::unordered_set<std::string> eAll;
            bool sawTaskEnd = false;
            for (const auto& r : BuildTaskDisplayRows(eJobs, eTasks, true, eOv, eAll, eCounts, 8)) {
                if (r.kind == TaskDisplayRowKind::TaskHeading && r.taskId == "t_end") {
                    sawTaskEnd = true;
                    Check(r.endTime.empty(), "103-3: task with a running job has no end time");
                }
            }
            Check(sawTaskEnd, "103-3: end-time task heading exists");
        }

        // Running task/direction headings carry the countdown of their running jobs.
        {
            std::time_t startEpoch = static_cast<std::time_t>(GetNowEpochSec()) - 60;
            std::tm lt = {};
            LocalTimeFromSec(&startEpoch, &lt);
            char buf[64] = {};
            std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &lt);
            const std::string startedAt = buf;

            std::vector<nlohmann::json> rTasks = {
                {{"id", "t_left"}, {"title", "countdown"}, {"state", "running"}, {"updatedAt", "2026-11-27T10:10:00Z"}}
            };
            std::vector<nlohmann::json> rJobs = {
                {{"id", "r_run"}, {"task_id", "t_left"}, {"direction_id", "dir_left"},
                 {"state", "running"}, {"summary", "running job"}, {"timeout_sec", 300},
                 {"attempts", nlohmann::json::array({{{ "start", startedAt }}})}},
                {{"id", "r_done"}, {"task_id", "t_left"}, {"direction_id", "dir_left"},
                 {"state", "succeeded"}, {"summary", "finished job"}, {"created_at", "2026-11-27T09:00:00Z"}}
            };
            TaskViewCounts rCounts;
            std::unordered_map<std::string, bool> rOv;
            std::unordered_set<std::string> rAll;
            bool sawTaskLeft = false, sawDirLeft = false;
            for (const auto& r : BuildTaskDisplayRows(rJobs, rTasks, true, rOv, rAll, rCounts, 8)) {
                if (r.kind == TaskDisplayRowKind::TaskHeading && r.taskId == "t_left") {
                    sawTaskLeft = r.hasTimeLeft && r.hasTimeBudget && r.endTime.empty() &&
                                  r.remainingSec >= 235 && r.remainingSec <= 240;
                } else if (r.kind == TaskDisplayRowKind::DirectionHeading && r.directionId == "dir_left") {
                    sawDirLeft = r.hasTimeLeft && r.hasTimeBudget && r.endTime.empty() &&
                                 r.remainingSec >= 235 && r.remainingSec <= 240;
                }
            }
            Check(sawTaskLeft, "103-3: running task heading has a remaining-time countdown");
            Check(sawDirLeft, "103-3: running direction heading has a remaining-time countdown");
        }

        // Older jobs summary ("MoreJobs") when exceeding maxVisibleJobsPerTask=1
        auto cappedRows = BuildTaskDisplayRows(jobs, tasks, true, overrides, showAll, counts, 1);
        bool foundMore = false;
        for (const auto& r : cappedRows) {
            if (r.kind == TaskDisplayRowKind::MoreJobs && r.taskId == "task_done" && r.hiddenJobCount == 1 && r.indent == 1) {
                foundMore = true;
            }
        }
        Check(foundMore, "100-5: MoreJobs row summarizes older hidden jobs");

        // Job view (flat)
        auto flatRows = BuildTaskDisplayRows(jobs, tasks, /*taskViewMode=*/false, overrides, showAll, counts, 8);
        Check(flatRows.size() == jobs.size() && flatRows[0].indent == 0 && flatRows[0].taskTitle == "Running task",
              "100-5: Job view is flat with taskTitle populated");

        // 102-6: visibleFinishedCount slicing, "Load 20 more" row and query filtering.
        {
            std::vector<nlohmann::json> fTasks;
            std::vector<nlohmann::json> fJobs;
            for (int i = 0; i < 5; ++i) {
                const std::string id = "f_task_" + std::to_string(i);
                fTasks.push_back({{"id", id},
                                  {"title", i == 2 ? "special build" : "ordinary build"},
                                  {"state", "succeeded"},
                                  {"updatedAt", "2026-11-24T10:0" + std::to_string(i) + ":00Z"}});
                fJobs.push_back({{"id", "f_job_" + std::to_string(i)},
                                 {"task_id", id},
                                 {"state", "succeeded"},
                                 {"summary", i == 2 ? "special summary" : "normal summary"},
                                 {"created_at", "2026-11-24T10:0" + std::to_string(i) + ":00Z"}});
            }
            fJobs.push_back({{"id", "f_live"}, {"state", "running"}, {"summary", "live job"},
                             {"created_at", "2026-11-24T10:10:00Z"}});
            TaskViewCounts fCounts;
            std::unordered_map<std::string, bool> fOv;
            std::unordered_set<std::string> fAll;
            auto fRows = BuildTaskDisplayRows(fJobs, fTasks, /*taskViewMode=*/false, fOv, fAll, fCounts, 8);
            Check(fCounts.totalTasks == 6 && fCounts.succeededTasks == 5 && fCounts.runningTasks == 1 &&
                      fCounts.totalJobs == 6,
                  "102-6: TaskViewCounts reflect the whole task/job tables, not the display slice");

            auto limited = FilterTaskDisplayRows(fRows, /*visibleFinishedCount=*/2, /*query=*/"");
            Check(limited.totalFinished == 5 && limited.shownFinished == 2 && limited.hasMore,
                  "102-6: finished rows counted in full, only visibleFinishedCount kept");
            Check(limited.rows.size() == 4 &&
                      limited.rows.back().kind == TaskDisplayRowKind::LoadMoreFinished &&
                      limited.rows.back().hiddenFinishedCount == 3,
                  "102-6: LoadMoreFinished row reports 3 hidden finished rows");
            Check(!limited.rows.empty() && limited.rows.front().jobId == "f_job_0",
                  "102-6: first visibleFinishedCount finished rows kept in display order");
            Check(limited.rows.back().kind == TaskDisplayRowKind::LoadMoreFinished ||
                      std::any_of(limited.rows.begin(), limited.rows.end(), [](const TaskDisplayRow& r) {
                          return r.jobId == "f_live";
                      }),
                  "102-6: unfinished rows are never dropped by the limit");

            auto more = FilterTaskDisplayRows(fRows, /*visibleFinishedCount=*/20, /*query=*/"");
            Check(!more.hasMore && more.rows.size() == fRows.size() && more.shownFinished == 5,
                  "102-6: no LoadMoreFinished row when everything fits");

            auto searched = FilterTaskDisplayRows(fRows, /*visibleFinishedCount=*/30, /*query=*/"special");
            Check(searched.queryActive && !searched.rows.empty(),
                  "102-6: query keeps matching rows");
            bool onlySpecial = true;
            for (const auto& r : searched.rows) {
                if (r.kind == TaskDisplayRowKind::LoadMoreFinished) continue;
                if (TaskDisplayRowQueryText(r).find("special") == std::string::npos) onlySpecial = false;
            }
            Check(onlySpecial, "102-6: query filters out non-matching rows case-insensitively");

            auto cleared = FilterTaskDisplayRows(fRows, /*visibleFinishedCount=*/2, /*query=*/"");
            Check(cleared.rows.size() == limited.rows.size() && cleared.totalFinished == 5,
                  "102-6: clearing the query restores the normal limited view");

            TaskDisplayFilterOptions keepOpts;
            keepOpts.visibleFinishedCount = 2;
            keepOpts.keepTaskIds.insert("f_task_2");
            const auto kept = FilterTaskDisplayRows(fRows, keepOpts);
            bool keptSpecial = false;
            for (const auto& r : kept.rows) {
                if (r.jobId == "f_job_2") keptSpecial = true;
            }
            Check(keptSpecial && kept.shownFinished == 3 && kept.totalFinished == 5 &&
                      kept.rows.back().hiddenFinishedCount == 2,
                  "102-6: a recent task keeps its rows past the finished limit");

            std::vector<nlohmann::json> manyJobs;
            for (int i = 0; i < 35; ++i) {
                manyJobs.push_back({{"id", "many_job_" + std::to_string(i)},
                                    {"task_id", "many_task"},
                                    {"state", "succeeded"},
                                    {"created_at", "2026-11-24T11:00:00Z"}});
            }
            std::vector<nlohmann::json> manyTasks = {
                {{"id", "many_task"}, {"title", "many"}, {"state", "succeeded"},
                 {"updatedAt", "2026-11-24T11:00:00Z"}}
            };
            TaskViewCounts mCounts;
            std::unordered_map<std::string, bool> mOv;
            std::unordered_set<std::string> mAll;
            const auto mRows = BuildTaskDisplayRows(manyJobs, manyTasks, /*taskViewMode=*/false,
                                                    mOv, mAll, mCounts, 8);
            TaskDisplayFilterOptions mOpts;
            mOpts.visibleFinishedCount = 30;
            mOpts.keepTaskIds.insert("many_task");
            const auto mFiltered = FilterTaskDisplayRows(mRows, mOpts);
            Check(mFiltered.rows.size() == 35 && !mFiltered.hasMore,
                  "102-6: 35 finished rows of a recent task are all kept");
        }

        // 3. TaskList version & since_version
        auto parse = [](const std::string& raw) {
            nlohmann::json j = nlohmann::json::parse(raw, nullptr, false);
            return j.is_object() ? j : nlohmann::json::object();
        };
        std::error_code vEc;
        std::filesystem::create_directories(dir + L"\\v1005", vEc);
        SetDataDirectoryOverride(dir + L"\\v1005");
        ProcessManager vPm;
        TaskQueueManager vTm;
        vTm.SetProcessManager(&vPm);
        std::string vErr;
        const nlohmann::json cRes = parse(vTm.TaskCreate("v test", "intent", "", "", vErr, kFallbackParams));
        Check(cRes.value("ok", false), "100-5: TaskCreate for version check");
        const nlohmann::json l1 = parse(vTm.TaskList("", 0, vErr));
        Check(l1.value("ok", false) && l1.contains("version") && l1["version"].is_number_integer(),
              "100-5: TaskList returns version");
        const int64_t ver1 = l1.value("version", int64_t(-1));
        const nlohmann::json l2 = parse(vTm.TaskList("", 0, vErr, ver1));
        Check(l2.value("ok", false) && l2.value("unchanged", false) && l2.value("version", int64_t(-1)) == ver1,
              "100-5: TaskList with matching since_version returns unchanged:true");
        vTm.TaskNote(cRes.value("id", std::string()), "bump version", "", vErr);
        const nlohmann::json l3 = parse(vTm.TaskList("", 0, vErr, ver1));
        Check(l3.value("ok", false) && !l3.value("unchanged", false) && l3.value("version", int64_t(-1)) > ver1,
              "100-5: TaskList with stale since_version returns updated tasks and higher version");

        // B8 (doc/20261213-hancho-bt.md): the counters behind since_version start over with every
        // core, so a cursor a client kept from the previous run can equal the new run's counter.
        // Every incremental answer names the run it belongs to; a client that sees a new id drops
        // its cursors instead of trusting an "unchanged" that was meant for another run.
        const std::string boot1 = l1.value("boot", std::string());
        Check(!boot1.empty(), "B8: task_list names the core run");
        Check(l2.value("boot", std::string()) == boot1,
              "B8: task_list unchanged answer keeps the core run id");
        {
            TaskQueueManager restarted;  // same data directory, a new core run
            std::string rErr;
            const nlohmann::json r1 = parse(restarted.TaskList("", 0, rErr));
            const std::string boot2 = r1.value("boot", std::string());
            Check(!boot2.empty() && boot2 != boot1,
                  "B8: a restarted core reports a different run id");
            // The trap: a fresh counter starts at 0, so the old cursor can match exactly and the
            // task list is withheld. The answer still carries the new run id, which is what tells
            // the dashboard to refetch.
            const nlohmann::json r2 = parse(restarted.TaskList("", 0, rErr, 0));
            Check(r2.value("ok", false) &&
                  ((r2.value("unchanged", false) && r2.value("boot", std::string()) == boot2) ||
                   !r2.value("unchanged", false)),
                  "B8: a colliding cursor cannot hide the new run");
            const nlohmann::json ch = parse(restarted.TaskQueueChanges(0, true, rErr));
            Check(ch.value("boot", std::string()) == boot2,
                  "B8: taskqueue_changes names the core run");
            const nlohmann::json dl = parse(restarted.DirectionList("", "", 0, rErr));
            Check(dl.value("boot", std::string()) == boot2,
                  "B8: direction_list names the core run");
            restarted.ShutdownTaskQueueManager();
        }
        vTm.ShutdownTaskQueueManager();
        vTm.SetProcessManager(nullptr);
    }

    // Card 100-7: TaskQueueSupersede (cloning, id numbering, BT rejection, task inheritance).
    {
        auto parse = [](const std::string& raw) {
            nlohmann::json j = nlohmann::json::parse(raw, nullptr, false);
            return j.is_object() ? j : nlohmann::json::object();
        };
        TaskQueueManager supTm;
        ProcessManager supPm;
        supTm.SetProcessManager(&supPm);
        supPm.SetProcessFinishedCallback([&supTm](int pid, int ec, const std::string& kind) {
            supTm.OnProcessFinished(pid, ec, kind);
        });

        std::string sErr;
        const nlohmann::json tc = parse(supTm.TaskCreate("100-7 supersede task", "test supersede", "", "", sErr, kFallbackParams));
        Check(tc.value("ok", false), "100-7: TaskCreate succeeds");
        const std::string tId = tc.value("id", std::string());

        const std::string jobsJson = R"([{
            "id": "sup-orig",
            "command": "cmd /c exit 1",
            "summary": "original summary",
            "timeoutSec": 45,
            "maxAttempts": 1,
            "priority": 3,
            "env": {"FOO": "bar"}
        }])";
        Check(parse(supTm.TaskQueueAdd("q100-7", jobsJson, 1, "", sErr, "", tId)).value("ok", false),
              "100-7: TaskQueueAdd orig succeeds");
        Check(WaitForState(supTm, "sup-orig", "failed", 8000), "100-7: sup-orig fails");

        // Reject missing reason or >2000 byte reason.
        Check(!parse(supTm.TaskQueueSupersede("sup-orig", "", "", "{}", "", sErr)).value("ok", true),
              "100-7: empty reason rejected");
        Check(!parse(supTm.TaskQueueSupersede("sup-orig", std::string(2001, 'x'), "", "{}", "", sErr)).value("ok", true),
              "100-7: >2000 byte reason rejected");

        // Supersede with command & timeout override; default id -> sup-orig-s1.
        const nlohmann::json sup1 = parse(supTm.TaskQueueSupersede(
            "sup-orig", "fix command and timeout", "",
            R"({"command":"cmd /c exit 0","timeoutSec":60})",
            R"({"session":"sess-sup-1"})", sErr));
        Check(sup1.value("ok", false), "100-7: TaskQueueSupersede succeeds: " + sErr);
        Check(sup1.value("id", std::string()) == "sup-orig-s1", "100-7: default id is sup-orig-s1");
        Check(sup1.value("supersedes", std::string()) == "sup-orig", "100-7: supersedes points to sup-orig");
        Check(sup1.value("taskqueue", std::string()) == "q100-7", "100-7: same queue preserved");
        Check(sup1.value("task_id", std::string()) == tId, "100-7: task_id inherited");
        const nlohmann::json j1 = sup1.value("job", nlohmann::json::object());
        Check(j1.value("summary", std::string()) == "original summary", "100-7: summary cloned");
        Check(j1.value("priority", 0) == 3, "100-7: priority cloned");
        Check(j1.value("max_attempts", 0) == 1, "100-7: max_attempts cloned");
        Check(j1.contains("env") && j1["env"].value("FOO", std::string()) == "bar", "100-7: env cloned");
        Check(j1.value("timeout_sec", 0) == 60, "100-7: timeoutSec overridden");
        Check(j1.value("command", std::string()) == "cmd /c exit 0", "100-7: command overridden");
        Check(j1.value("supersede_reason", std::string()) == "fix command and timeout",
              "100-7: supersede_reason recorded");
        Check(WaitForState(supTm, "sup-orig-s1", "succeeded", 8000), "100-7: sup-orig-s1 succeeds");

        // Superseding a succeeded job is rejected.
        Check(!parse(supTm.TaskQueueSupersede("sup-orig-s1", "again", "", "{}", "", sErr)).value("ok", true),
              "100-7: cannot supersede succeeded job");

        // ID collision numbering: sup-num -> sup-num-s1 (fails) -> sup-num-s2 (superseding sup-num again).
        const std::string numJobs = R"([{"id":"sup-num","command":"cmd /c exit 1","summary":"num","timeoutSec":30,"maxAttempts":1}])";
        Check(parse(supTm.TaskQueueAdd("q100-7", numJobs, 1, "", sErr)).value("ok", false),
              "100-7: implicit task job added");
        Check(WaitForState(supTm, "sup-num", "failed", 8000), "100-7: sup-num fails");
        const nlohmann::json n1 = parse(supTm.TaskQueueSupersede("sup-num", "try 2", "", "{}", "", sErr));
        Check(n1.value("ok", false) && n1.value("id", std::string()) == "sup-num-s1" &&
                  n1.value("task_id", std::string()) == "sup-num",
              "100-7: first implicit supersede gets -s1 and inherits implicit task_id");
        Check(WaitForState(supTm, "sup-num-s1", "failed", 8000), "100-7: sup-num-s1 fails");
        const nlohmann::json n2 = parse(supTm.TaskQueueSupersede("sup-num", "try 3", "", R"({"command":"cmd /c exit 0"})", "", sErr));
        Check(n2.value("ok", false) && n2.value("id", std::string()) == "sup-num-s2" &&
                  n2.value("supersedes", std::string()) == "sup-num-s1",
              "100-7: second supersede skips -s1 collision to -s2 and walks to head sup-num-s1");
        Check(WaitForState(supTm, "sup-num-s2", "succeeded", 8000), "100-7: sup-num-s2 succeeds");

        // Explicit newId starting with task_ is rejected.
        Check(!parse(supTm.TaskQueueSupersede("sup-num-s2", "bad", "task_bad", "{}", "", sErr)).value("ok", true),
              "100-7: task_ prefix for newId rejected");

        // BT-managed job is rejected.
        TaskQueueBtRef btRef;
        btRef.id = "bt-100-7";
        btRef.node = "leaf";
        btRef.run = 1;
        Check(parse(supTm.AddBtJob("q100-7",
                                   R"({"id":"sup-bt-job","command":"cmd /c exit 1","summary":"bt job","timeoutSec":30})",
                                   btRef, sErr)).value("ok", false),
              "100-7: AddBtJob succeeds");
        Check(WaitForState(supTm, "sup-bt-job", "failed", 8000), "100-7: sup-bt-job fails");
        const nlohmann::json btSup = parse(supTm.TaskQueueSupersede("sup-bt-job", "try", "", "{}", "", sErr));
        Check(!btSup.value("ok", true) && sErr.find("behavior tree") != std::string::npos,
              "100-7: BT-managed job rejected");

        supPm.SetProcessFinishedCallback(nullptr);
        supTm.ShutdownTaskQueueManager();
        supTm.SetProcessManager(nullptr);
    }

    // Card 100-8: repeatedFailures count in TaskShow and TaskQueueGet.
    {
        ProcessManager rfPm;
        TaskQueueManager rfTm;
        rfTm.SetProcessManager(&rfPm);
        rfPm.SetProcessFinishedCallback([&rfTm](int pid, int exitCode, const std::string& endKind) {
            rfTm.OnProcessFinished(pid, exitCode, endKind);
        });
        std::string rErr;
        auto parse = [](const std::string& s) { return nlohmann::json::parse(s, nullptr, false); };

        const nlohmann::json created = parse(rfTm.TaskCreate("100-8 repeat", "test repeatedFailures", "", "{}", rErr, kFallbackParams));
        const std::string taskId = created.value("id", std::string());
        Check(!taskId.empty(), "100-8: task created");
        Check(parse(rfTm.TaskShow(taskId, 0, rErr)).value("repeatedFailures", -1) == 0,
              "100-8: TaskShow repeatedFailures is 0 initially");

        Check(parse(rfTm.TaskQueueAdd("q100-8",
                                      R"([{"id":"rf-1","command":"cmd /c exit 1","summary":"rf1","timeoutSec":30,"maxAttempts":1}])",
                                      1, "", rErr, "", taskId)).value("ok", false),
              "100-8: rf-1 added");
        Check(WaitForState(rfTm, "rf-1", "failed", 8000), "100-8: rf-1 fails");
        Check(parse(rfTm.TaskShow(taskId, 0, rErr)).value("repeatedFailures", -1) == 1 &&
                  parse(rfTm.TaskQueueGet("rf-1", false, 0, rErr))["job"].value("repeatedFailures", -1) == 1,
              "100-8: repeatedFailures is 1 after 1st failure");

        Check(parse(rfTm.TaskQueueAdd("q100-8",
                                      R"([{"id":"rf-2","command":"cmd /c exit 1","summary":"rf2","timeoutSec":30,"maxAttempts":1,"supersedes":"rf-1"}])",
                                      1, "", rErr, "", taskId)).value("ok", false),
              "100-8: rf-2 added");
        Check(WaitForState(rfTm, "rf-2", "failed", 8000), "100-8: rf-2 fails");
        Check(parse(rfTm.TaskShow(taskId, 0, rErr)).value("repeatedFailures", -1) == 2 &&
                  parse(rfTm.TaskQueueGet("rf-2", false, 0, rErr))["job"].value("repeatedFailures", -1) == 2,
              "100-8: repeatedFailures is 2 after 2nd failure");

        Check(parse(rfTm.TaskQueueAdd("q100-8",
                                      R"([{"id":"rf-3","command":"cmd /c exit 1","summary":"rf3","timeoutSec":30,"maxAttempts":1,"supersedes":"rf-2"}])",
                                      1, "", rErr, "", taskId)).value("ok", false),
              "100-8: rf-3 added");
        Check(WaitForState(rfTm, "rf-3", "failed", 8000), "100-8: rf-3 fails");
        Check(parse(rfTm.TaskShow(taskId, 0, rErr)).value("repeatedFailures", -1) == 3 &&
                  parse(rfTm.TaskQueueGet("rf-3", false, 0, rErr))["job"].value("repeatedFailures", -1) == 3,
              "100-8: repeatedFailures is 3 after 3rd failure");

        rfPm.SetProcessFinishedCallback(nullptr);
        rfTm.ShutdownTaskQueueManager();
        rfTm.SetProcessManager(nullptr);
    }

    // 103-1: direction records (core) and job direction_id.
    {
        auto parse = [](const std::string& s) {
            return nlohmann::json::parse(s, nullptr, false);
        };
        const std::wstring dirDataDir = PathJoinWide(dir, L"dir_103_1");
        std::filesystem::remove_all(dirDataDir);
        std::filesystem::create_directories(dirDataDir);
        SetDataDirectoryOverride(dirDataDir);

        {
            ProcessManager dirPm;
            TaskQueueManager dirTm;
            dirTm.SetProcessManager(&dirPm);
            dirPm.SetProcessFinishedCallback([&](int pid, int code, const std::string& endKind) {
                dirTm.OnProcessFinished(pid, code, endKind);
            });
            std::string dErr;

            // 1) Multi-job add without --task: 1 direction, shared direction_id and shared implicit task_id.
            const nlohmann::json add1 = parse(dirTm.TaskQueueAdd(
                "q103-1",
                R"([{"id":"d1-a","command":"cmd /c exit 1","summary":"first job","timeoutSec":30,"maxAttempts":1},)"
                R"({"id":"d1-b","command":"cmd /c echo ok","summary":"second job","timeoutSec":30,"maxAttempts":1}])",
                1, "", dErr));
            Check(add1.value("ok", false), "103-1: multi-job add succeeds");
            const std::string dir1 = add1.value("direction_id", std::string());
            Check(dir1 == "dir_1", "103-1: first direction gets dir_1");
            const nlohmann::json jA = parse(dirTm.TaskQueueGet("d1-a", false, 0, dErr))["job"];
            const nlohmann::json jB = parse(dirTm.TaskQueueGet("d1-b", false, 0, dErr))["job"];
            Check(jA.value("direction_id", std::string()) == dir1 &&
                      jB.value("direction_id", std::string()) == dir1,
                  "103-1: both jobs share direction_id");
            Check(jA.value("task_id", std::string()) == "d1-a" &&
                      jB.value("task_id", std::string()) == "d1-a",
                  "103-1: multi-job add without --task shares implicit task_id");
            nlohmann::json dirRec1;
            Check(dirTm.DirectionGet(dir1, dirRec1) &&
                      dirRec1.value("kind", std::string()) == "jobs" &&
                      dirRec1.value("title", std::string()) == "first job" &&
                      dirRec1.value("taskId", std::string()).empty(),
                  "103-1: direction record stores kind/title/empty taskId");

            Check(WaitForState(dirTm, "d1-a", "failed", 8000), "103-1: d1-a fails");
            Check(WaitForState(dirTm, "d1-b", "succeeded", 8000), "103-1: d1-b succeeds");

            // 2) Retry does not create a new direction.
            const size_t dirCountBeforeRetry = dirTm.DirectionAll().size();
            const nlohmann::json ret = parse(dirTm.TaskQueueRetry("d1-a", true, false, dErr));
            Check(ret.value("ok", false), "103-1: retry d1-a succeeds");
            Check(dirTm.DirectionAll().size() == dirCountBeforeRetry,
                  "103-1: retry does not create a new direction");
            Check(WaitForState(dirTm, "d1-a", "failed", 8000), "103-1: retried d1-a fails");

            // 3) Supersede keeps the new job in the same direction.
            const nlohmann::json sup = parse(dirTm.TaskQueueSupersede(
                "d1-a", "fix cmd", "d1-a2", R"({"command":"cmd /c echo fixed"})", "", dErr));
            Check(sup.value("ok", false) && sup.value("direction_id", std::string()) == dir1,
                  "103-1: supersede keeps original direction_id");
            Check(WaitForState(dirTm, "d1-a2", "succeeded", 8000), "103-1: d1-a2 succeeds");

            // 4) Purge moves job id and final state into direction's removedJobs.
            const nlohmann::json pur = parse(dirTm.TaskQueuePurge("q103-1", R"(["succeeded","failed"])", dErr));
            Check(pur.value("ok", false) && pur.value("purged", 0) == 3,
                  "103-1: purged all 3 finished jobs");
            Check(dirTm.DirectionGet(dir1, dirRec1) &&
                      dirRec1.contains("removedJobs") &&
                      dirRec1["removedJobs"].size() == 3,
                  "103-1: direction removedJobs records purged jobs");

            // 5) Add with --task sets taskId on direction and writes direction_started to task log.
            const nlohmann::json tRes = parse(dirTm.TaskCreate("103-1 task", "intent", "", "{}", dErr, kFallbackParams));
            const std::string tId = tRes.value("id", std::string());
            const nlohmann::json add2 = parse(dirTm.TaskQueueAdd(
                "q103-1",
                R"([{"id":"d2-a","command":"cmd /c echo t","summary":"tasked job","timeoutSec":30}])",
                1, "", dErr, "", tId));
            const std::string dir2 = add2.value("direction_id", std::string());
            Check(add2.value("ok", false) && dir2 == "dir_2", "103-1: second direction gets dir_2");
            nlohmann::json dirRec2;
            Check(dirTm.DirectionGet(dir2, dirRec2) && dirRec2.value("taskId", std::string()) == tId,
                  "103-1: direction records taskId");
            const nlohmann::json tShow = parse(dirTm.TaskShow(tId, 20, dErr));
            bool foundDirStarted = false;
            if (tShow.contains("log") && tShow["log"].is_array()) {
                for (const auto& entry : tShow["log"]) {
                    if (entry.value("kind", std::string()) == "direction_started" &&
                        entry.value("directionId", std::string()) == dir2 &&
                        entry.value("title", std::string()) == "tasked job") {
                        foundDirStarted = true;
                        break;
                    }
                }
            }
            Check(foundDirStarted, "103-1: task log records direction_started");
            WaitForState(dirTm, "d2-a", "succeeded", 8000);

            // 6) Legacy pre-0.10 queue file without direction_id can be read cleanly.
            WriteFileAtomicWide(
                TaskQueueManager::GetTaskQueueFileWide("legacy-q"),
                "{\r\n  \"name\": \"legacy-q\",\r\n  \"concurrency\": 1,\r\n  \"jobs\": [\r\n"
                "    {\"id\":\"leg-1\",\"summary\":\"legacy\",\"command\":\"cmd /c echo ok\","
                "\"state\":\"succeeded\",\"timeout_sec\":30,\"max_attempts\":1}\r\n  ]\r\n}\r\n");

            dirPm.SetProcessFinishedCallback(nullptr);
            dirTm.ShutdownTaskQueueManager();
            dirTm.SetProcessManager(nullptr);
        }

        // Reload from disk: direction records and legacy queue load cleanly.
        {
            TaskQueueManager reloadTm;
            std::string rErr;
            nlohmann::json dirRec1;
            Check(reloadTm.DirectionGet("dir_1", dirRec1) && dirRec1["removedJobs"].size() == 3,
                  "103-1: direction record persists across restart");
            const nlohmann::json leg = parse(reloadTm.TaskQueueGet("leg-1", false, 0, rErr));
            Check(leg.value("ok", false) && !leg["job"].contains("direction_id"),
                  "103-1: pre-0.10 job without direction_id loads cleanly");
            reloadTm.ShutdownTaskQueueManager();
        }
        SetDataDirectoryOverride(dir);
    }

    // 103-2: direction state, close/reopen, direction-unit task state, purge.
    {
        auto parse = [](const std::string& s) {
            return nlohmann::json::parse(s, nullptr, false);
        };
        const std::wstring dirDataDir = PathJoinWide(dir, L"dir_103_2");
        std::filesystem::remove_all(dirDataDir);
        std::filesystem::create_directories(dirDataDir);
        SetDataDirectoryOverride(dirDataDir);

        {
            ProcessManager dPm;
            TaskQueueManager dTm;
            dTm.SetProcessManager(&dPm);
            dPm.SetProcessFinishedCallback([&](int pid, int code, const std::string& endKind) {
                dTm.OnProcessFinished(pid, code, endKind);
            });
            std::string err;

            const nlohmann::json tc = parse(dTm.TaskCreate("103-2 task", "test directions", "", "{}", err, kFallbackParams));
            const std::string taskId = tc.value("id", std::string());
            Check(tc.value("ok", false), "103-2: task created");

            // 1) Active direction cannot be closed; once finished it can be closed and reopened.
            const std::wstring slowCmd = PathJoinWide(dirDataDir, L"slow_fail.cmd");
            WriteFileAtomicWide(slowCmd, "@echo off\r\nping -n 2 127.0.0.1 >nul\r\nexit /b 1\r\n");
            const nlohmann::json addSlow = parse(dTm.TaskQueueAdd(
                "q103-2",
                nlohmann::json::array({{
                    {"id", "slow-1"},
                    {"command", "cmd /c \"" + WideToUtf8(slowCmd) + "\""},
                    {"summary", "slow fail"},
                    {"timeoutSec", 30},
                    {"maxAttempts", 1},
                }}).dump(),
                1, "", err, "", taskId));
            const std::string dirSlow = addSlow.value("direction_id", std::string());
            Check(addSlow.value("ok", false) && !dirSlow.empty(), "103-2: slow direction added");
            Check(dTm.DirectionState(dirSlow).value("state", std::string()) == "running",
                  "103-2: active direction state is running");
            Check(!parse(dTm.DirectionClose(dirSlow, "ignored", "too early", err)).value("ok", true),
                  "103-2: cannot close direction with active job");

            Check(WaitForState(dTm, "slow-1", "failed", 8000), "103-2: slow-1 fails");
            Check(dTm.DirectionState(dirSlow).value("state", std::string()) == "failed",
                  "103-2: failed direction state is failed");

            // 2) Add a second succeeding direction to the same task.
            const nlohmann::json addOk = parse(dTm.TaskQueueAdd(
                "q103-2",
                R"([{"id":"ok-1","command":"cmd /c echo ok","summary":"ok job","timeoutSec":30,"maxAttempts":1}])",
                1, "", err, "", taskId));
            const std::string dirOk = addOk.value("direction_id", std::string());
            Check(WaitForState(dTm, "ok-1", "succeeded", 8000), "103-2: ok-1 succeeds");
            Check(dTm.DirectionState(dirOk).value("state", std::string()) == "succeeded",
                  "103-2: succeeded direction state is succeeded");

            // The newer succeeded direction wins over the older failure.
            Check(dTm.TaskState(taskId).value("state", std::string()) == "succeeded",
                  "103-2: task state follows the newest direction, not an older failure");

            // 3) Close dirSlow -> task state becomes succeeded with closedDirections=1.
            const nlohmann::json cl = parse(dTm.DirectionClose(dirSlow, "ignored", "not needed", err));
            Check(cl.value("ok", false) && cl.value("state", std::string()) == "closed" &&
                      cl.value("result", std::string()) == "ignored",
                  "103-2: direction close succeeds with ignored");
            Check(dTm.DirectionState(dirSlow).value("state", std::string()) == "closed",
                  "103-2: closed direction state is closed");
            const nlohmann::json tsClosed = dTm.TaskState(taskId);
            Check(tsClosed.value("state", std::string()) == "succeeded" &&
                      tsClosed.value("closedDirections", 0) == 1,
                  "103-2: closed direction is excluded from task state and counted in closedDirections");

            // TaskShow lists directions and task log has direction_finished & direction_closed.
            const nlohmann::json showTask = parse(dTm.TaskShow(taskId, 50, err));
            Check(showTask.contains("directions") && showTask["directions"].is_array() &&
                      showTask["directions"].size() == 2,
                  "103-2: TaskShow includes directions list");
            bool hasFinishedLog = false, hasClosedLog = false;
            for (const auto& entry : showTask["log"]) {
                if (entry.value("kind", std::string()) == "direction_finished") hasFinishedLog = true;
                if (entry.value("kind", std::string()) == "direction_closed") hasClosedLog = true;
            }
            Check(hasFinishedLog && hasClosedLog,
                  "103-2: task log records direction_finished and direction_closed");

            // 4) Reopen dirSlow -> task state returns to failed and direction_reopened is logged.
            const nlohmann::json ro = parse(dTm.DirectionReopen(dirSlow, "recheck", err));
            Check(ro.value("ok", false) && ro.value("state", std::string()) == "failed",
                  "103-2: direction reopen restores failed state");
            Check(dTm.TaskState(taskId).value("state", std::string()) == "succeeded",
                  "103-2: reopened older failure does not drag the task down");
            const nlohmann::json showAfterReopen = parse(dTm.TaskShow(taskId, 50, err));
            bool hasReopenedLog = false;
            for (const auto& entry : showAfterReopen["log"]) {
                if (entry.value("kind", std::string()) == "direction_reopened") hasReopenedLog = true;
            }
            Check(hasReopenedLog, "103-2: task log records direction_reopened");

            // 5) Cancelled job -> direction state is cancelled.
            const nlohmann::json addCan = parse(dTm.TaskQueueAdd(
                "q103-2",
                R"([{"id":"can-1","command":"cmd /c echo hi","summary":"cancel me","timeoutSec":30,"paused":true}])",
                1, "", err));
            const std::string dirCan = addCan.value("direction_id", std::string());
            Check(parse(dTm.TaskQueueCancel("can-1", err)).value("ok", false), "103-2: can-1 cancelled");
            Check(dTm.DirectionState(dirCan).value("state", std::string()) == "cancelled",
                  "103-2: cancelled direction state is cancelled");

            // 6) DirectionShow & DirectionList filters.
            const nlohmann::json dShow = parse(dTm.DirectionShow(dirSlow, err));
            Check(dShow.value("ok", false) && dShow["jobs"].size() == 1 &&
                      dShow["status"].value("state", std::string()) == "failed",
                  "103-2: DirectionShow returns record, status, and jobs");
            const nlohmann::json dListTask = parse(dTm.DirectionList(taskId, "failed", 10, err));
            Check(dListTask.value("ok", false) && dListTask["directions"].size() == 1 &&
                      dListTask["directions"][0].value("id", std::string()) == dirSlow,
                  "103-2: DirectionList filters by taskId and state");

            // 6b) Progress wins over older failures; a planned recovery card shows as open.
            const std::wstring runCmd = PathJoinWide(dirDataDir, L"run_ok.cmd");
            WriteFileAtomicWide(runCmd, "@echo off\r\nping -n 2 127.0.0.1 >nul\r\nexit /b 0\r\n");
            const nlohmann::json addRun = parse(dTm.TaskQueueAdd(
                "q103-2",
                nlohmann::json::array({{
                    {"id", "run-1"},
                    {"command", "cmd /c \"" + WideToUtf8(runCmd) + "\""},
                    {"summary", "slow ok"},
                    {"timeoutSec", 30},
                    {"maxAttempts", 1},
                }}).dump(),
                1, "", err, "", taskId));
            Check(addRun.value("ok", false), "103-2: later direction added");
            Check(dTm.TaskState(taskId).value("state", std::string()) == "running",
                  "103-2: task is running while the newer direction progresses");
            Check(WaitForState(dTm, "run-1", "succeeded", 8000), "103-2: run-1 succeeds");
            Check(dTm.TaskState(taskId).value("state", std::string()) == "succeeded",
                  "103-2: task succeeds once the newest direction succeeds");

            const nlohmann::json recovery = parse(dTm.CardAdd(
                taskId, "103-2-r", "Recovery card", "body", {}, "", kFallbackParams, "{}", err));
            Check(recovery.value("ok", false), "103-2: planned recovery card added");
            Check(dTm.TaskState(taskId).value("state", std::string()) == "open",
                  "103-2: task is open while the recovery card is planned");

            // 7) Implicit direction job:<id> for pre-0.10 job without direction_id.
            WriteFileAtomicWide(
                TaskQueueManager::GetTaskQueueFileWide("legacy-103-2"),
                "{\r\n  \"name\": \"legacy-103-2\",\r\n  \"concurrency\": 1,\r\n  \"jobs\": [\r\n"
                "    {\"id\":\"leg-2\",\"summary\":\"legacy 2\",\"command\":\"cmd /c echo ok\","
                "\"state\":\"succeeded\",\"timeout_sec\":30,\"max_attempts\":1}\r\n  ]\r\n}\r\n");

            // 8) DirectionPurgeOlderThan removes closed direction and completed implicit-task direction.
            Check(parse(dTm.DirectionClose(dirSlow, "failed", "done", err)).value("ok", false),
                  "103-2: close dirSlow for purge");
            Sleep(2100);
            const nlohmann::json pur = parse(dTm.DirectionPurgeOlderThan(1, err));
            Check(pur.value("ok", false) && pur.value("purged", 0) >= 2,
                  "103-2: DirectionPurgeOlderThan removes closed and completed implicit-task directions");
            Check(!parse(dTm.DirectionShow(dirSlow, err)).value("ok", true),
                  "103-2: purged closed direction is gone");
            Check(parse(dTm.DirectionShow(dirOk, err)).value("ok", false),
                  "103-2: open task's unclosed direction is kept by purge");

            dPm.SetProcessFinishedCallback(nullptr);
            dTm.ShutdownTaskQueueManager();
            dTm.SetProcessManager(nullptr);
        }

        // Reload to test implicit job:<id> DirectionState & DirectionShow.
        {
            TaskQueueManager reloadTm;
            std::string rErr;
            Check(reloadTm.DirectionState("job:leg-2").value("state", std::string()) == "succeeded",
                  "103-2: implicit direction job:<id> computes state");
            const nlohmann::json impShow = parse(reloadTm.DirectionShow("job:leg-2", rErr));
            Check(impShow.value("ok", false) && impShow["direction"].value("implicit", false),
                  "103-2: implicit direction job:<id> works with DirectionShow");
            reloadTm.ShutdownTaskQueueManager();
        }
        SetDataDirectoryOverride(dir);
    }

    // 104-1: planned card directions, CRUD, validations, task state, and persistence.
    {
        auto parse = [](const std::string& s) {
            return nlohmann::json::parse(s, nullptr, false);
        };
        const std::wstring cardDataDir = PathJoinWide(dir, L"dir_104_1");
        std::filesystem::remove_all(cardDataDir);
        std::filesystem::create_directories(cardDataDir);
        SetDataDirectoryOverride(cardDataDir);

        std::string taskA;
        std::string taskB;
        std::string dir102_2;
        std::string dir102_10;
        {
            ProcessManager cPm;
            TaskQueueManager cTm;
            cTm.SetProcessManager(&cPm);
            cPm.SetProcessFinishedCallback([&](int pid, int code, const std::string& endKind) {
                cTm.OnProcessFinished(pid, code, endKind);
            });
            std::string err;

            const nlohmann::json tA = parse(cTm.TaskCreate("104-1 task A", "card store", "", "{}", err, kFallbackParams));
            const nlohmann::json tB = parse(cTm.TaskCreate("104-1 task B", "ambiguous num", "", "{}", err, kFallbackParams));
            taskA = tA.value("id", std::string());
            taskB = tB.value("id", std::string());
            Check(!taskA.empty() && !taskB.empty(), "104-1: tasks created");

            // 1) Add cards out of order: 102-10, 102-2, 102-3 (with after 102-2).
            const nlohmann::json c10 = parse(cTm.CardAdd(
                taskA, "102-10", "Tenth card", "## Body 10\n", {}, "",
                R"({"build":"cmake --build build","escalateFallback":{"afterSec":300}})", "{}", err));
            Check(c10.value("ok", false) && c10.value("state", std::string()) == "planned",
                  "104-1: CardAdd 102-10 succeeds as planned");
            dir102_10 = c10.value("directionId", std::string());

            const nlohmann::json c2 = parse(cTm.CardAdd(
                taskA, "102-2", "Second card", "## Body 2\n", {}, "card", kFallbackParams, "{}", err));
            Check(c2.value("ok", false), "104-1: CardAdd 102-2 succeeds");
            dir102_2 = c2.value("directionId", std::string());

            const nlohmann::json c3 = parse(cTm.CardAdd(
                taskA, "102-3", "Third card", "## Body 3\n", {"102-2"}, "", kFallbackParams, "{}", err));
            Check(c3.value("ok", false), "104-1: CardAdd 102-3 with after 102-2 succeeds");

            // 2) CardList: sorted naturally (102-2, 102-3, 102-10), omits body, shows waitingFor.
            const nlohmann::json list1 = parse(cTm.CardList(taskA, err));
            Check(list1.value("ok", false) && list1["cards"].size() == 3,
                  "104-1: CardList returns 3 cards");
            Check(list1["cards"][0].value("number", std::string()) == "102-2" &&
                      list1["cards"][1].value("number", std::string()) == "102-3" &&
                      list1["cards"][2].value("number", std::string()) == "102-10",
                  "104-1: CardList sorts naturally by card number");
            Check(!list1["cards"][0].contains("body") && !list1["cards"][1].contains("body"),
                  "104-1: CardList omits card body");
            Check(list1["cards"][1]["waitingFor"].size() == 1 &&
                      list1["cards"][1]["waitingFor"][0] == "102-2" &&
                      !list1["cards"][1].value("ready", true),
                  "104-1: 102-3 is waitingFor 102-2");
            Check(list1["cards"][0]["waitingFor"].empty() && list1["cards"][0].value("ready", false),
                  "104-1: 102-2 is ready");

            // DirectionList also omits body.
            const nlohmann::json dList = parse(cTm.DirectionList(taskA, "", 0, err));
            Check(dList.value("ok", false) && dList["directions"].size() == 3,
                  "104-1: DirectionList includes planned card directions");
            for (const auto& d : dList["directions"]) {
                Check(!d.contains("card") || !d["card"].contains("body"),
                      "104-1: DirectionList omits card.body");
            }

            // 3) CardShow: by number (unique across tasks), by directionId, and ambiguity error.
            const nlohmann::json showByNum = parse(cTm.CardShow("102-10", "", err));
            Check(showByNum.value("ok", false) &&
                      showByNum["card"].value("body", std::string()) == "## Body 10\n" &&
                      showByNum["card"]["params"].value("build", std::string()) == "cmake --build build",
                  "104-1: CardShow without --task succeeds when unique and includes body");
            const nlohmann::json showByDir = parse(cTm.CardShow(dir102_2, "", err));
            Check(showByDir.value("ok", false) &&
                      showByDir["card"].value("number", std::string()) == "102-2",
                  "104-1: CardShow works by directionId");

            Check(parse(cTm.CardAdd(taskB, "102-3", "Other 102-3", "body", {}, "", kFallbackParams, "{}", err)).value("ok", false),
                  "104-1: same number allowed in different task");

            // 20261208: card format check sends back cards without an escalate or with a bad escalateFallback.
            {
                const nlohmann::json noEsc = parse(cTm.CardAdd(taskB, "FMT-1", "No escalate", "body", {}, "test-suite", "{}", "{}", err));
                Check(!noEsc.value("ok", true) && noEsc.value("error", std::string()).find("escalate") != std::string::npos,
                      "20261208: card whose template has no escalate is sent back: " + noEsc.dump());
                const nlohmann::json unknownTmpl = parse(cTm.CardAdd(taskB, "FMT-2", "Bad template", "body", {}, "nope", "{}", "{}", err));
                Check(!unknownTmpl.value("ok", true), "20261208: unknown card template is sent back");
                const nlohmann::json badFb = parse(cTm.CardAdd(taskB, "FMT-3", "Bad fallback", "body", {}, "",
                                                               R"({"escalateFallback":{"engine":"claude"}})", "{}", err));
                Check(!badFb.value("ok", true) && badFb.value("error", std::string()).find("afterSec") != std::string::npos,
                      "20261208: escalateFallback without afterSec is sent back: " + badFb.dump());
                const nlohmann::json goodFb = parse(cTm.CardAdd(taskB, "FMT-4", "Good fallback", "body", {}, "",
                                                                R"({"escalateFallback":{"afterSec":300,"engine":"claude","model":"sonnet"}})", "{}", err));
                Check(goodFb.value("ok", false), "20261208: valid escalateFallback is accepted: " + goodFb.dump());
                const nlohmann::json ambiguous = parse(cTm.CardAdd(
                    taskB, "FMT-5", "No LLM destination", "body", {}, "", "{}", "{}", err));
                Check(ambiguous.value("ok", false),
                      "20261208: card without escalateFallback inherits the task's: " + ambiguous.dump());
                std::string de;
                Check(!ValidateCardEscalateDestination("", nlohmann::json::object(), de) &&
                          de.find("no LLM destination") != std::string::npos,
                      "20261208: destination check reports an ambiguous LLM escalate: " + de);
                const nlohmann::json humanNode = {
                    {"type", "escalate"}, {"id", "human"}, {"responder", "user"}};
                Check(BtFindAmbiguousEscalate(humanNode) == nullptr,
                      "20261208: responder=user escalate is accepted with no fallback");
                std::string te;
                const nlohmann::json badDefaults = parse(cTm.TaskCreate("bad defaults", "", "", "", te,
                                                                        R"({"escalateFallback":{"afterSec":0}})"));
                Check(!badDefaults.value("ok", true), "20261208: cardDefaults with bad escalateFallback is rejected");
                const nlohmann::json goodDefaults = parse(cTm.TaskCreate("good defaults", "", "", "", te,
                                                                         kFallbackParams));
                Check(goodDefaults.value("ok", false), "20261208: cardDefaults with valid escalateFallback is accepted");
                const std::string goodTask = goodDefaults.value("id", std::string());
                const nlohmann::json fromDefaults = parse(cTm.CardAdd(
                    goodTask, "CD-1", "Defaults card", "body", {}, "", "{}", "{}", err));
                Check(fromDefaults.value("ok", false),
                      "20261208: cardDefaults supply the LLM destination for a card with no params: " +
                          fromDefaults.dump());
                const nlohmann::json noDefaults = parse(cTm.TaskCreate("no defaults", "", "", "", te));
                const nlohmann::json noFallbackCard = parse(cTm.CardAdd(
                    noDefaults.value("id", std::string()), "ND-1", "No fallback", "body", {}, "",
                    kFallbackParams, "{}", err));
                Check(!noFallbackCard.value("ok", true),
                      "20261208: a task without cardDefaults.escalateFallback sends the card back even if the card has one: " +
                          noDefaults.dump() + " / " + noFallbackCard.dump());
            }
            Check(!parse(cTm.CardShow("102-3", "", err)).value("ok", true),
                  "104-1: CardShow without --task fails when number exists in multiple tasks");
            Check(parse(cTm.CardShow("102-3", taskA, err)).value("ok", false),
                  "104-1: CardShow with --task resolves ambiguity");

            // 4) Validations: duplicate number, unknown after, self-dep, cycle, closed task.
            Check(!parse(cTm.CardAdd(taskA, "102-2", "Dup", "b", {}, "", kFallbackParams, "{}", err)).value("ok", true),
                   "104-1: duplicate card number in same task rejected");
            Check(!parse(cTm.CardAdd(taskA, "102-4", "Missing dep", "b", {"102-99"}, "", kFallbackParams, "{}", err)).value("ok", true),
                   "104-1: unknown after number rejected");
            Check(!parse(cTm.CardAdd(taskA, "102-4", "Self dep", "b", {"102-4"}, "", kFallbackParams, "{}", err)).value("ok", true),
                   "104-1: self dependency rejected");

            // Edit 102-2 to depend on 102-3 -> cycle (102-2 -> 102-3 -> 102-2).
            Check(!parse(cTm.CardEdit(taskA, "102-2", false, "", false, "", true, {"102-3"},
                                      false, "", false, "", "", err)).value("ok", true),
                  "104-1: dependency cycle rejected on edit");

            // 5) CardEdit while planned succeeds.
            const nlohmann::json ed = parse(cTm.CardEdit(
                taskA, "102-10", true, "Tenth edited", true, "## Updated 10\n", true, {"102-3"},
                false, "", true, R"({"test":"ctest","escalateFallback":{"afterSec":300}})", "", err));
            Check(ed.value("ok", false), "104-1: CardEdit while planned succeeds");
            const nlohmann::json showEd = parse(cTm.CardShow("102-10", taskA, err));
            Check(showEd["card"].value("title", std::string()) == "Tenth edited" &&
                      showEd["card"].value("body", std::string()) == "## Updated 10\n" &&
                      showEd["card"]["params"].value("test", std::string()) == "ctest",
                  "104-1: CardEdit updates title, body, params");

            // 6) Task with planned cards + a succeeded job stays open (never succeeded).
            const nlohmann::json addOk = parse(cTm.TaskQueueAdd(
                "q104-1",
                R"([{"id":"j104-ok","command":"cmd /c echo ok","summary":"ok","timeoutSec":30,"maxAttempts":1}])",
                1, "", err, "", taskA));
            Check(addOk.value("ok", false) && WaitForState(cTm, "j104-ok", "succeeded", 8000),
                  "104-1: helper job succeeds");
            Check(cTm.TaskState(taskA).value("state", std::string()) == "open",
                  "104-1: task with remaining planned cards stays open");

            // 7) Close 102-2 as ignored -> does NOT satisfy 102-3's dependency; edit/remove fail when closed.
            Check(parse(cTm.DirectionClose(dir102_2, "ignored", "skip", err)).value("ok", false),
                  "104-1: close card direction as ignored");
            Check(!parse(cTm.CardEdit(taskA, "102-2", true, "No", false, "", false, {},
                                      false, "", false, "", "", err)).value("ok", true),
                  "104-1: CardEdit fails when card is not planned");
            Check(!parse(cTm.CardRemove(taskA, "102-2", "", err)).value("ok", true),
                  "104-1: CardRemove fails when card is not planned");
            const nlohmann::json listAfterIgn = parse(cTm.CardList(taskA, err));
            Check(listAfterIgn["cards"][1]["waitingFor"].size() == 1,
                  "104-1: closed(ignored) does not satisfy after dependency");

            // Reopen 102-2 and close as succeeded -> satisfies 102-3's dependency!
            Check(parse(cTm.DirectionReopen(dir102_2, "recheck", err)).value("ok", false),
                  "104-1: reopen 102-2");
            Check(parse(cTm.DirectionClose(dir102_2, "succeeded", "done", err)).value("ok", false),
                  "104-1: close 102-2 as succeeded");
            const nlohmann::json listAfterSuc = parse(cTm.CardList(taskA, err));
            Check(listAfterSuc["cards"][1]["waitingFor"].empty() &&
                      listAfterSuc["cards"][1].value("ready", false),
                  "104-1: closed(succeeded) satisfies after dependency");
            Check(parse(cTm.CardAdd(taskA, "102-4", "Planned dep card", "b", {"102-2"}, "", kFallbackParams, "{}", err, false)).value("ok", false),
                  "104-1: CardAdd 102-4 with --after-planned succeeds");
            const std::vector<std::string> autoReady = cTm.GetAutoRunReadyCards(taskA);
            Check(autoReady.size() == 1 && autoReady[0] == "102-3",
                  "104-1: GetAutoRunReadyCards returns 102-3 (--after) and omits 102-4 (--after-planned)");
            Check(parse(cTm.CardRemove(taskA, "102-4", "", err)).value("ok", false),
                  "104-1: cleanup 102-4");

            // 8) CardRemove on planned card + closed task rejection.
            Check(parse(cTm.CardAdd(taskA, "102-9", "Temp card", "tmp", {}, "", kFallbackParams, "{}", err)).value("ok", false),
                  "104-1: add temp card");
            Check(parse(cTm.CardRemove(taskA, "102-9", "", err)).value("ok", false),
                  "104-1: CardRemove on planned card succeeds");
            Check(!parse(cTm.CardShow("102-9", taskA, err)).value("ok", true),
                  "104-1: removed card is gone");

            // Task log has card_added, card_edited, card_removed.
            const nlohmann::json tShow = parse(cTm.TaskShow(taskA, 50, err));
            bool hasAdded = false, hasEdited = false, hasRemoved = false;
            bool addedAfter = false, editedAfter = false;
            for (const auto& entry : tShow["log"]) {
                const std::string k = entry.value("kind", std::string());
                if (k == "card_added") {
                    hasAdded = true;
                    if (entry.value("cardNumber", std::string()) == "102-3" &&
                        entry.contains("after") && entry["after"].size() == 1 &&
                        entry["after"][0] == "102-2") {
                        addedAfter = true;
                    }
                }
                if (k == "card_edited") {
                    hasEdited = true;
                    if (entry.value("cardNumber", std::string()) == "102-10" &&
                        entry.contains("after") && entry["after"].size() == 1 &&
                        entry["after"][0] == "102-3") {
                        editedAfter = true;
                    }
                }
                if (k == "card_removed") hasRemoved = true;
            }
            Check(hasAdded && hasEdited && hasRemoved,
                  "104-1: task log records card_added, card_edited, card_removed");
            Check(addedAfter, "104-1: card_added log records after dependencies");
            Check(editedAfter, "104-1: card_edited log records after dependencies");

            // Closed task rejects CardAdd.
            Check(parse(cTm.TaskClose(taskB, "succeeded", "done", err)).value("ok", false),
                  "104-1: close taskB");
            Check(!parse(cTm.CardAdd(taskB, "102-4", "After close", "b", {}, "", kFallbackParams, "{}", err)).value("ok", true),
                  "104-1: CardAdd on closed task rejected");

            cPm.SetProcessFinishedCallback(nullptr);
            cTm.ShutdownTaskQueueManager();
            cTm.SetProcessManager(nullptr);
        }

        // 9) Reload from disk: planned cards persist.
        {
            TaskQueueManager reloadTm;
            std::string rErr;
            const nlohmann::json reloadedList = parse(reloadTm.CardList(taskA, rErr));
            Check(reloadedList.value("ok", false) && reloadedList["cards"].size() == 3,
                  "104-1: cards persist across restart");
            const nlohmann::json reloadedShow = parse(reloadTm.CardShow("102-10", taskA, rErr));
            Check(reloadedShow.value("ok", false) &&
                      reloadedShow["card"].value("body", std::string()) == "## Updated 10\n",
                  "104-1: card body persists across restart");
            Check(reloadTm.TaskState(taskA).value("state", std::string()) == "open",
                  "104-1: task with planned cards remains open after restart");
            reloadTm.ShutdownTaskQueueManager();
        }
        SetDataDirectoryOverride(dir);
    }

    // External edits to card/direction records are picked up while the core keeps running.
    {
        auto parse = [](const std::string& s) {
            return nlohmann::json::parse(s, nullptr, false);
        };
        const std::wstring extDir = PathJoinWide(dir, L"dir_external_reload");
        std::filesystem::remove_all(extDir);
        std::filesystem::create_directories(extDir);
        SetDataDirectoryOverride(extDir);
        {
            TaskQueueManager tm;
            std::string err;
            const nlohmann::json task = parse(tm.TaskCreate("External reload task", "external card edits", "", "{}", err, kFallbackParams));
            const std::string taskId = task.value("id", std::string());
            const nlohmann::json added = parse(tm.CardAdd(
                taskId, "1-1", "Original card title", "original body", {}, "", kFallbackParams, "{}", err));
            const std::string dirId = added.value("directionId", std::string());
            Check(added.value("ok", false) && !dirId.empty(), "external reload: card added");

            const nlohmann::json list0 = parse(tm.DirectionList("", "", 0, err));
            const int64_t version0 = list0.value("version", int64_t(0));
            const uint64_t rev0 = tm.GetCurrentRev();
            const std::wstring dirPath = PathJoinWide(
                PathJoinWide(GetEffectiveDataDirectoryWide(), L"directions"), Utf8ToWide(dirId + ".json"));
            nlohmann::json rec = parse(ReadFileUtf8Wide(dirPath));
            rec["title"] = "Externally reviewed title";
            rec["card"]["title"] = "Externally reviewed card title";
            rec["card"]["body"] = "rewritten by a reviewer outside the core";
            WriteFileAtomicWide(dirPath, rec.dump(2) + "\n");

            const nlohmann::json show = parse(tm.CardShow("1-1", taskId, err));
            Check(show.value("ok", false) &&
                      show["card"].value("title", std::string()) == "Externally reviewed card title" &&
                      show["card"].value("body", std::string()) == "rewritten by a reviewer outside the core",
                  "external reload: card show reads an edited file without a restart");
            const nlohmann::json showDir = parse(tm.DirectionShow(dirId, err));
            Check(showDir.value("ok", false) &&
                      showDir["direction"].value("title", std::string()) == "Externally reviewed title",
                  "external reload: direction show reads an edited file without a restart");

            const nlohmann::json list1 = parse(tm.DirectionList("", "", 0, err, version0));
            bool listHasNewTitle = false;
            for (const auto& d : list1.value("directions", nlohmann::json::array())) {
                if (d.value("id", std::string()) == dirId &&
                    d.value("title", std::string()) == "Externally reviewed title") listHasNewTitle = true;
            }
            Check(!list1.value("unchanged", false) &&
                      list1.value("version", int64_t(0)) > version0 && listHasNewTitle,
                  "external reload: direction_list notices the external edit");

            const nlohmann::json changes = parse(tm.TaskQueueChanges(rev0, false, err));
            bool changesHasDir = false;
            for (const auto& d : changes.value("directions", nlohmann::json::array())) {
                if (d.value("id", std::string()) == dirId &&
                    d.value("title", std::string()) == "Externally reviewed title" &&
                    d.value("rev", uint64_t(0)) > rev0) {
                    changesHasDir = true;
                }
            }
            Check(changesHasDir, "external reload: taskqueue_changes includes the edited direction with a fresh rev");

            // A broken write keeps the last good record and retries on the next read.
            WriteFileAtomicWide(dirPath, "{ not valid json");
            nlohmann::json kept;
            Check(tm.DirectionGet(dirId, kept) &&
                      kept["card"].value("body", std::string()) == "rewritten by a reviewer outside the core",
                  "external reload: invalid JSON does not drop the last good record");
            rec["card"]["body"] = "fixed after the broken write";
            WriteFileAtomicWide(dirPath, rec.dump(2) + "\n");
            const nlohmann::json showFixed = parse(tm.CardShow("1-1", taskId, err));
            Check(showFixed.value("ok", false) &&
                      showFixed["card"].value("body", std::string()) == "fixed after the broken write",
                  "external reload: the next valid write is picked up");

            // A direction file created or deleted outside the core is reflected too.
            nlohmann::json extra = rec;
            extra["id"] = "dir_900";
            extra["title"] = "Added by another tool";
            extra["card"]["number"] = "9-9";
            extra["card"]["title"] = "Added by another tool";
            extra["card"]["body"] = "body from an external file";
            const std::wstring extraPath = PathJoinWide(
                PathJoinWide(GetEffectiveDataDirectoryWide(), L"directions"), L"dir_900.json");
            WriteFileAtomicWide(extraPath, extra.dump(2) + "\n");
            const nlohmann::json showAdded = parse(tm.CardShow("9-9", taskId, err));
            Check(showAdded.value("ok", false) &&
                      showAdded["card"].value("body", std::string()) == "body from an external file",
                  "external reload: a direction file added outside the core appears");
            std::filesystem::remove(std::filesystem::path(extraPath));
            const nlohmann::json showGone = parse(tm.CardShow("9-9", taskId, err));
            Check(!showGone.value("ok", true),
                  "external reload: a direction file deleted outside the core disappears");

            // Task records edited/add/deleted outside the core are reloaded too.
            const std::wstring tasksDir = PathJoinWide(GetEffectiveDataDirectoryWide(), L"tasks");
            const std::wstring taskPath = PathJoinWide(tasksDir, Utf8ToWide(taskId + ".json"));
            nlohmann::json taskRec = parse(ReadFileUtf8Wide(taskPath));
            const int64_t taskVersion0 = parse(tm.TaskList("", 0, err)).value("version", int64_t(0));
            const uint64_t taskRev0 = tm.GetCurrentRev();
            taskRec["title"] = "Externally reviewed task title";
            taskRec["intent"] = "edited by a reviewer outside the core";
            WriteFileAtomicWide(taskPath, taskRec.dump(2) + "\n");

            const nlohmann::json taskShow = parse(tm.TaskShow(taskId, 5, err));
            Check(taskShow.value("ok", false) &&
                      taskShow["task"].value("title", std::string()) == "Externally reviewed task title" &&
                      taskShow["task"].value("intent", std::string()) == "edited by a reviewer outside the core",
                  "external reload: task show reads an edited file without a restart");
            const nlohmann::json taskList = parse(tm.TaskList("", 0, err, taskVersion0));
            bool taskListHasNewTitle = false;
            for (const auto& t : taskList.value("tasks", nlohmann::json::array())) {
                if (t.value("id", std::string()) == taskId &&
                    t.value("title", std::string()) == "Externally reviewed task title") {
                    taskListHasNewTitle = true;
                }
            }
            Check(!taskList.value("unchanged", false) &&
                      taskList.value("version", int64_t(0)) > taskVersion0 && taskListHasNewTitle,
                  "external reload: task_list notices the external edit");
            const nlohmann::json taskChanges = parse(tm.TaskQueueChanges(taskRev0, false, err));
            bool taskChangesHasTask = false;
            for (const auto& t : taskChanges.value("tasks", nlohmann::json::array())) {
                if (t.value("id", std::string()) == taskId &&
                    t.value("title", std::string()) == "Externally reviewed task title" &&
                    t.value("rev", uint64_t(0)) > taskRev0) {
                    taskChangesHasTask = true;
                }
            }
            Check(taskChangesHasTask,
                  "external reload: taskqueue_changes includes the edited task with a fresh rev");

            WriteFileAtomicWide(taskPath, "{ broken task json");
            nlohmann::json keptTask;
            Check(tm.TaskGet(taskId, keptTask) &&
                      keptTask.value("title", std::string()) == "Externally reviewed task title",
                  "external reload: invalid task JSON does not drop the last good record");
            taskRec["title"] = "Task fixed after the broken write";
            WriteFileAtomicWide(taskPath, taskRec.dump(2) + "\n");
            const nlohmann::json taskFixed = parse(tm.TaskShow(taskId, 5, err));
            Check(taskFixed.value("ok", false) &&
                      taskFixed["task"].value("title", std::string()) == "Task fixed after the broken write",
                  "external reload: the next valid task write is picked up");

            nlohmann::json extraTask = taskRec;
            extraTask["id"] = "task_900";
            extraTask["title"] = "Task added by another tool";
            const std::wstring extraTaskPath = PathJoinWide(tasksDir, L"task_900.json");
            WriteFileAtomicWide(extraTaskPath, extraTask.dump(2) + "\n");
            const nlohmann::json addedTaskShow = parse(tm.TaskShow("task_900", 5, err));
            Check(addedTaskShow.value("ok", false) &&
                      addedTaskShow["task"].value("title", std::string()) == "Task added by another tool",
                  "external reload: a task file added outside the core appears");
            std::filesystem::remove(std::filesystem::path(extraTaskPath));
            nlohmann::json goneTask;
            Check(!tm.TaskGet("task_900", goneTask),
                  "external reload: a task file deleted outside the core disappears");

            tm.ShutdownTaskQueueManager();
        }
        SetDataDirectoryOverride(dir);
    }

    // Phase 1A (C-2): repeated list/changes calls must stay fast with 100+ directions while
    // external additions, edits and deletions are still detected immediately on the next call.
    {
        auto parse = [](const std::string& s) {
            return nlohmann::json::parse(s, nullptr, false);
        };
        const std::wstring perfDir = PathJoinWide(dir, L"dir_store_watch_perf");
        std::filesystem::remove_all(perfDir);
        std::filesystem::create_directories(perfDir);
        const std::wstring dirsDir = PathJoinWide(perfDir, L"directions");
        std::filesystem::create_directories(dirsDir);
        const std::wstring tasksDir = PathJoinWide(perfDir, L"tasks");
        std::filesystem::create_directories(tasksDir);
        SetDataDirectoryOverride(perfDir);

        nlohmann::json templateRec;
        std::string taskId;
        {
            TaskQueueManager seed;
            std::string err;
            const nlohmann::json task = parse(seed.TaskCreate(
                "Store watch perf task", "100+ directions", "", "{}", err, kFallbackParams));
            taskId = task.value("id", std::string());
            const nlohmann::json added = parse(seed.CardAdd(
                taskId, "1-1", "Seed card", "seed body", {}, "", kFallbackParams, "{}", err));
            const std::string seedDirId = added.value("directionId", std::string());
            Check(added.value("ok", false) && !seedDirId.empty(), "store watch perf: seed card added");
            templateRec = parse(ReadFileUtf8Wide(
                PathJoinWide(dirsDir, Utf8ToWide(seedDirId + ".json"))));
            seed.ShutdownTaskQueueManager();
        }
        Check(templateRec.is_object(), "store watch perf: seed direction record read");

        const int kExtraDirs = 120;
        for (int i = 0; i < kExtraDirs; ++i) {
            nlohmann::json rec = templateRec;
            const std::string id = "dir_10" + std::to_string(100 + i);
            rec["id"] = id;
            rec["title"] = "Perf direction " + std::to_string(i);
            rec["card"]["number"] = std::to_string(i + 2) + "-1";
            rec["card"]["title"] = "Perf card " + std::to_string(i);
            rec["rev"] = 1;
            WriteFileAtomicWide(PathJoinWide(dirsDir, Utf8ToWide(id + ".json")), rec.dump() + "\n");
        }

        {
            TaskQueueManager tm;
            std::string err;
            const uint64_t t0 = GetNowTickMs();
            for (int i = 0; i < 5; ++i) {
                const nlohmann::json dl = parse(tm.DirectionList("", "", 0, err));
                const nlohmann::json tl = parse(tm.TaskList("", 0, err));
                const nlohmann::json ch = parse(tm.TaskQueueChanges(0, false, err));
                if (!dl.value("ok", false) || !tl.value("ok", false) || !ch.value("ok", false)) break;
            }
            const uint64_t elapsed = GetNowTickMs() - t0;
            Check(elapsed < 4000,
                  "store watch perf: 20 repeated DirectionList/TaskList/TaskQueueChanges calls stay fast (" +
                      std::to_string(elapsed) + "ms)");
            const nlohmann::json dl0 = parse(tm.DirectionList("", "", 0, err));
            Check(dl0.value("directions", nlohmann::json::array()).size() >= 121,
                  "store watch perf: 100+ directions loaded");

            // External add is picked up on the next read/list call.
            const std::string addedId = "dir_19999";
            const std::wstring addedPath = PathJoinWide(dirsDir, L"dir_19999.json");
            nlohmann::json addedRec = templateRec;
            addedRec["id"] = addedId;
            addedRec["title"] = "Externally added perf direction";
            addedRec["card"]["number"] = "999-1";
            addedRec["card"]["title"] = "Externally added perf card";
            WriteFileAtomicWide(addedPath, addedRec.dump() + "\n");
            nlohmann::json addedGet;
            Check(tm.DirectionGet(addedId, addedGet) &&
                      addedGet.value("title", std::string()) == "Externally added perf direction",
                  "store watch perf: external direction add detected on next read");

            // External edit is picked up on the next list call.
            const std::string editId = "dir_10100";
            const std::wstring editPath = PathJoinWide(dirsDir, Utf8ToWide(editId + ".json"));
            nlohmann::json editedRec = parse(ReadFileUtf8Wide(editPath));
            editedRec["title"] = "Externally edited perf direction";
            WriteFileAtomicWide(editPath, editedRec.dump() + "\n");
            bool editedSeen = false;
            const nlohmann::json dl1 = parse(tm.DirectionList("", "", 0, err));
            for (const auto& d : dl1.value("directions", nlohmann::json::array())) {
                if (d.value("id", std::string()) == editId &&
                    d.value("title", std::string()) == "Externally edited perf direction") {
                    editedSeen = true;
                }
            }
            Check(editedSeen, "store watch perf: external direction edit detected on next list call");

            // External delete is picked up on the next list call.
            std::filesystem::remove(std::filesystem::path(addedPath));
            bool deletedGone = true;
            const nlohmann::json dl2 = parse(tm.DirectionList("", "", 0, err));
            for (const auto& d : dl2.value("directions", nlohmann::json::array())) {
                if (d.value("id", std::string()) == addedId) deletedGone = false;
            }
            Check(deletedGone, "store watch perf: external direction delete detected on next list call");

            // The task store watcher detects external edits immediately too.
            const std::wstring taskPath = PathJoinWide(tasksDir, Utf8ToWide(taskId + ".json"));
            nlohmann::json taskRec = parse(ReadFileUtf8Wide(taskPath));
            taskRec["title"] = "Externally edited perf task";
            WriteFileAtomicWide(taskPath, taskRec.dump() + "\n");
            bool taskEditSeen = false;
            const nlohmann::json tl1 = parse(tm.TaskList("", 0, err));
            for (const auto& t : tl1.value("tasks", nlohmann::json::array())) {
                if (t.value("id", std::string()) == taskId &&
                    t.value("title", std::string()) == "Externally edited perf task") {
                    taskEditSeen = true;
                }
            }
            Check(taskEditSeen, "store watch perf: external task edit detected on next task_list call");

            tm.ShutdownTaskQueueManager();
        }
        SetDataDirectoryOverride(dir);
    }

    // 104-3: CardRedo (rescue cards, lineage, dependency resolution, chain limit).
    {
        auto parse = [](const std::string& s) {
            return nlohmann::json::parse(s, nullptr, false);
        };
        const std::wstring cardDir = PathJoinWide(dir, L"dir_104_3");
        std::filesystem::remove_all(cardDir);
        std::filesystem::create_directories(cardDir);
        SetDataDirectoryOverride(cardDir);

        {
            TaskQueueManager rTm;
            std::string err;
            const nlohmann::json t = parse(rTm.TaskCreate("104-3 task", "rescue cards", "", "{}", err, kFallbackParams));
            const std::string taskId = t.value("id", std::string());
            Check(!taskId.empty(), "104-3: task created");

            const nlohmann::json c2 = parse(rTm.CardAdd(
                taskId, "102-2", "Base card", "## Original body\n", {}, "card",
                R"({"build":"cmake --build build","test":"ctest","escalateFallback":{"afterSec":300}})", "{}", err));
            const std::string dir2 = c2.value("directionId", std::string());
            Check(c2.value("ok", false) && !dir2.empty(), "104-3: CardAdd 102-2");

            const nlohmann::json c3 = parse(rTm.CardAdd(
                taskId, "102-3", "Downstream card", "## Downstream\n", {"102-2"}, "", kFallbackParams, "{}", err));
            Check(c3.value("ok", false), "104-3: CardAdd 102-3 after 102-2");

            // Redo while planned must fail.
            Check(!parse(rTm.CardRedo(taskId, "102-2", false, "", false, "", "too early", false, "{}", err))
                       .value("ok", true),
                  "104-3: CardRedo rejects planned card");

            // Close 102-2 as failed, then redo without body/params -> inherits original body & params.
            Check(parse(rTm.DirectionClose(dir2, "failed", "compile error", err)).value("ok", false),
                  "104-3: close 102-2 as failed");
            const nlohmann::json r1 = parse(rTm.CardRedo(
                taskId, "102-2", false, "", false, "", "retry with fix", false, "{}", err));
            Check(r1.value("ok", false) &&
                      r1.value("number", std::string()) == "102-2-r1" &&
                      r1.value("supersedes", std::string()) == dir2 &&
                      r1.value("rescueDepth", 0) == 1 &&
                      r1.value("state", std::string()) == "planned",
                  "104-3: first redo creates 102-2-r1 as planned superseding 102-2");
            const std::string dirR1 = r1.value("directionId", std::string());

            const nlohmann::json showOrig = parse(rTm.CardShow(dir2, taskId, err));
            Check(showOrig.value("ok", false) &&
                      showOrig["direction"].value("supersededBy", std::string()) == dirR1,
                  "104-3: original direction records supersededBy");

            const nlohmann::json showR1 = parse(rTm.CardShow("102-2-r1", taskId, err));
            Check(showR1.value("ok", false) &&
                      showR1["direction"].value("supersedes", std::string()) == dir2 &&
                      showR1["direction"].value("supersedeReason", std::string()) == "retry with fix" &&
                      showR1["card"].value("body", std::string()) == "## Original body\n" &&
                      showR1["card"]["params"].value("build", std::string()) == "cmake --build build",
                  "104-3: rescue card inherits body and params when omitted");

            // Downstream 102-3 is still waiting while 102-2-r1 is planned.
            const nlohmann::json listWaiting = parse(rTm.CardList(taskId, err));
            Check(listWaiting.value("ok", false) && listWaiting["cards"].size() == 2 &&
                      listWaiting["cards"][0].value("number", std::string()) == "102-2-r1" &&
                      listWaiting["cards"][1].value("number", std::string()) == "102-3" &&
                      listWaiting["cards"][1]["waitingFor"].size() == 1 &&
                      !listWaiting["cards"][1].value("ready", true),
                  "104-3: downstream 102-3 waits on rescue card 102-2-r1");

            // Close 102-2-r1 as failed -> second redo (depth 2) with overridden body & params.
            Check(parse(rTm.DirectionClose(dirR1, "failed", "still failing", err)).value("ok", false),
                  "104-3: close 102-2-r1 as failed");
            const nlohmann::json r2 = parse(rTm.CardRedo(
                taskId, "102-2-r1", true, "## Rescue body 2\n", true, R"({"engines":["codex"]})",
                "switch engine", false, "{}", err));
            Check(r2.value("ok", false) &&
                      r2.value("number", std::string()) == "102-2-r2" &&
                      r2.value("supersedes", std::string()) == dirR1 &&
                      r2.value("rescueDepth", 0) == 2,
                  "104-3: second redo creates 102-2-r2 (depth 2)");
            const std::string dirR2 = r2.value("directionId", std::string());

            const nlohmann::json showR2 = parse(rTm.CardShow("102-2-r2", taskId, err));
            Check(showR2.value("ok", false) &&
                      showR2["card"].value("body", std::string()) == "## Rescue body 2\n" &&
                      showR2["card"]["params"].contains("engines"),
                  "104-3: rescue card overrides body and params when provided");

            // Close 102-2-r2 as failed -> 3rd redo exceeds default limit (2) unless force=true.
            Check(parse(rTm.DirectionClose(dirR2, "failed", "third fail", err)).value("ok", false),
                  "104-3: close 102-2-r2 as failed");
            Check(!parse(rTm.CardRedo(taskId, "102-2", false, "", false, "", "over limit", false, "{}", err))
                       .value("ok", true),
                  "104-3: third redo rejected when exceeding default rescue limit (2)");
            const nlohmann::json r3 = parse(rTm.CardRedo(
                taskId, "102-2", false, "", false, "", "forced rescue", true, "{}", err));
            Check(r3.value("ok", false) &&
                      r3.value("number", std::string()) == "102-2-r3" &&
                      r3.value("supersedes", std::string()) == dirR2 &&
                      r3.value("rescueDepth", 0) == 3,
                  "104-3: third redo succeeds with force=true and follows head to 102-2-r3");
            const std::string dirR3 = r3.value("directionId", std::string());

            // When 102-2-r3 succeeds (closed as succeeded), downstream 102-3 becomes ready!
            Check(parse(rTm.DirectionClose(dirR3, "succeeded", "fixed", err)).value("ok", false),
                  "104-3: close 102-2-r3 as succeeded");
            const nlohmann::json listReady = parse(rTm.CardList(taskId, err));
            Check(listReady.value("ok", false) &&
                      listReady["cards"][1].value("number", std::string()) == "102-3" &&
                      listReady["cards"][1]["waitingFor"].empty() &&
                      listReady["cards"][1].value("ready", false),
                  "104-3: downstream 102-3 becomes ready after rescue card succeeds");

            // Task log records card_redone.
            const nlohmann::json tShow = parse(rTm.TaskShow(taskId, 50, err));
            bool hasRedone = false;
            for (const auto& entry : tShow["log"]) {
                if (entry.value("kind", std::string()) == "card_redone") hasRedone = true;
            }
            Check(hasRedone, "104-3: task log records card_redone");

            rTm.ShutdownTaskQueueManager();
        }
        SetDataDirectoryOverride(dir);
    }

    // Supervisor card takeover: a planned card the supervisor does itself shows running, then
    // closes by card number so dependents see the real result.
    {
        auto parse = [](const std::string& s) {
            return nlohmann::json::parse(s, nullptr, false);
        };
        const std::wstring takeDir = PathJoinWide(dir, L"dir_card_takeover");
        std::filesystem::remove_all(takeDir);
        std::filesystem::create_directories(takeDir);
        SetDataDirectoryOverride(takeDir);
        {
            TaskQueueManager tTm;
            std::string err;
            const nlohmann::json t = parse(tTm.TaskCreate(
                "Card takeover", "supervisor does the card itself", "", "{}", err, kFallbackParams));
            const std::string taskId = t.value("id", std::string());
            Check(!taskId.empty(), "takeover: task created");
            Check(parse(tTm.CardAdd(taskId, "9-1", "Do it by hand", "## body\n", {}, "",
                                    kFallbackParams, "{}", err)).value("ok", false),
                  "takeover: planned card added");
            const nlohmann::json take = parse(tTm.DirectionTakeover(
                "9-1", "supervisor is doing this card itself", "supervisor", err));
            Check(take.value("ok", false) && take.value("state", std::string()) == "running",
                  "takeover: planned card taken over by number reports running");
            const std::string dirId = take.value("id", std::string());
            Check(!dirId.empty() && tTm.DirectionState(dirId).value("state", std::string()) == "running",
                  "takeover: direction state is running while taken over");
            Check(tTm.TaskState(taskId).value("state", std::string()) == "running",
                  "takeover: task with a taken-over card is running");
            const nlohmann::json listed = parse(tTm.CardList(taskId, err));
            Check(listed.value("ok", false) && listed["cards"][0].value("state", std::string()) == "running" &&
                      listed["cards"][0]["takeover"].value("state", std::string()) == "working",
                  "takeover: card list shows running and a working takeover");
            Check(!parse(tTm.DirectionTakeover("9-1", "again", "", err)).value("ok", true),
                  "takeover: taking over twice is rejected");
            Check(parse(tTm.DirectionClose("9-1", "succeeded", "finished by hand", err)).value("ok", false),
                  "takeover: close by card number succeeds");
            const nlohmann::json closed = parse(tTm.CardList(taskId, err));
            Check(closed.value("ok", false) &&
                      closed["cards"][0].value("state", std::string()) == "closed" &&
                      closed["cards"][0].value("result", std::string()) == "succeeded" &&
                      closed["cards"][0]["takeover"].value("state", std::string()) == "done",
                  "takeover: completed card is closed with result succeeded and takeover done");
            Check(tTm.TaskState(taskId).value("state", std::string()) == "succeeded",
                  "takeover: task succeeds once the card is closed");
            Check(parse(tTm.DirectionReopen(dirId, "redo by hand", err)).value("ok", false),
                  "takeover: reopen succeeds");
            const nlohmann::json reopened = parse(tTm.CardList(taskId, err));
            Check(reopened.value("ok", false) &&
                      reopened["cards"][0].value("state", std::string()) == "planned" &&
                      !reopened["cards"][0].contains("takeover"),
                  "takeover: reopening clears the takeover and returns to planned");
            tTm.ShutdownTaskQueueManager();
        }
        SetDataDirectoryOverride(dir);
    }

    // Forced direction state: an explicit override wins over the computed state until cleared.
    {
        auto parse = [](const std::string& s) {
            return nlohmann::json::parse(s, nullptr, false);
        };
        const std::wstring forceDir = PathJoinWide(dir, L"dir_force_state");
        std::filesystem::remove_all(forceDir);
        std::filesystem::create_directories(forceDir);
        SetDataDirectoryOverride(forceDir);
        {
            TaskQueueManager fTm;
            std::string err;
            const nlohmann::json t = parse(fTm.TaskCreate(
                "Force state", "force a direction state", "", "{}", err, kFallbackParams));
            const std::string taskId = t.value("id", std::string());
            Check(!taskId.empty(), "force-state: task created");
            const nlohmann::json add = parse(fTm.CardAdd(
                taskId, "9-2", "Force me", "## body\n", {}, "", kFallbackParams, "{}", err));
            const std::string dirId = add.value("directionId", std::string());
            Check(add.value("ok", false) && !dirId.empty(), "force-state: card added");
            Check(parse(fTm.DirectionForceState(dirId, "succeeded", "", "done by hand", false, err))
                      .value("ok", false),
                  "force-state: forcing succeeded succeeds");
            Check(fTm.DirectionState(dirId).value("state", std::string()) == "succeeded",
                  "force-state: direction state is the forced state");
            const nlohmann::json forcedList = parse(fTm.CardList(taskId, err));
            Check(forcedList.value("ok", false) &&
                      forcedList["cards"][0].value("state", std::string()) == "succeeded" &&
                      forcedList["cards"][0]["forcedState"].value("state", std::string()) == "succeeded",
                  "force-state: card list shows the forced state");
            Check(!parse(fTm.DirectionForceState(dirId, "nonsense", "", "", false, err)).value("ok", true),
                  "force-state: an unknown state is rejected");
            Check(parse(fTm.DirectionForceState(dirId, "", "", "", true, err)).value("ok", false) &&
                      fTm.DirectionState(dirId).value("state", std::string()) == "planned",
                  "force-state: clear returns to the computed state");
            const nlohmann::json clearedList = parse(fTm.CardList(taskId, err));
            Check(clearedList.value("ok", false) && !clearedList["cards"][0].contains("forcedState"),
                  "force-state: clear removes the override");
            fTm.ShutdownTaskQueueManager();
        }
        SetDataDirectoryOverride(dir);
    }

    // Children under a direction follow dependency order: the later step is above, and
    // provisional planned leaves sit above jobs that already ran.
    {
        const std::vector<nlohmann::json> oTasks = {
            {{"id", "t_order"}, {"title", "Order"}, {"state", "running"},
             {"createdAt", "2026-12-09T11:50:00Z"}}
        };
        const std::vector<nlohmann::json> oDirs = {
            {{"id", "dir_order"}, {"taskId", "t_order"}, {"kind", "bt"}, {"state", "running"},
             {"btId", "bt_order"}}
        };
        const std::vector<nlohmann::json> oJobs = {
            {{"id", "j2"}, {"task_id", "t_order"}, {"direction_id", "dir_order"},
             {"state", "succeeded"}, {"summary", "second"},
             {"created_at", "2026-12-09T11:54:00Z"},
             {"depends_on", nlohmann::json::array({{{"id", "j1"}, {"on", "success"}}})}},
            {{"id", "j1"}, {"task_id", "t_order"}, {"direction_id", "dir_order"},
             {"state", "succeeded"}, {"summary", "first"},
             {"created_at", "2026-12-09T11:56:00Z"}},
            {{"id", "btplan:p1"}, {"task_id", "t_order"}, {"direction_id", "dir_order"},
             {"state", "planned"}, {"virtual", true}, {"summary", "planned one"},
             {"created_at", ""}},
            {{"id", "btplan:p2"}, {"task_id", "t_order"}, {"direction_id", "dir_order"},
             {"state", "planned"}, {"virtual", true}, {"summary", "planned two"},
             {"created_at", ""}}
        };
        std::unordered_map<std::string, bool> oOv;
        std::unordered_set<std::string> oAll;
        TaskViewCounts oCounts;
        auto oRows = BuildTaskDisplayRows(oJobs, oTasks, true, oOv, oAll, oCounts, 0, oDirs);
        std::vector<std::string> oIds;
        for (const auto& r : oRows)
            if (r.kind == TaskDisplayRowKind::Job) oIds.push_back(r.jobId);
        Check(oIds.size() == 4, "direction child order: all four rows");
        if (oIds.size() == 4) {
            Check(oIds[0] == "btplan:p2" && oIds[1] == "btplan:p1",
                  "direction child order: last planned step is highest");
            Check(oIds[2] == "j2" && oIds[3] == "j1",
                  "direction child order: a dependent is above the job it depends on");
        }
    }

    // Card 104-5: BuildTaskDisplayRows for card directions (planned, waitingFor, redo indentation, resultsCompact).
    {
        const std::vector<nlohmann::json> cTasks = {
            {{"id", "t_cards"}, {"title", "Card Task"}, {"state", "open"}, {"createdAt", "2026-11-24T10:00:00Z"}}
        };
        const std::vector<nlohmann::json> cDirs = {
            {{"id", "dir_c3"}, {"taskId", "t_cards"}, {"kind", "card"}, {"state", "planned"},
             {"card", {{"number", "104-3"}, {"title", "Third"}}},
             {"after", nlohmann::json::array({"104-2-r1"})},
             {"waitingFor", nlohmann::json::array({"104-2-r1"})}},
            {{"id", "dir_c1"}, {"taskId", "t_cards"}, {"kind", "bt"}, {"state", "succeeded"},
             {"card", {{"number", "104-1"}, {"title", "First"}}}},
            {{"id", "dir_c2_r1"}, {"taskId", "t_cards"}, {"kind", "card"}, {"state", "planned"},
             {"supersedes", "dir_c2"},
             {"card", {{"number", "104-2-r1"}, {"title", "Second Redo"}}}},
            {{"id", "dir_c2"}, {"taskId", "t_cards"}, {"kind", "bt"}, {"state", "failed"},
             {"supersededBy", "dir_c2_r1"},
             {"card", {{"number", "104-2"}, {"title", "Second"}}}}
        };
        const std::vector<nlohmann::json> cJobs;
        std::unordered_map<std::string, bool> cOv;
        std::unordered_set<std::string> cAll;
        TaskViewCounts cCounts;
        auto cRows = BuildTaskDisplayRows(cJobs, cTasks, true, cOv, cAll, cCounts, 8, cDirs);
        Check(cCounts.totalTasks == 1, "104-5: totalTasks counts top-level task, not cards");
        Check(cRows.size() == 5, "104-5: TaskHeading + 4 card DirectionHeading rows");
        if (cRows.size() == 5) {
            Check(cRows[0].kind == TaskDisplayRowKind::TaskHeading &&
                  cRows[0].resultsCompact.find("\xC2\xB7") != std::string::npos,
                  "104-5: TaskHeading resultsCompact includes planned dot");
            Check(cRows[1].cardNumber == "104-1" && cRows[1].indent == 1,
                  "104-5: 104-1 sorted first at indent 1");
            Check(cRows[2].cardNumber == "104-2" && cRows[2].indent == 1 && cRows[2].isSuperseded,
                  "104-5: 104-2 at indent 1 marked superseded");
            Check(cRows[3].cardNumber == "104-2-r1" && cRows[3].indent == 2 &&
                  cRows[3].directionState == "planned",
                  "104-5: redo card 104-2-r1 indented under superseded card at indent 2");
            Check(cRows[4].cardNumber == "104-3" && cRows[4].indent == 1 &&
                  cRows[4].directionState == "planned" &&
                  cRows[4].waitingFor == std::vector<std::string>{"104-2-r1"},
                  "104-5: waiting card 104-3 preserves waitingFor");
        }
    }

    // A closed direction (a person/supervisor finished a failed BT by hand) keeps its final
    // result even when a leftover virtual BT row still reports the old failure.
    {
        const std::vector<nlohmann::json> kTasks = {
            {{"id", "t_closed"}, {"title", "Closed task"}, {"state", "running"},
             {"createdAt", "2026-12-09T11:50:58Z"}}
        };
        const std::vector<nlohmann::json> kDirs = {
            {{"id", "dir_closed"}, {"taskId", "t_closed"}, {"kind", "bt"}, {"state", "closed"},
             {"result", "succeeded"}, {"btId", "bt_closed"},
             {"card", {{"number", "201-2"}, {"title", "Done by hand"}}}}
        };
        const std::vector<nlohmann::json> kJobs = {
            {{"id", "direction:dir_closed"}, {"direction_id", "dir_closed"}, {"task_id", "t_closed"},
             {"state", "failed"}, {"summary", "201-2: Done by hand"},
             {"group", {{"id", "bt_closed"}, {"detail", "failed"}}},
             {"created_at", "2026-12-09T11:55:00Z"}},
            {{"id", "j_closed"}, {"task_id", "t_closed"}, {"direction_id", "dir_closed"},
             {"state", "failed"}, {"summary", "old failed job"},
             {"created_at", "2026-12-09T11:56:00Z"}}
        };
        std::unordered_map<std::string, bool> kOv;
        std::unordered_set<std::string> kAll;
        TaskViewCounts kCounts;
        auto kRows = BuildTaskDisplayRows(kJobs, kTasks, true, kOv, kAll, kCounts, 8, kDirs);
        const TaskDisplayRow* kDirRow = nullptr;
        const TaskDisplayRow* kTaskRow = nullptr;
        for (const auto& r : kRows) {
            if (r.kind == TaskDisplayRowKind::DirectionHeading && r.directionId == "dir_closed") kDirRow = &r;
            if (r.kind == TaskDisplayRowKind::TaskHeading && r.taskId == "t_closed") kTaskRow = &r;
        }
        Check(kDirRow != nullptr && kDirRow->directionState == "closed" &&
                  kDirRow->directionResult == "succeeded",
              "closed direction keeps closed+succeeded over a leftover failed BT row");
        Check(kDirRow != nullptr && DirectionDisplayState(*kDirRow) == "succeeded",
              "closed succeeded direction displays as succeeded");
        Check(kTaskRow != nullptr && kTaskRow->resultsCompact.find("\xE2\x9C\x93") != std::string::npos,
              "task result compact marks a closed-succeeded direction with a check");
    }

    // Card 110-3: TaskHeading & DirectionHeading startTime, endTime, runningDetail, origin.
    {
        const std::vector<nlohmann::json> t110Tasks = {
            {{"id", "task_110"}, {"title", "Heading Time Task"}, {"state", "running"},
             {"createdAt", "2026-11-25 09:00:00"}, {"origin", {{"client", "cli_test"}, {"session", "sess110"}}}}
        };
        const std::vector<nlohmann::json> t110Dirs = {
            {{"id", "dir_done"}, {"taskId", "task_110"}, {"kind", "card"}, {"state", "succeeded"},
             {"card", {{"number", "110-1"}, {"title", "First Card"}}},
             {"origin", {{"client", "cli_test"}, {"session", "sess110"}}},
             {"closed", {{"at", "2026-11-25 09:15:00"}}}},
            {{"id", "dir_run"}, {"taskId", "task_110"}, {"kind", "card"}, {"state", "running"},
             {"card", {{"number", "110-2"}, {"title", "Second Card"}}}},
            {{"id", "dir_plan"}, {"taskId", "task_110"}, {"kind", "card"}, {"state", "planned"},
             {"card", {{"number", "110-3"}, {"title", "Third Card"}}}}
        };
        const std::vector<nlohmann::json> t110Jobs = {
            {{"id", "j_110_1"}, {"task_id", "task_110"}, {"direction_id", "dir_done"}, {"state", "succeeded"},
             {"summary", "Done job"},
             {"attempts", {{{"n", 1}, {"start", "2026-11-25 09:05:00"}, {"end", "2026-11-25 09:10:00"}}}}},
            {{"id", "j_110_2"}, {"task_id", "task_110"}, {"direction_id", "dir_run"}, {"state", "running"},
             {"summary", "Running job"},
             {"attempts", {{{"n", 1}, {"start", "2026-11-25 09:12:00"}}}}}
        };
        std::unordered_map<std::string, bool> tOv;
        std::unordered_set<std::string> tAll;
        TaskViewCounts tCounts;
        auto tRows = BuildTaskDisplayRows(t110Jobs, t110Tasks, true, tOv, tAll, tCounts, 8, t110Dirs);
        const TaskDisplayRow* rTask = nullptr;
        const TaskDisplayRow* rDone = nullptr;
        const TaskDisplayRow* rRun = nullptr;
        const TaskDisplayRow* rPlan = nullptr;
        for (const auto& r : tRows) {
            if (r.kind == TaskDisplayRowKind::TaskHeading && r.taskId == "task_110") rTask = &r;
            if (r.kind == TaskDisplayRowKind::DirectionHeading && r.directionId == "dir_done") rDone = &r;
            if (r.kind == TaskDisplayRowKind::DirectionHeading && r.directionId == "dir_run") rRun = &r;
            if (r.kind == TaskDisplayRowKind::DirectionHeading && r.directionId == "dir_plan") rPlan = &r;
        }
        Check(rTask != nullptr, "110-3: task row found");
        if (rTask) {
            Check(rTask->startTime == "2026-11-25 09:05:00", "110-3: TaskHeading startTime is earliest across jobs");
            Check(rTask->endTime.empty(), "110-3: running TaskHeading endTime is empty");
            Check(rTask->runningDetail.find("110-2") != std::string::npos, "110-3: TaskHeading runningDetail includes running card 110-2");
            Check(rTask->jobJson.is_object() && rTask->jobJson.contains("origin"), "110-3: TaskHeading jobJson has origin");
        }
        Check(rDone != nullptr, "110-3: dir_done row found");
        if (rDone) {
            Check(rDone->startTime == "2026-11-25 09:05:00", "110-3: dir_done startTime is attempt start");
            Check(rDone->endTime == "2026-11-25 09:15:00", "110-3: dir_done endTime uses closed.at");
            Check(rDone->runningDetail.empty(), "110-3: dir_done runningDetail is empty");
            Check(rDone->jobJson.is_object() && rDone->jobJson.contains("origin"), "110-3: dir_done jobJson has origin");
        }
        Check(rRun != nullptr, "110-3: dir_run row found");
        if (rRun) {
            Check(rRun->startTime == "2026-11-25 09:12:00", "110-3: dir_run startTime is attempt start");
            Check(rRun->endTime.empty(), "110-3: running dir_run endTime is empty");
            Check(rRun->runningDetail == "j_110_2: Running job", "110-3: dir_run runningDetail has job.id + summary");
        }
        Check(rPlan != nullptr, "110-3: dir_plan row found");
        if (rPlan) {
            Check(rPlan->startTime.empty(), "110-3: planned dir_plan startTime is empty (-)");
            Check(rPlan->endTime.empty(), "110-3: planned dir_plan endTime is empty");
            Check(rPlan->runningDetail.empty(), "110-3: planned dir_plan runningDetail is empty");
        }

        // Test finished task end time
        {
            std::vector<nlohmann::json> doneTasks = {
                {{"id", "task_done"}, {"title", "Done Task"}, {"state", "succeeded"},
                 {"createdAt", "2026-11-25 09:00:00"}, {"updatedAt", "2026-11-25 09:20:00"}}
            };
            std::vector<nlohmann::json> doneDirs = {
                {{"id", "dir_d1"}, {"taskId", "task_done"}, {"kind", "card"}, {"state", "succeeded"},
                 {"card", {{"number", "110-9"}, {"title", "Single Card"}}}}
            };
            std::vector<nlohmann::json> doneJobs = {
                {{"id", "j_done"}, {"task_id", "task_done"}, {"direction_id", "dir_d1"}, {"state", "succeeded"},
                 {"attempts", {{{"n", 1}, {"start", "2026-11-25 09:01:00"}, {"end", "2026-11-25 09:08:00"}}}}}
            };
            auto doneRows = BuildTaskDisplayRows(doneJobs, doneTasks, true, tOv, tAll, tCounts, 8, doneDirs);
            const TaskDisplayRow* dTask = nullptr;
            for (const auto& r : doneRows) {
                if (r.kind == TaskDisplayRowKind::TaskHeading && r.taskId == "task_done") dTask = &r;
            }
            Check(dTask != nullptr, "110-3: done task row found");
            if (dTask) {
                Check(dTask->startTime == "2026-11-25 09:01:00", "110-3: done task startTime matches attempt");
                Check(dTask->endTime == "2026-11-25 09:08:00" || dTask->endTime == "2026-11-25 09:20:00", "110-3: done task endTime is populated");
            }
        }
    }

    // M-2: O(K log K) direction child ordering with 50+ dependent/superseding jobs and
    // parallel branches; ties break by created_at descending, then input index descending.
    {
        std::vector<nlohmann::json> ordJobs;
        // 20 parallel branches sharing the same created_at.
        for (int i = 0; i < 20; ++i) {
            ordJobs.push_back({{"id", "par_" + std::to_string(i)},
                               {"task_id", "t_ord_m2"}, {"direction_id", "dir_ord_m2"},
                               {"state", "succeeded"},
                               {"created_at", "2026-12-23T10:00:00Z"}});
        }
        // 20 dependent jobs: each depends on the previous one.
        for (int i = 0; i < 20; ++i) {
            nlohmann::json j = {{"id", "dep_" + std::to_string(i)},
                                {"task_id", "t_ord_m2"}, {"direction_id", "dir_ord_m2"},
                                {"state", "succeeded"},
                                {"created_at", "2026-12-23T09:00:00Z"}};
            if (i > 0) {
                j["depends_on"] = nlohmann::json::array({{{"id", "dep_" + std::to_string(i - 1)}, {"on", "success"}}});
            }
            ordJobs.push_back(std::move(j));
        }
        // 15 superseding jobs: each supersedes the previous one.
        for (int i = 0; i < 15; ++i) {
            nlohmann::json j = {{"id", "sup_" + std::to_string(i)},
                                {"task_id", "t_ord_m2"}, {"direction_id", "dir_ord_m2"},
                                {"state", "succeeded"},
                                {"created_at", "2026-12-23T08:00:00Z"}};
            if (i > 0) j["supersedes"] = "sup_" + std::to_string(i - 1);
            ordJobs.push_back(std::move(j));
        }
        // Provisional planned steps still sit at the top, last step first.
        ordJobs.push_back({{"id", "btplan:m2_a"}, {"task_id", "t_ord_m2"}, {"direction_id", "dir_ord_m2"},
                           {"state", "planned"}, {"virtual", true}, {"created_at", ""}});
        ordJobs.push_back({{"id", "btplan:m2_b"}, {"task_id", "t_ord_m2"}, {"direction_id", "dir_ord_m2"},
                           {"state", "planned"}, {"virtual", true}, {"created_at", ""}});

        std::vector<std::string> expected;
        expected.push_back("btplan:m2_b");
        expected.push_back("btplan:m2_a");
        for (int i = 19; i >= 0; --i) expected.push_back("par_" + std::to_string(i));
        for (int i = 19; i >= 0; --i) expected.push_back("dep_" + std::to_string(i));
        for (int i = 14; i >= 0; --i) expected.push_back("sup_" + std::to_string(i));

        const auto ordered = DirectionChildrenForDisplay(ordJobs);
        std::vector<std::string> got;
        got.reserve(ordered.size());
        for (const auto& j : ordered) got.push_back(j.value("id", std::string()));
        Check(got == expected, "M-2: DirectionChildrenForDisplay orders 55+ jobs topologically with created_at tie-break");

        std::vector<const nlohmann::json*> ptrs;
        ptrs.reserve(ordJobs.size());
        for (const auto& j : ordJobs) ptrs.push_back(&j);
        const auto orderedPtr = DirectionChildrenForDisplayPtr(ptrs);
        std::vector<std::string> gotPtr;
        gotPtr.reserve(orderedPtr.size());
        for (const auto* j : orderedPtr) gotPtr.push_back(j->value("id", std::string()));
        Check(gotPtr == expected, "M-2: DirectionChildrenForDisplayPtr matches the copy-based wrapper");
    }

    // M-2: BuildTaskDisplayRows/FilterTaskDisplayRows keep task headings, direction headings,
    // planned cards, superseded chains, MoreJobs, LoadMoreFinished and case-insensitive search.
    {
        const std::vector<nlohmann::json> mTasks = {
            {{"id", "t_run_m2"}, {"title", "Alpha Running"}, {"state", "running"}, {"updatedAt", "2026-12-23T12:00:00Z"}},
            {{"id", "t_done_m2"}, {"title", "Beta Finished"}, {"state", "succeeded"}, {"updatedAt", "2026-12-23T11:00:00Z"}},
            {{"id", "t_many_m2"}, {"title", "Gamma Many"}, {"state", "running"}, {"updatedAt", "2026-12-23T10:00:00Z"}}
        };
        const std::vector<nlohmann::json> mDirs = {
            {{"id", "dir_plan_m2"}, {"taskId", "t_run_m2"}, {"kind", "card"}, {"state", "planned"},
             {"card", {{"number", "1-2"}, {"title", "Planned Card"}}},
             {"createdAt", "2026-12-23T12:05:00Z"}},
            {{"id", "dir_chain_m2"}, {"taskId", "t_run_m2"}, {"kind", "card"}, {"state", "succeeded"},
             {"card", {{"number", "1-1"}, {"title", "Chain Card"}}},
             {"createdAt", "2026-12-23T12:01:00Z"}}
        };
        std::vector<nlohmann::json> mJobs = {
            {{"id", "chain_old_m2"}, {"task_id", "t_run_m2"}, {"direction_id", "dir_chain_m2"},
             {"state", "failed"}, {"summary", "old chain"}, {"superseded_by", "chain_new_m2"},
             {"created_at", "2026-12-23T12:02:00Z"}},
            {{"id", "chain_new_m2"}, {"task_id", "t_run_m2"}, {"direction_id", "dir_chain_m2"},
             {"state", "succeeded"}, {"summary", "new chain"}, {"supersedes", "chain_old_m2"},
             {"created_at", "2026-12-23T12:03:00Z"}}
        };
        for (int i = 0; i < 5; ++i) {
            mJobs.push_back({{"id", "many_m2_" + std::to_string(i)},
                             {"task_id", "t_many_m2"}, {"direction_id", "dir_many_m2"},
                             {"state", "succeeded"}, {"summary", "many job " + std::to_string(i)},
                             {"created_at", "2026-12-23T10:0" + std::to_string(i) + ":00Z"}});
        }
        std::unordered_map<std::string, bool> mOv;
        mOv["direction:dir_many_m2"] = true;
        mOv["direction:dir_chain_m2"] = true;
        std::unordered_set<std::string> mAll;
        TaskViewCounts mCounts;
        const auto mRows = BuildTaskDisplayRows(mJobs, mTasks, true, mOv, mAll, mCounts, 2, mDirs);

        const TaskDisplayRow* taskRun = nullptr;
        const TaskDisplayRow* taskDone = nullptr;
        const TaskDisplayRow* dirPlan = nullptr;
        const TaskDisplayRow* dirChain = nullptr;
        const TaskDisplayRow* chainNew = nullptr;
        const TaskDisplayRow* chainOld = nullptr;
        const TaskDisplayRow* more = nullptr;
        int chainNewPos = -1;
        int chainOldPos = -1;
        for (size_t ri = 0; ri < mRows.size(); ++ri) {
            const auto& r = mRows[ri];
            if (r.kind == TaskDisplayRowKind::TaskHeading && r.taskId == "t_run_m2") taskRun = &r;
            else if (r.kind == TaskDisplayRowKind::TaskHeading && r.taskId == "t_done_m2") taskDone = &r;
            else if (r.kind == TaskDisplayRowKind::DirectionHeading && r.directionId == "dir_plan_m2") dirPlan = &r;
            else if (r.kind == TaskDisplayRowKind::DirectionHeading && r.directionId == "dir_chain_m2") dirChain = &r;
            else if (r.kind == TaskDisplayRowKind::Job && r.jobId == "chain_new_m2") {
                chainNew = &r;
                chainNewPos = static_cast<int>(ri);
            } else if (r.kind == TaskDisplayRowKind::Job && r.jobId == "chain_old_m2") {
                chainOld = &r;
                chainOldPos = static_cast<int>(ri);
            } else if (r.kind == TaskDisplayRowKind::MoreJobs && r.taskId == "t_many_m2") more = &r;
        }
        Check(taskRun != nullptr && taskDone != nullptr,
              "M-2: task headings still emit for running and finished tasks");
        Check(dirPlan != nullptr && dirPlan->directionState == "planned" && dirPlan->isCard &&
                  dirPlan->cardNumber == "1-2" && dirPlan->directionTitle == "Planned Card",
              "M-2: planned card keeps its direction heading fields");
        Check(dirChain != nullptr && dirChain->isCard && dirChain->cardNumber == "1-1",
              "M-2: direction heading keeps card fields");
        Check(chainNew != nullptr && chainOld != nullptr && chainNewPos >= 0 && chainNewPos < chainOldPos,
              "M-2: superseding job is displayed above the job it replaces");
        Check(chainOld != nullptr && chainOld->isSuperseded && chainOld->supersededBy == "chain_new_m2",
              "M-2: superseded chain keeps its dimming metadata");
        Check(more != nullptr && more->hiddenJobCount == 3,
              "M-2: MoreJobs reports hidden jobs for the capped direction");

        const auto limited = FilterTaskDisplayRows(mRows, /*visibleFinishedCount=*/1, "");
        Check(limited.hasMore && !limited.rows.empty() &&
                  limited.rows.back().kind == TaskDisplayRowKind::LoadMoreFinished &&
                  limited.rows.back().hiddenFinishedCount > 0,
              "M-2: LoadMoreFinished row still reports hidden finished rows");

        const auto lowerSearch = FilterTaskDisplayRows(mRows, 30, "chain card");
        const auto upperSearch = FilterTaskDisplayRows(mRows, 30, "CHAIN CARD");
        Check(lowerSearch.queryActive && upperSearch.queryActive &&
                  !lowerSearch.rows.empty() && lowerSearch.rows.size() == upperSearch.rows.size(),
              "M-2: case-insensitive search returns matching rows");
        bool sameSearchRows = true;
        bool sawChainSearch = false;
        for (size_t i = 0; sameSearchRows && i < lowerSearch.rows.size(); ++i) {
            const auto& a = lowerSearch.rows[i];
            const auto& b = upperSearch.rows[i];
            if (a.kind != b.kind || a.taskId != b.taskId || a.directionId != b.directionId || a.jobId != b.jobId) {
                sameSearchRows = false;
            }
            if (a.directionId == "dir_chain_m2" && a.kind == TaskDisplayRowKind::DirectionHeading) sawChainSearch = true;
        }
        Check(sameSearchRows && sawChainSearch,
              "M-2: lowercase and uppercase queries produce identical filtered rows including the matching direction");
        bool noManyInSearch = true;
        for (const auto& r : lowerSearch.rows) {
            if (r.taskId == "t_many_m2" || r.directionId == "dir_many_m2") noManyInSearch = false;
        }
        Check(noManyInSearch, "M-2: search filters out unrelated task/direction rows");
    }

    // Card 105-3 & 105-5: TaskQueueRunJUnitXml output, BT outcome, direction scoping.
    {
        nlohmann::json j1 = {
            {"id", "J-OK"}, {"name", "J-OK"}, {"state", "succeeded"},
            {"direction_id", "dir_10"},
            {"attempts", {{{"n", 1}, {"exit_code", 0}, {"log_file", "ok.log"},
                           {"start", "2026-11-24 10:00:00"}, {"end", "2026-11-24 10:00:05"}}}}
        };
        nlohmann::json j2 = {
            {"id", "J-OTHER"}, {"name", "J-OTHER"}, {"state", "running"},
            {"direction_id", "dir_20"}
        };
        TaskQueueRunJob r1 = TaskQueueRunJobFromJson(j1);
        TaskQueueRunJob r2 = TaskQueueRunJobFromJson(j2);
        Check(r1.directionId == "dir_10" && r1.logFile == "ok.log" &&
                  r1.startTime == "2026-11-24 10:00:00" && r1.endTime == "2026-11-24 10:00:05",
              "105-3/105-5: TaskQueueRunJobFromJson parses direction_id, log_file, start, end");

        // Scoping to dir_10 ignores running dir_20.
        std::vector<TaskQueueRunJob> scoped = {r1};
        Check(TaskQueueRunDrained(scoped) && TaskQueueRunExitCode(scoped) == 0,
              "105-3: direction-scoped results are drained even when another direction is running");

        // Default JUnit XML without includeOutput has no <system-out>.
        r1.outputTail = "hello\x01world\n";
        std::string defaultXml = TaskQueueRunJUnitXml("q", {r1}, false, false, nullptr);
        Check(defaultXml.find("<system-out>") == std::string::npos,
              "105-5: JUnit XML omits <system-out> by default");

        // With includeOutput=true, <system-out> is included and control chars stripped.
        std::string withOutXml = TaskQueueRunJUnitXml("q", {r1}, false, true, nullptr);
        Check(withOutXml.find("<system-out>helloworld\n</system-out>") != std::string::npos,
              "105-5: JUnit XML includes sanitized <system-out> when --report-output is enabled");

        // With btOutcome, one extra testcase is appended.
        TaskQueueRunJob btOutcome;
        btOutcome.id = "bt-ci-1";
        btOutcome.name = "bt-ci-1";
        btOutcome.state = "failed";
        btOutcome.failureSummary = "step failed";
        std::string btXml = TaskQueueRunJUnitXml("q", {r1}, false, false, &btOutcome);
        Check(btXml.find("tests=\"2\"") != std::string::npos &&
                  btXml.find("failures=\"1\"") != std::string::npos &&
                  btXml.find("name=\"bt-ci-1\"") != std::string::npos,
              "105-3: JUnit XML for --bt includes job testcases plus 1 BT outcome testcase");
    }

    // Card 105-4: WatchDirectionClient cancels direction on client exit, leaves others alone,
    // and ReconcileDirectionClientWatches cancels directions whose client PID is dead after restart.
    {
        std::wstring wDir = dir + L"\\watch_105_4";
        EnsureDirectoryWide(wDir);
        SetDataDirectoryOverride(wDir);
        {
            TaskQueueManager wTqm;
            ProcessManager wPm;
            wTqm.SetProcessManager(&wPm);
            wPm.SetProcessFinishedCallback([&wTqm](int pid, int ec, const std::string& kind) {
                wTqm.OnProcessFinished(pid, ec, kind);
            });

            std::string wErr;
            const std::string addA = wTqm.TaskQueueAdd(
                "wq",
                R"([{"id":"W-A","command":"cmd /c ping -n 30 127.0.0.1 >nul","summary":"watched","timeoutSec":60,"maxAttempts":1}])",
                2, "", wErr);
            const std::string addB = wTqm.TaskQueueAdd(
                "wq",
                R"([{"id":"W-B","command":"cmd /c ping -n 30 127.0.0.1 >nul","summary":"unwatched","timeoutSec":60,"maxAttempts":1}])",
                2, "", wErr);
            const std::string dirA = nlohmann::json::parse(addA).value("direction_id", std::string());
            const std::string dirB = nlohmann::json::parse(addB).value("direction_id", std::string());
            Check(!dirA.empty() && !dirB.empty(), "105-4: created two directions for watch test");

#ifdef _WIN32
            STARTUPINFOW si{};
            si.cb = sizeof(si);
            PROCESS_INFORMATION pi{};
            std::wstring cmd = L"cmd.exe /c ping -n 30 127.0.0.1 >nul";
            BOOL spawned = CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE,
                                          CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
            Check(spawned != FALSE, "105-4: spawned dummy client process");
            if (spawned) {
                CloseHandle(pi.hThread);
                Check(wTqm.WatchDirectionClient(dirA, static_cast<uint32_t>(pi.dwProcessId), wErr),
                      "105-4: WatchDirectionClient registered dummy PID: " + wErr);
                Sleep(150);
                TerminateProcess(pi.hProcess, 1);
                WaitForSingleObject(pi.hProcess, 3000);
                CloseHandle(pi.hProcess);

                Check(WaitForState(wTqm, "W-A", "cancelled", 5000),
                      "105-4: watched direction W-A cancelled after client exit");
                const std::string stB = GetState(wTqm, "W-B");
                Check(stB == "running" || stB == "pending",
                      "105-4: unwatched direction W-B unaffected (state=" + stB + ")");
            }
#endif

            // Simulated restart reconciliation: dead PID cancels the direction.
            const std::string addC = wTqm.TaskQueueAdd(
                "wq",
                R"([{"id":"W-C","command":"cmd /c ping -n 30 127.0.0.1 >nul","summary":"stale watch","timeoutSec":60,"maxAttempts":1}])",
                2, "", wErr);
            const std::string dirC = nlohmann::json::parse(addC).value("direction_id", std::string());
            Check(!dirC.empty(), "105-4: created dirC for restart reconcile test");
            // Watch with a non-existent PID triggers immediate cancellation or reconcile cancellation.
            wTqm.WatchDirectionClient(dirC, 99999999u, wErr);
            Check(WaitForState(wTqm, "W-C", "cancelled", 5000),
                  "105-4: dead client PID cancels direction");

            wTqm.DirectionCancelJobs(dirB, wErr);
            wPm.SetProcessFinishedCallback(nullptr);
            wTqm.ShutdownTaskQueueManager();
            wTqm.SetProcessManager(nullptr);
        }
        SetDataDirectoryOverride(dir);
    }

    // Card 105-3 & 105-5: direction-scoped wait vs queue-wide wait, and JUnit <failure> class/exitCode.
    {
        std::wstring dDir = dir + L"\\scope_105_3";
        EnsureDirectoryWide(dDir);
        SetDataDirectoryOverride(dDir);
        {
            TaskQueueManager sTqm;
            ProcessManager sPm;
            sTqm.SetProcessManager(&sPm);
            sPm.SetProcessFinishedCallback([&sTqm](int pid, int ec, const std::string& kind) {
                sTqm.OnProcessFinished(pid, ec, kind);
            });

            std::string sErr;
            const std::string addFast = sTqm.TaskQueueAdd(
                "sq",
                R"([{"id":"S-FAST","command":"cmd /c echo ok","summary":"fast","timeoutSec":30,"maxAttempts":1}])",
                2, "", sErr);
            const std::string addSlow = sTqm.TaskQueueAdd(
                "sq",
                R"([{"id":"S-SLOW","command":"cmd /c ping -n 30 127.0.0.1 >nul","summary":"slow","timeoutSec":60,"maxAttempts":1}])",
                2, "", sErr);
            const std::string dirFast = nlohmann::json::parse(addFast).value("direction_id", std::string());
            const std::string dirSlow = nlohmann::json::parse(addSlow).value("direction_id", std::string());
            Check(!dirFast.empty() && !dirSlow.empty() && dirFast != dirSlow,
                  "105-3: two separate directions created in same queue");
            Check(WaitForState(sTqm, "S-FAST", "succeeded", 5000), "105-3: S-FAST succeeded");

            const nlohmann::json waitDoc = nlohmann::json::parse(
                sTqm.TaskQueueWait("sq", 0, 0, sErr), nullptr, false);
            Check(waitDoc.is_object() && waitDoc.value("ok", false), "105-3: TaskQueueWait succeeded");
            std::vector<TaskQueueRunJob> queueJobs, dirJobs;
            for (const auto& j : waitDoc["jobs"]) {
                TaskQueueRunJob rj = TaskQueueRunJobFromJson(j);
                queueJobs.push_back(rj);
                if (rj.directionId == dirFast) dirJobs.push_back(rj);
            }
            Check(TaskQueueRunDrained(dirJobs) && !TaskQueueRunDrained(queueJobs),
                  "105-3: --wait-scope direction drains dirFast while queue-wide still waits on dirSlow");
            Check(dirJobs.size() == 1 && dirJobs[0].id == "S-FAST",
                  "105-3: direction-scoped report excludes other direction jobs");

            TaskQueueRunJob failJob;
            failJob.id = "J-FAIL";
            failJob.state = "failed";
            failJob.exitCode = 7;
            failJob.failureClass = "exit_nonzero";
            failJob.failureSummary = "boom";
            const std::string failXml = TaskQueueRunJUnitXml("sq", {failJob}, false, false, nullptr);
            Check(failXml.find("<failure ") != std::string::npos &&
                      failXml.find("exitCode=7") != std::string::npos &&
                      failXml.find("class=exit_nonzero") != std::string::npos,
                  "105-5: JUnit <failure> includes failure class and exitCode");

            sTqm.DirectionCancelJobs(dirSlow, sErr);
            sPm.SetProcessFinishedCallback(nullptr);
            sTqm.ShutdownTaskQueueManager();
            sTqm.SetProcessManager(nullptr);
        }
        SetDataDirectoryOverride(dir);
    }

#ifdef _WIN32
    // Card 105-6 & 103-8: Verify hancho-cli help / help --json expose new CI flags and 0.10 names.
    {
        wchar_t exePath[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        std::filesystem::path cliPath = std::filesystem::path(exePath).parent_path() / L"hancho-cli.exe";
        if (std::filesystem::exists(cliPath)) {
            auto runCli = [&](const std::wstring& args) {
                std::wstring cmd = L"\"" + cliPath.wstring() + L"\" " + args;
                SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
                HANDLE rPipe = nullptr, wPipe = nullptr;
                CreatePipe(&rPipe, &wPipe, &sa, 0);
                SetHandleInformation(rPipe, HANDLE_FLAG_INHERIT, 0);
                STARTUPINFOW si{};
                si.cb = sizeof(si);
                si.dwFlags = STARTF_USESTDHANDLES;
                si.hStdOutput = wPipe;
                si.hStdError = wPipe;
                PROCESS_INFORMATION pi{};
                std::string out;
                if (CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, TRUE,
                                   CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
                    CloseHandle(wPipe);
                    CloseHandle(pi.hThread);
                    char buf[4096];
                    DWORD rd = 0;
                    while (ReadFile(rPipe, buf, sizeof(buf), &rd, nullptr) && rd > 0) {
                        out.append(buf, rd);
                    }
                    WaitForSingleObject(pi.hProcess, 5000);
                    CloseHandle(pi.hProcess);
                } else {
                    CloseHandle(wPipe);
                }
                CloseHandle(rPipe);
                return out;
            };

            const std::string helpTxt = runCli(L"--help all");
            Check(helpTxt.find("--wait-scope") != std::string::npos &&
                      helpTxt.find("--cancel-on-exit") != std::string::npos &&
                      helpTxt.find("--follow") != std::string::npos &&
                      helpTxt.find("--logs-dir") != std::string::npos &&
                      helpTxt.find("--report-output") != std::string::npos &&
                      helpTxt.find("--timeout") != std::string::npos &&
                      helpTxt.find("--ephemeral") != std::string::npos &&
                      helpTxt.find("--no-autostart") != std::string::npos &&
                      helpTxt.find("HANCHO_AUTOSTART") != std::string::npos &&
                      helpTxt.find("HANCHO_NO_DIALOGS") != std::string::npos &&
                      helpTxt.find("run --bt") != std::string::npos,
                  "105-6: hancho-cli help lists all new CI flags and env vars");
            Check(helpTxt.find("chat hosts") != std::string::npos &&
                      helpTxt.find("--from-peer") != std::string::npos &&
                      helpTxt.find("run_agent") != std::string::npos,
                  "103-8: hancho-cli help lists 0.10 names");

            const std::string helpJsonStr = runCli(L"help --json");
            const nlohmann::json hj = nlohmann::json::parse(helpJsonStr, nullptr, false);
            Check(hj.is_object() &&
                      helpJsonStr.find("--wait-scope") != std::string::npos &&
                      helpJsonStr.find("run_agent") != std::string::npos,
                  "105-6/103-8: hancho-cli help --json is valid JSON with CI flags and 0.10 names");
        }
    }
#endif

    // --- 102-2: Monotonic rev, tombstones, and taskqueue_changes -------------------------
    {
        const std::wstring revDir = dir + L"_rev_102_2";
        CreateDirectoryW(revDir.c_str(), nullptr);
        SetDataDirectoryOverride(revDir);

        uint64_t revBeforeRestart = 0;
        {
            TaskQueueManager revTqm;
            std::string err;

            const std::string taskResp = revTqm.TaskCreate("Rev Test Task", "verify 102-2", "task_rev_1", "", err, kFallbackParams);
            Check(JsonGetBool(taskResp, "ok", false), "102-2: TaskCreate succeeds");

            const std::string cardResp = revTqm.CardAdd("task_rev_1", "102-2-c1", "Card Title",
                                                        "Secret long card body", {}, "", kFallbackParams, "", err);
            Check(JsonGetBool(cardResp, "ok", false), "102-2: CardAdd succeeds");

            const std::string addResp = revTqm.TaskQueueAdd(
                "default",
                R"([{"id":"rev_j1","command":"cmd /c exit 0","summary":"job 1","timeoutSec":30}])",
                1, "", err, "", "task_rev_1");
            Check(JsonGetBool(addResp, "ok", false), "102-2: TaskQueueAdd succeeds");

            const std::string c0Str = revTqm.TaskQueueChanges(0, false, err);
            const nlohmann::json c0 = nlohmann::json::parse(c0Str, nullptr, false);
            Check(c0.is_object() && c0.value("ok", false), "102-2: initial taskqueue_changes ok");
            const uint64_t rev1 = c0.value("rev", uint64_t(0));
            Check(rev1 > 0, "102-2: initial rev > 0");
            Check(c0.contains("jobs") && c0["jobs"].size() == 1 && c0["jobs"][0].value("id", "") == "rev_j1",
                  "102-2: initial changes includes added job");
            Check(c0.contains("tasks") && c0["tasks"].size() == 1 && c0["tasks"][0].value("id", "") == "task_rev_1",
                  "102-2: initial changes includes task");
            bool foundCardDir = false;
            bool omittedBody = true;
            if (c0.contains("directions") && c0["directions"].is_array()) {
                for (const auto& d : c0["directions"]) {
                    if (d.contains("card") && d["card"].is_object()) {
                        foundCardDir = true;
                        if (d["card"].contains("body")) omittedBody = false;
                    }
                }
            }
            Check(foundCardDir && omittedBody, "102-2: directions omit card.body");

            const std::string cEmptyStr = revTqm.TaskQueueChanges(rev1, false, err);
            const nlohmann::json cEmpty = nlohmann::json::parse(cEmptyStr, nullptr, false);
            Check(cEmpty.is_object() && cEmpty.value("ok", false) &&
                      cEmpty.value("rev", uint64_t(0)) == rev1 &&
                      cEmpty["jobs"].empty() && cEmpty["removed"].empty() &&
                      cEmpty["tasks"].empty() && cEmpty["directions"].empty(),
                  "102-2: unchanged taskqueue_changes returns empty delta");

            revTqm.TaskQueueCancel("rev_j1", err, "test cancel");
            const std::string cStateStr = revTqm.TaskQueueChanges(rev1, false, err);
            const nlohmann::json cState = nlohmann::json::parse(cStateStr, nullptr, false);
            const uint64_t rev2 = cState.value("rev", uint64_t(0));
            Check(rev2 > rev1 && cState["jobs"].size() == 1 &&
                      cState["jobs"][0].value("state", "") == "cancelled",
                  "102-2: state change appears in taskqueue_changes");

            revTqm.TaskQueueRemove("rev_j1", true, err);
            const std::string cRemStr = revTqm.TaskQueueChanges(rev2, false, err);
            const nlohmann::json cRem = nlohmann::json::parse(cRemStr, nullptr, false);
            const uint64_t rev3 = cRem.value("rev", uint64_t(0));
            Check(rev3 > rev2 && cRem["jobs"].empty() &&
                      cRem["removed"].size() == 1 && cRem["removed"][0] == "rev_j1",
                  "102-2: job removal appears in removed");

            revTqm.SetMaxTombstonesForTest(2);
            revTqm.TaskQueueAdd("default", R"([{"id":"rev_j2","command":"cmd /c exit 0","summary":"job 2","timeoutSec":30}])", 1, "", err);
            revTqm.TaskQueueRemove("rev_j2", true, err);
            revTqm.TaskQueueAdd("default", R"([{"id":"rev_j3","command":"cmd /c exit 0","summary":"job 3","timeoutSec":30}])", 1, "", err);
            revTqm.TaskQueueRemove("rev_j3", true, err);
            revTqm.TaskQueueAdd("default", R"([{"id":"rev_j4","command":"cmd /c exit 0","summary":"job 4","timeoutSec":30}])", 1, "", err);
            revTqm.TaskQueueRemove("rev_j4", true, err);

            const std::string cResetStr = revTqm.TaskQueueChanges(rev2, false, err);
            const nlohmann::json cReset = nlohmann::json::parse(cResetStr, nullptr, false);
            Check(cReset.is_object() && cReset.value("reset", false) == true,
                  "102-2: old since after tombstone eviction returns reset: true");

            revBeforeRestart = revTqm.GetCurrentRev();
            Check(revBeforeRestart > rev3, "102-2: rev advanced after further changes");
        }

        {
            TaskQueueManager revTqm2;
            std::string err;
            Check(revTqm2.GetCurrentRev() == revBeforeRestart,
                  "102-2: rev does not rewind across restart");
            revTqm2.TaskQueueAdd("default", R"([{"id":"rev_j5","command":"cmd /c exit 0","summary":"job 5","timeoutSec":30}])", 1, "", err);
            Check(revTqm2.GetCurrentRev() > revBeforeRestart,
                  "102-2: rev continues incrementing monotonically after restart");
        }

        SetDataDirectoryOverride(dir);
    }

    // --- 102-3: finished_limit, before cursor pagination, query search, config default ---
    {
        const std::wstring dir1023 = dir + L"_102_3";
        CreateDirectoryW(dir1023.c_str(), nullptr);
        SetDataDirectoryOverride(dir1023);
        WriteFileAtomicWide(PathJoinWide(dir1023, L"config.json"),
                            "{\"task_list_recent_count\": 3}\n");

        Check(GetTaskListRecentCount() == 3, "102-3: GetTaskListRecentCount reads config.json (3)");

        TaskQueueManager tm;
        std::string err;

        // 5 finished tasks (closed) + 2 unfinished tasks (1 open, 1 with failed job)
        for (int i = 1; i <= 5; ++i) {
            const std::string tid = "task_fin_" + std::to_string(i);
            const std::string title = (i == 2) ? "Alpha Needle Task" : ("Finished Task " + std::to_string(i));
            const std::string intent = (i == 4) ? "Fix BetaIntent issue" : "routine";
            Check(JsonGetBool(tm.TaskCreate(title, intent, tid, "", err, kFallbackParams), "ok", false),
                  "102-3: TaskCreate finished " + tid);
            Check(JsonGetBool(tm.TaskClose(tid, "succeeded", "done", err), "ok", false),
                  "102-3: TaskClose " + tid);
        }
        Check(JsonGetBool(tm.TaskCreate("Open Needle Task", "active", "task_unfin_open", "", err, kFallbackParams), "ok", false),
              "102-3: TaskCreate open");
        Check(JsonGetBool(tm.TaskCreate("Direction Parent Task", "dir test", "task_unfin_dir", "", err, kFallbackParams), "ok", false),
              "102-3: TaskCreate dir parent");
        Check(JsonGetBool(tm.CardAdd("task_unfin_dir", "102-3-c1", "GammaDirection Title",
                                     "body", {}, "", kFallbackParams, "", err), "ok", false),
              "102-3: CardAdd for direction query");

        // Default finishedLimit = -1 uses config.json task_list_recent_count (3)
        // Returns 2 unfinished + 3 newest finished = 5, with more=true, remaining=2
        const nlohmann::json tlDef = nlohmann::json::parse(tm.TaskList("", 0, err, -1, -1), nullptr, false);
        Check(tlDef.value("ok", false) && tlDef["tasks"].size() == 5 &&
                  tlDef.value("more", false) == true &&
                  tlDef.value("remaining", int64_t(-1)) == 2 &&
                  !tlDef.value("next_before", std::string()).empty(),
              "102-3: TaskList default limit (3) returns 2 unfinished + 3 finished with more=true");

        // finishedLimit = 0 (--all) returns all 7 tasks with more=false
        const nlohmann::json tlAll = nlohmann::json::parse(tm.TaskList("", 0, err, -1, 0), nullptr, false);
        Check(tlAll.value("ok", false) && tlAll["tasks"].size() == 7 &&
                  tlAll.value("more", true) == false &&
                  tlAll.value("remaining", int64_t(-1)) == 0 &&
                  tlAll.value("next_before", std::string("x")).empty(),
              "102-3: TaskList finishedLimit=0 (--all) returns all 7 tasks");

        // Pagination with before cursor (limit=2) covers all 5 finished tasks without overlap
        std::vector<std::string> pagedFinished;
        std::string cursor;
        int pages = 0;
        while (true) {
            const nlohmann::json page = nlohmann::json::parse(tm.TaskList("", 0, err, -1, 2, cursor), nullptr, false);
            Check(page.value("ok", false), "102-3: TaskList page ok");
            for (const auto& t : page["tasks"]) {
                const std::string st = t.value("state", "");
                if (st == "closed" || st == "succeeded" || st == "cancelled") {
                    pagedFinished.push_back(t.value("id", ""));
                }
            }
            ++pages;
            if (!page.value("more", false)) break;
            cursor = page.value("next_before", "");
            if (pages > 10) break;
        }
        std::set<std::string> uniqueFinished(pagedFinished.begin(), pagedFinished.end());
        Check(pages == 3 && pagedFinished.size() == 5 && uniqueFinished.size() == 5,
              "102-3: TaskList before pagination returns all 5 finished tasks across 3 pages without overlap");

        // Case-insensitive query on task title, task intent, direction title
        const nlohmann::json tqTitle = nlohmann::json::parse(tm.TaskList("", 0, err, -1, 0, "", "alpha needle"), nullptr, false);
        Check(tqTitle["tasks"].size() == 1 && tqTitle["tasks"][0].value("id", "") == "task_fin_2",
              "102-3: TaskList query matches task title case-insensitively");
        const nlohmann::json tqIntent = nlohmann::json::parse(tm.TaskList("", 0, err, -1, 0, "", "betaintent"), nullptr, false);
        Check(tqIntent["tasks"].size() == 1 && tqIntent["tasks"][0].value("id", "") == "task_fin_4",
              "102-3: TaskList query matches task intent case-insensitively");
        const nlohmann::json tqDir = nlohmann::json::parse(tm.TaskList("", 0, err, -1, 0, "", "gammadirection"), nullptr, false);
        Check(tqDir["tasks"].size() == 1 && tqDir["tasks"][0].value("id", "") == "task_unfin_dir",
              "102-3: TaskList query matches direction title case-insensitively");

        // TaskQueueList: 5 finished (cancelled) jobs + 2 unfinished (pending) jobs
        for (int i = 1; i <= 5; ++i) {
            const std::string jid = "tq_fin_" + std::to_string(i);
            const std::string sum = (i == 3) ? "Delta Job Summary" : ("Job " + std::to_string(i));
            const std::string tid = (i == 2) ? "task_unfin_open" : "";
            const std::string spec = "[{\"id\":\"" + jid + "\",\"command\":\"cmd /c exit 0\",\"summary\":\"" + sum + "\",\"timeoutSec\":30}]";
            Check(JsonGetBool(tm.TaskQueueAdd("q1023", spec, 0, "", err, "", tid), "ok", false),
                  "102-3: TaskQueueAdd " + jid);
            Check(JsonGetBool(tm.TaskQueueCancel(jid, err, "done"), "ok", false),
                  "102-3: TaskQueueCancel " + jid);
        }
        Check(JsonGetBool(tm.TaskQueueAdd("q1023",
                                          R"([{"id":"tq_pend_1","command":"cmd /c exit 0","summary":"Pending 1","timeoutSec":30},{"id":"tq_pend_2","command":"cmd /c exit 0","summary":"Pending 2","timeoutSec":30}])",
                                          0, "", err, "", "task_unfin_dir"),
                          "ok", false),
              "102-3: TaskQueueAdd unfinished jobs");

        const nlohmann::json jlDef = nlohmann::json::parse(
            tm.TaskQueueList("q1023", "", 0, err, "", "", false, "", -1), nullptr, false);
        Check(jlDef.value("ok", false) && jlDef["jobs"].size() == 5 &&
                  jlDef.value("more", false) == true &&
                  jlDef.value("remaining", int64_t(-1)) == 2 &&
                  !jlDef.value("next_before", std::string()).empty(),
              "102-3: TaskQueueList default limit (3) returns 2 unfinished + 3 finished with more=true");

        const nlohmann::json jlAll = nlohmann::json::parse(
            tm.TaskQueueList("q1023", "", 0, err, "", "", false, "", 0), nullptr, false);
        Check(jlAll.value("ok", false) && jlAll["jobs"].size() == 7 &&
                  jlAll.value("more", true) == false,
              "102-3: TaskQueueList finishedLimit=0 (--all) returns all 7 jobs");

        std::vector<std::string> pagedJobs;
        std::string jCursor;
        int jPages = 0;
        while (true) {
            const nlohmann::json page = nlohmann::json::parse(
                tm.TaskQueueList("q1023", "", 0, err, "", "", false, "", 2, jCursor), nullptr, false);
            Check(page.value("ok", false), "102-3: TaskQueueList page ok");
            for (const auto& j : page["jobs"]) {
                const std::string st = j.value("state", "");
                if (st == "cancelled" || st == "succeeded" || st == "closed" || st == "takenOver") {
                    pagedJobs.push_back(j.value("id", ""));
                }
            }
            ++jPages;
            if (!page.value("more", false)) break;
            jCursor = page.value("next_before", "");
            if (jPages > 10) break;
        }
        std::set<std::string> uniqueJobs(pagedJobs.begin(), pagedJobs.end());
        Check(jPages == 3 && pagedJobs.size() == 5 && uniqueJobs.size() == 5,
              "102-3: TaskQueueList before pagination returns all 5 finished jobs across 3 pages without overlap");

        const nlohmann::json jqId = nlohmann::json::parse(
            tm.TaskQueueList("q1023", "", 0, err, "", "", false, "", 0, "", "TQ_FIN_1"), nullptr, false);
        Check(jqId["jobs"].size() == 1 && jqId["jobs"][0].value("id", "") == "tq_fin_1",
              "102-3: TaskQueueList query matches job id case-insensitively");
        const nlohmann::json jqSum = nlohmann::json::parse(
            tm.TaskQueueList("q1023", "", 0, err, "", "", false, "", 0, "", "delta job"), nullptr, false);
        Check(jqSum["jobs"].size() == 1 && jqSum["jobs"][0].value("id", "") == "tq_fin_3",
              "102-3: TaskQueueList query matches job summary case-insensitively");
        const nlohmann::json jqTask = nlohmann::json::parse(
            tm.TaskQueueList("q1023", "", 0, err, "", "", false, "", 0, "", "open needle"), nullptr, false);
        Check(jqTask["jobs"].size() == 1 && jqTask["jobs"][0].value("id", "") == "tq_fin_2",
              "102-3: TaskQueueList query matches parent task title case-insensitively");

        SetDataDirectoryOverride(dir);
    }

    // --- 106-1: Hancho-written notes are English and carry data; non-English summary warns ---
    {
        const std::wstring streakDir = dir + L"\\streak1061";
        CreateDirectoryW(streakDir.c_str(), nullptr);
        SetDataDirectoryOverride(streakDir);

        ProcessManager streakPm;
        TaskQueueManager streakTqm;
        streakTqm.SetProcessManager(&streakPm);
        streakPm.SetProcessFinishedCallback([&streakTqm](int pid, int ec, const std::string& kind) {
            streakTqm.OnProcessFinished(pid, ec, kind);
        });

        // Three failed attempts in a row write the failure_streak note.
        std::string streakJobs = R"([{"id":"STREAK","command":"cmd /c exit 1","summary":"streak job",
            "timeoutSec":30,"maxAttempts":3}])";
        Check(JsonGetBool(streakTqm.TaskQueueAdd("streakq", streakJobs, 0, "", err), "ok", false),
              "106-1: streak job added: " + err);
        Check(WaitForState(streakTqm, "STREAK", "failed", 60000), "106-1: streak job failed");

        const std::wstring notesPath = Utf8ToWide(memory::MemoryDirectoryUtf8()) + L"\\notes.jsonl";
        nlohmann::json streakNote;
        for (int attempt = 0; attempt < 100 && streakNote.is_null(); ++attempt) {
            std::istringstream lines(ReadFileUtf8Wide(notesPath));
            std::string line;
            while (std::getline(lines, line)) {
                nlohmann::json n = nlohmann::json::parse(line, nullptr, false);
                if (n.is_object() && n.contains("data") && n["data"].is_object() &&
                    n["data"].value("kind", std::string()) == "failure_streak") {
                    streakNote = n;
                    break;
                }
            }
            if (streakNote.is_null()) Sleep(100);
        }
        Check(!streakNote.is_null(), "106-1: auto-note for the failure streak is written");
        if (!streakNote.is_null()) {
            const std::string noteText = streakNote.value("text", std::string());
            Check(!IsNonEnglishText(noteText) && noteText.find("failed 3 times in a row") != std::string::npos,
                  "106-1: auto-note text is English: " + noteText);
            Check(streakNote["data"].value("failureClass", std::string()) == "exit_nonzero",
                  "106-1: auto-note data carries failureClass");
            Check(streakNote["data"].value("job", std::string()) != "",
                  "106-1: auto-note data carries the job name");
        }

        streakPm.SetProcessFinishedCallback(nullptr);
        streakTqm.ShutdownTaskQueueManager();
        SetDataDirectoryOverride(dir);

        // The warning helper: a Japanese summary/title is reported, an English one is not.
        Check(IsNonEnglishText("ひらがな") && IsNonEnglishText("カタカナ") && IsNonEnglishText("漢字") &&
              IsNonEnglishText("한국어") && !IsNonEnglishText("Café résumé, build 3/3"),
              "106-1: IsNonEnglishText detects kana, kanji and hangul only");
        const std::string jpResp = AppendNonEnglishWarnings(
            R"({"ok":true})", R"({"taskqueue":"q","jobs":[{"id":"J","summary":"ビルドを実行"}]})");
        const nlohmann::json jp = nlohmann::json::parse(jpResp, nullptr, false);
        Check(jp.is_object() && jp.value("ok", false) && jp.contains("warnings") &&
              jp["warnings"].is_array() && jp["warnings"].size() == 1 &&
              jp["warnings"][0].get<std::string>() == "summary is not English: ビルドを実行",
              "106-1: a Japanese job summary adds a warning: " + jpResp);
        const std::string enResp = AppendNonEnglishWarnings(
            R"({"ok":true})", R"({"taskqueue":"q","jobs":[{"id":"J","summary":"build the project"}]})");
        Check(enResp == R"({"ok":true})", "106-1: an English job summary adds no warning");
        const std::string titleResp = AppendNonEnglishWarnings(
            R"({"ok":true})", R"({"title":"修正","summary":"fix it"})");
        Check(titleResp.find("title is not English") != std::string::npos &&
              titleResp.find("summary is not English") == std::string::npos,
              "106-1: a Japanese title is reported and an English summary is not");
    }

    // --- 102-7: legacy implicit directions, task state and bulk migration ---
    {
        const std::wstring legacyDir = dir + L"\\legacy_102_7";
        std::filesystem::remove_all(legacyDir);
        std::filesystem::create_directories(legacyDir);
        SetDataDirectoryOverride(legacyDir);
        // Pre-0.10 queue files have no direction_id; each failed job becomes an implicit direction.
        WriteFileAtomicWide(TaskQueueManager::GetTaskQueueFileWide("legacy1027"),
            R"({"name":"legacy1027","concurrency":1,"jobs":[
              {"id":"legacy-old","summary":"old failure","command":"cmd /c exit 1","state":"failed",
               "timeout_sec":30,"max_attempts":1,"updated_at":"2026-01-01 10:00:00",
               "attempts":[{"n":1,"start":"2026-01-01 09:59:00","end":"2026-01-01 10:00:00","exit_code":1}]},
              {"id":"legacy-new","summary":"new failure","command":"cmd /c exit 1","state":"failed",
               "timeout_sec":30,"max_attempts":1,"updated_at":"2026-11-01 10:00:00",
               "attempts":[{"n":1,"start":"2026-11-01 09:59:00","end":"2026-11-01 10:00:00","exit_code":1}]}
            ]})");
        auto parse = [](const std::string& s) { return nlohmann::json::parse(s, nullptr, false); };
        TaskQueueManager tm;
        std::string err;

        Check(tm.DirectionState("job:legacy-old").value("state", std::string()) == "failed" &&
              tm.TaskState("legacy-old").value("state", std::string()) == "failed",
              "102-7: a legacy failed job is a failed implicit direction and task");

        const nlohmann::json bulk = parse(tm.DirectionCloseMany(
            "failed", "2026-06-01 00:00:00", "migrate old failures", err));
        Check(bulk.value("ok", false) && bulk.value("closed", int64_t(-1)) == 1 &&
              bulk["ids"].is_array() && bulk["ids"][0] == "job:legacy-old",
              "102-7: bulk close honours state and before and closes only the old failure");
        Check(tm.DirectionState("job:legacy-old").value("state", std::string()) == "closed" &&
              tm.TaskState("legacy-old").value("state", std::string()) == "succeeded" &&
              tm.TaskState("legacy-old").value("closedDirections", 0) == 1,
              "102-7: a closed implicit direction finishes its task without failing it");
        Check(tm.DirectionState("job:legacy-new").value("state", std::string()) == "failed" &&
              tm.TaskState("legacy-new").value("state", std::string()) == "failed",
              "102-7: a newer failed direction is left for a decision");

        const nlohmann::json decision = {{"candidateId", "ignore"}, {"result", "Closed direction."},
                                         {"reason", "reviewed by hand"}, {"by", "human"}};
        const nlohmann::json one = parse(tm.DirectionClose("job:legacy-new", "ignored",
                                                           "reviewed by hand", err, decision));
        nlohmann::json record;
        Check(one.value("ok", false) && tm.DirectionGet("job:legacy-new", record) &&
              record["closed"].value("result", std::string()) == "ignored" &&
              record["closed"].value("reason", std::string()) == "reviewed by hand" &&
              record["closed"]["decision"].value("candidateId", std::string()) == "ignore",
              "102-7: closing a direction stores the decision result and reason");
        Check(tm.TaskState("legacy-new").value("state", std::string()) == "succeeded",
              "102-7: closing the last failing direction finishes the task");
        const nlohmann::json again = parse(tm.DirectionCloseMany(
            "failed", "", "migrate remaining failures", err));
        Check(again.value("closed", int64_t(-1)) == 0,
              "102-7: bulk close skips directions that are already decided and closed");

        const nlohmann::json delta = parse(tm.TaskQueueChanges(0, false, err));
        bool closedInChanges = false;
        for (const auto& d : delta.value("directions", nlohmann::json::array())) {
            if (d.value("id", std::string()) == "job:legacy-old" &&
                d.value("state", std::string()) == "closed") closedInChanges = true;
        }
        Check(closedInChanges,
              "102-7/102-8: a closed direction is reported by taskqueue_changes");
        SetDataDirectoryOverride(dir);
    }

    // Deterministic why-open reasons (doc/task-open-why-card-plan.md).
    {
        const std::wstring whyDir = dir + L"\\openwhy";
        CreateDirectoryW(whyDir.c_str(), nullptr);
        SetDataDirectoryOverride(whyDir);
        const std::string taskId = "task_openwhy";
        const std::string tqName = "openwhyq";
        nlohmann::json fixture = {
            {"name", tqName}, {"concurrency", 1}, {"paused", true}, {"version", 1},
            {"notify_file", ""}, {"max_timeout_sec", 7200}, {"default_max_attempts", 2},
            {"jobs", nlohmann::json::array()}
        };
        auto fixtureJob = [&](const std::string& id, const std::string& state,
                              const nlohmann::json& extra) {
            nlohmann::json j = {
                {"id", id}, {"taskqueue", tqName}, {"summary", "why job " + id},
                {"command", "cmd /c exit 0"}, {"timeout_sec", 30}, {"max_attempts", 1},
                {"state", state}, {"task_id", taskId}
            };
            if (extra.is_object()) {
                for (auto it = extra.begin(); it != extra.end(); ++it) j[it.key()] = it.value();
            }
            return j;
        };
        nlohmann::json deps = nlohmann::json::array();
        deps.push_back({{"id", "OW_FAILED"}, {"on", "success"}});
        fixture["jobs"].push_back(fixtureJob("OW_FAILED", "failed", nlohmann::json::object()));
        fixture["jobs"].push_back(fixtureJob(
            "OW_BLOCKED", "blocked",
            nlohmann::json{{"blocked_by", "OW_FAILED"}, {"depends_on", deps}}));
        fixture["jobs"].push_back(fixtureJob(
            "OW_PERMIT", "waitingForPermit",
            nlohmann::json{{"hold_reason", "permit denied"}, {"retry_at_ms", 1234567890}}));
        fixture["jobs"].push_back(fixtureJob("OW_TASK_BLOCK", "blocked", nlohmann::json{{"blocked_by", "task_9"}, {"depends_on", nlohmann::json::array({{{"id", "task_9"}, {"on", "success"}}})}})); WriteFileAtomicWide(TaskQueueManager::GetTaskQueueFileWide(tqName), fixture.dump(2));

        TaskQueueManager tm;
        ProcessManager pm;
        tm.SetProcessManager(&pm);
        auto parse = [](const std::string& s) { return nlohmann::json::parse(s, nullptr, false); };
        std::string e;
        Check(parse(tm.TaskCreate("Open why task", "", taskId, "", e, kFallbackParams)).value("ok", false),
              "why: task created");
        const nlohmann::json c1 = parse(tm.CardAdd(taskId, "OW-1", "Card 1", "body", {},
                                                   "", kFallbackParams, "", e));
        const nlohmann::json c2 = parse(tm.CardAdd(taskId, "OW-2", "Card 2", "body", {},
                                                   "", kFallbackParams, "", e));
        const nlohmann::json c3 = parse(tm.CardAdd(taskId, "OW-3", "Card 3", "body", {"OW-2"},
                                                   "", kFallbackParams, "", e));
        Check(c1.value("ok", false) && c2.value("ok", false) && c3.value("ok", false),
              "why: three cards added");
        const std::string oldDir = c1.value("directionId", std::string());
        const std::string newDir = c2.value("directionId", std::string());
        Check(tm.DirectionSetRedo(oldDir, newDir, "rescue", e), "why: first direction superseded");

        const nlohmann::json shown1 = parse(tm.TaskShow(taskId, 0, e));
        const nlohmann::json shown2 = parse(tm.TaskShow(taskId, 0, e));
        const auto why1 = shown1.value("why", nlohmann::json::array());
        const auto why2 = shown2.value("why", nlohmann::json::array());
        Check(shown1.value("ok", false) && why1.is_array(), "why: TaskShow returns a why array");
        Check(why1.dump() == why2.dump(), "why: repeated TaskShow calls are byte-identical");
        auto has = [&why1](const std::string& kind, const std::string& id) {
            for (const auto& entry : why1) {
                if (entry.value("kind", std::string()) == kind &&
                    entry.value("id", std::string()) == id) return true;
            }
            return false;
        };
        Check(has("planned_direction", newDir), "why: planned direction is reported");
        Check(has("card_waiting_for", "OW-3"), "why: card waiting for a dependency is reported");
        Check(has("blocked_job", "OW_BLOCKED"), "why: blocked job is reported");
        Check(has("waiting_for_permit", "OW_PERMIT"), "why: waitingForPermit job is reported");
        Check(has("superseded_run", oldDir), "why: superseded direction is reported");
        bool blockedBy = false, permitDetail = false, waitingFor = false;
        for (const auto& entry : why1) {
            const std::string kind = entry.value("kind", std::string());
            const std::string id = entry.value("id", std::string());
            if (kind == "blocked_job" && id == "OW_BLOCKED") {
                blockedBy = entry.value("jobId", std::string()) == "OW_FAILED";
            } else if (kind == "waiting_for_permit" && id == "OW_PERMIT") {
                permitDetail = entry.value("holdReason", std::string()) == "permit denied" &&
                               entry.value("retryAtMs", int64_t(0)) == 1234567890;
            } else if (kind == "card_waiting_for" && id == "OW-3") {
                waitingFor = entry.value("waitingFor", std::string()) == "OW-2";
            }
        }
        Check(blockedBy, "why: blocked job records its jobId"); bool taskIdField = false; for (const auto& entry : why1) { if (entry.value("kind", std::string()) == "blocked_job" && entry.value("id", std::string()) == "OW_TASK_BLOCK") taskIdField = entry.value("taskId", std::string()) == "task_9"; } Check(taskIdField, "why: task-id blocker is recorded as taskId");
        Check(permitDetail, "why: waitingForPermit job records holdReason and retryAtMs");
        Check(waitingFor, "why: card_waiting_for records the unsatisfied dependency");
        size_t sorted = 0;
        for (size_t i = 1; i < why1.size(); ++i) {
            const std::string prev = why1[i - 1].value("kind", std::string()) + "/" +
                                     why1[i - 1].value("id", std::string()) + "/" +
                                     why1[i - 1].value("detail", std::string());
            const std::string cur = why1[i].value("kind", std::string()) + "/" +
                                    why1[i].value("id", std::string()) + "/" +
                                    why1[i].value("detail", std::string());
            if (prev < cur) ++sorted;
        }
        Check(why1.size() >= 5 && sorted + 1 == why1.size(), "why: entries are sorted by kind/id/detail");
        tm.ShutdownTaskQueueManager();
        tm.SetProcessManager(nullptr);
        SetDataDirectoryOverride(dir);
    }

    // DirectionMove: reassign a direction and its live jobs to another open task.
    {
        const std::wstring moveDir = PathJoinWide(dir, L"dir_move");
        std::filesystem::remove_all(moveDir);
        std::filesystem::create_directories(moveDir);
        SetDataDirectoryOverride(moveDir);
        ProcessManager movePm;
        TaskQueueManager moveTm;
        moveTm.SetProcessManager(&movePm);
        std::string err;
        const nlohmann::json ta = nlohmann::json::parse(
            moveTm.TaskCreate("move task A", "", "task_move_a", "", err, kFallbackParams), nullptr, false);
        const nlohmann::json tb = nlohmann::json::parse(
            moveTm.TaskCreate("move task B", "", "task_move_b", "", err, kFallbackParams), nullptr, false);
        Check(ta.value("ok", false) && tb.value("ok", false), "move: two open tasks created");
        const nlohmann::json card = nlohmann::json::parse(
            moveTm.CardAdd("task_move_a", "MV-1", "Move me", "body", {}, "", kFallbackParams, "{}", err),
            nullptr, false);
        const std::string dirId = card.value("directionId", std::string());
        Check(card.value("ok", false) && !dirId.empty(), "move: card direction added to task A");
        const std::string jobJson = R"({"id":"mv-job-1","summary":"move job","command":"cmd /c echo ok","timeout_sec":30,"max_attempts":1,"paused":true,"task_id":"task_move_a","direction_id":")" + dirId + "\"}";
        const nlohmann::json addJob = nlohmann::json::parse(
            moveTm.AddBtJob("mvq", jobJson, TaskQueueBtRef{"move-bt", "mv-node", 1}, err),
            nullptr, false);
        Check(addJob.value("ok", false), "move: live job attached to the direction");
        auto containsDir = [](const nlohmann::json& list, const std::string& id) {
            if (!list.is_object() || !list.contains("directions")) return false;
            for (const auto& d : list["directions"]) {
                if (d.value("id", std::string()) == id) return true;
            }
            return false;
        };
        const nlohmann::json moved = nlohmann::json::parse(
            moveTm.DirectionMove(dirId, "task_move_b", err), nullptr, false);
        Check(moved.value("ok", false) && moved.value("id", std::string()) == dirId &&
                  moved.value("taskId", std::string()) == "task_move_b" &&
                  moved.value("fromTaskId", std::string()) == "task_move_a",
              "move: DirectionMove reports the old and new task ids");
        const nlohmann::json listA = nlohmann::json::parse(
            moveTm.DirectionList("task_move_a", "", 0, err), nullptr, false);
        const nlohmann::json listB = nlohmann::json::parse(
            moveTm.DirectionList("task_move_b", "", 0, err), nullptr, false);
        Check(!containsDir(listA, dirId), "move: task A no longer lists the direction");
        Check(containsDir(listB, dirId), "move: task B lists the direction");
        const nlohmann::json job = ParseJobJson(moveTm.TaskQueueGet("mv-job-1", false, 0, err));
        Check(job.value("task_id", std::string()) == "task_move_b" &&
                  job.value("direction_id", std::string()) == dirId,
              "move: the live job now belongs to task B with its lineage intact");
        const nlohmann::json showA = nlohmann::json::parse(
            moveTm.TaskShow("task_move_a", 50, err), nullptr, false);
        const nlohmann::json showB = nlohmann::json::parse(
            moveTm.TaskShow("task_move_b", 50, err), nullptr, false);
        bool loggedOld = false, loggedNew = false;
        for (const auto& entry : showA.value("log", nlohmann::json::array())) {
            if (entry.value("kind", std::string()) == "direction_moved") loggedOld = true;
        }
        for (const auto& entry : showB.value("log", nlohmann::json::array())) {
            if (entry.value("kind", std::string()) == "direction_moved") loggedNew = true;
        }
        Check(loggedOld && loggedNew, "move: both tasks log direction_moved");
        const nlohmann::json again = nlohmann::json::parse(
            moveTm.DirectionMove(dirId, "task_move_b", err), nullptr, false);
        Check(again.value("ok", false) && again.value("unchanged", false),
              "move: moving to the same task is a no-op");
        moveTm.ShutdownTaskQueueManager();
        moveTm.SetProcessManager(nullptr);
        SetDataDirectoryOverride(dir);
    }

    // TaskQueueMoveToTask: reassign a standalone job to an open task.
    {
        const std::wstring jobMoveDir = PathJoinWide(dir, L"job_move");
        std::filesystem::remove_all(jobMoveDir);
        std::filesystem::create_directories(jobMoveDir);
        SetDataDirectoryOverride(jobMoveDir);
        ProcessManager jobMovePm;
        TaskQueueManager jobMoveTm;
        jobMoveTm.SetProcessManager(&jobMovePm);
        std::string err;
        const nlohmann::json target = nlohmann::json::parse(
            jobMoveTm.TaskCreate("job move target", "", "task_job_move_target", "", err, kFallbackParams), nullptr, false);
        Check(target.value("ok", false), "job move: target task created");
        const std::string jobId = "jm-standalone-1";
        const std::string jobs = R"([{"id":")" + jobId +
                                 R"(","command":"cmd /c exit 0","summary":"standalone","timeout_sec":30,"max_attempts":1,"hidden":true}])";
        // Create the queue with one job, then pause it, so the moved job stays pending and its state
        // cannot change between the snapshots below (a worker could otherwise run it in between).
        Check(JsonGetBool(jobMoveTm.TaskQueueAdd("jmq",
              R"([{"id":"jm-init","command":"cmd /c exit 0","summary":"init","timeoutSec":30,"maxAttempts":1}])",
              0, "", err), "ok", false), "job move: queue created");
        Check(JsonGetBool(jobMoveTm.TaskQueuePause("jmq", true, err), "ok", false), "job move: queue paused: " + err);
        Check(JsonGetBool(jobMoveTm.TaskQueueAdd("jmq", jobs, 1, "", err), "ok", false),
              "job move: standalone job added");
        const nlohmann::json before = ParseJobJson(jobMoveTm.TaskQueueGet(jobId, false, 0, err));
        Check(before.value("task_id", std::string()).empty(), "job move: standalone job has no task_id");
        Check(before.value("direction_id", std::string()).empty(),
              "job move: hidden standalone job has no direction_id");
        const std::string beforeState = before.value("state", std::string());
        const std::string beforeQueue = before.value("taskqueue", std::string());
        const size_t beforeAttempts = before.value("attempts", nlohmann::json::array()).size();

        const nlohmann::json moved = nlohmann::json::parse(
            jobMoveTm.TaskQueueMoveToTask(jobId, "task_job_move_target", err), nullptr, false);
        Check(moved.value("ok", false) && moved.value("id", std::string()) == jobId &&
                  moved.value("taskId", std::string()) == "task_job_move_target" &&
                  moved.value("fromTaskId", std::string()).empty(),
              "job move: response reports the old and new task ids");
        const nlohmann::json after = ParseJobJson(jobMoveTm.TaskQueueGet(jobId, false, 0, err));
        Check(after.value("task_id", std::string()) == "task_job_move_target",
              "job move: taskqueue get reports the new task_id");
        Check(after.value("state", std::string()) == beforeState &&
                  after.value("taskqueue", std::string()) == beforeQueue &&
                  after.value("attempts", nlohmann::json::array()).size() == beforeAttempts,
              "job move: state, queue and attempts are unchanged");
        const nlohmann::json show = nlohmann::json::parse(
            jobMoveTm.TaskShow("task_job_move_target", 50, err), nullptr, false);
        bool inTask = false;
        for (const auto& j : show.value("jobs", nlohmann::json::array())) {
            if (j.value("id", std::string()) == jobId) inTask = true;
        }
        Check(inTask, "job move: task show now lists the job");
        bool logged = false;
        for (const auto& e : show.value("log", nlohmann::json::array())) {
            if (e.value("kind", std::string()) == "job_moved" && e.value("job", std::string()) == jobId) {
                logged = true;
            }
        }
        Check(logged, "job move: the target task logs job_moved");
        const nlohmann::json oldImplicit = nlohmann::json::parse(
            jobMoveTm.TaskQueueList("", "", 0, err, "", "", false, jobId), nullptr, false);
        Check(oldImplicit.value("ok", false) &&
                  oldImplicit.value("jobs", nlohmann::json::array()).empty(),
              "job move: the old implicit task no longer contains the job");

        const nlohmann::json again = nlohmann::json::parse(
            jobMoveTm.TaskQueueMoveToTask(jobId, "task_job_move_target", err), nullptr, false);
        Check(again.value("ok", false) && again.value("unchanged", false),
              "job move: moving to the same task is a no-op");
        const nlohmann::json unknown = nlohmann::json::parse(
            jobMoveTm.TaskQueueMoveToTask(jobId, "task_job_move_missing", err), nullptr, false);
        Check(!unknown.value("ok", true), "job move: unknown target task is rejected");
        Check(nlohmann::json::parse(
                  jobMoveTm.TaskCreate("job move closed", "", "task_job_move_closed", "", err, kFallbackParams),
                  nullptr, false).value("ok", false), "job move: task to close created");
        Check(JsonGetBool(jobMoveTm.TaskClose("task_job_move_closed", "succeeded", "done", err), "ok", false),
              "job move: task closed");
        const nlohmann::json closed = nlohmann::json::parse(
            jobMoveTm.TaskQueueMoveToTask(jobId, "task_job_move_closed", err), nullptr, false);
        Check(!closed.value("ok", true), "job move: closed target task is rejected");
        const std::string visibleJob = R"([{"id":"jm-visible-1","summary":"visible","command":"cmd /c exit 0","timeout_sec":30,"max_attempts":1}])";
        const bool visibleAdded = JsonGetBool(jobMoveTm.TaskQueueAdd("jmq", visibleJob, 1, "", err, "",
                                                                     "task_job_move_target"), "ok", false);
        Check(visibleAdded, "job move: visible job added with an implicit direction");
        const nlohmann::json visibleMove = nlohmann::json::parse(
            jobMoveTm.TaskQueueMoveToTask("jm-visible-1", "task_job_move_target", err), nullptr, false);
        Check(!visibleMove.value("ok", true) && err.find("direction move") != std::string::npos,
              "job move: jobs with a direction are rejected with a direction move hint");
        const std::string btJob = R"({"id":"jm-bt-1","summary":"bt","command":"cmd /c exit 0","timeout_sec":30,"max_attempts":1})";
        Check(JsonGetBool(jobMoveTm.AddBtJob("jmq", btJob, TaskQueueBtRef{"jm-bt", "node", 1}, err), "ok", false),
              "job move: BT job added");
        const nlohmann::json btMove = nlohmann::json::parse(
            jobMoveTm.TaskQueueMoveToTask("jm-bt-1", "task_job_move_target", err), nullptr, false);
        Check(!btMove.value("ok", true) && err.find("direction move") != std::string::npos,
              "job move: BT jobs are rejected with a direction move hint");
        jobMoveTm.ShutdownTaskQueueManager();
        jobMoveTm.SetProcessManager(nullptr);
        SetDataDirectoryOverride(dir);
    }

    // Direction CRUD (create/update/delete), audit/task logs, and standby display state
    {
        const std::wstring crudDir = PathJoinWide(dir, L"dir_crud");
        std::filesystem::remove_all(crudDir);
        std::filesystem::create_directories(crudDir);
        SetDataDirectoryOverride(crudDir);
        ProcessManager crudPm;
        TaskQueueManager crudTm;
        crudTm.SetProcessManager(&crudPm);
        crudPm.SetProcessFinishedCallback([&crudTm](int pid, int ec, const std::string& kind) {
            crudTm.OnProcessFinished(pid, ec, kind);
        });
        std::string crudErr;

        // 1. Display state distinction: planned card vs waiting card vs bt_register standby vs continued
        {
            const std::vector<nlohmann::json> tasks = {
                {{"id", "task_disp"}, {"title", "Disp Task"}, {"state", "open"}}
            };
            const std::vector<nlohmann::json> dirs = {
                {{"id", "dir_card_plan"}, {"taskId", "task_disp"}, {"kind", "card"}, {"state", "planned"},
                 {"card", {{"number", "1-1"}, {"title", "Planned Card"}}}},
                {{"id", "dir_card_wait"}, {"taskId", "task_disp"}, {"kind", "card"}, {"state", "planned"},
                 {"waitingFor", {"1-1"}},
                 {"card", {{"number", "1-2"}, {"title", "Waiting Card"}}}},
                {{"id", "dir_bt_standby"}, {"taskId", "task_disp"}, {"kind", "bt"}, {"btId", "bt_reg_1"},
                 {"title", "Registered BT"}, {"state", "planned"}},
                {{"id", "dir_sup"}, {"taskId", "task_disp"}, {"kind", "bt"}, {"btId", "bt_old"},
                 {"title", "Old BT"}, {"state", "failed"}, {"supersededBy", "dir_bt_standby"}}
            };
            std::unordered_map<std::string, bool> ov;
            std::unordered_set<std::string> all;
            TaskViewCounts cnt;
            auto rows = BuildTaskDisplayRows({}, tasks, true, ov, all, cnt, 8, dirs);
            std::unordered_map<std::string, std::string> dispById;
            for (const auto& r : rows) {
                if (r.kind == TaskDisplayRowKind::DirectionHeading) {
                    dispById[r.directionId] = DirectionDisplayState(r);
                }
            }
            Check(dispById["dir_card_plan"] == "planned", "display state: planned card stays planned");
            Check(dispById["dir_card_wait"] == "waiting", "display state: waiting card shows waiting");
            Check(dispById["dir_bt_standby"] == "standby", "display state: bt_register planned BT shows standby");
            Check(dispById["dir_sup"] == "continued", "display state: superseded direction shows continued");

            // TaskListRowKindFor: unified row color keys for TaskHeading / DirectionHeading / Job.
            {
                auto jobRow = [](const std::string& state) {
                    TaskDisplayRow r;
                    r.kind = TaskDisplayRowKind::Job;
                    r.jobJson = nlohmann::json{{"state", state}};
                    return r;
                };
                Check(TaskListRowKindFor(jobRow("waiting")) == "planned", "row kind: Job waiting -> planned");
                Check(TaskListRowKindFor(jobRow("pending")) == "planned", "row kind: Job pending -> planned");
                Check(TaskListRowKindFor(jobRow("planned")) == "planned", "row kind: Job planned -> planned");
                Check(TaskListRowKindFor(jobRow("running")) == "running", "row kind: Job running -> running");
                Check(TaskListRowKindFor(jobRow("paused")) == "paused", "row kind: Job paused -> paused");
                Check(TaskListRowKindFor(jobRow("running"), "", true) == "paused",
                      "row kind: Job jobPaused=true -> paused");
                Check(TaskListRowKindFor(jobRow("failed"), "timed_out") == "timeout",
                      "row kind: Job failed+timed_out -> timeout");
                Check(TaskListRowKindFor(jobRow("failed"), "idle_timed_out") == "timeout",
                      "row kind: Job failed+idle_timed_out -> timeout");
                Check(TaskListRowKindFor(jobRow("failed"), "startup_timed_out") == "timeout",
                      "row kind: Job failed+startup_timed_out -> timeout");
                Check(TaskListRowKindFor(jobRow("failed"), "nonzero_exit") == "failed",
                      "row kind: Job failed+nonzero_exit -> failed");
                Check(TaskListRowKindFor(jobRow("succeeded")) == "succeeded", "row kind: Job succeeded -> succeeded");
                Check(TaskListRowKindFor(jobRow("blocked")) == "blocked", "row kind: Job blocked -> blocked");
                Check(TaskListRowKindFor(jobRow("cancelled")) == "cancelled", "row kind: Job cancelled -> cancelled");
                Check(TaskListRowKindFor(jobRow("closed")) == "closed", "row kind: Job closed -> closed");
                Check(TaskListRowKindFor(jobRow("takenOver")) == "takenOver", "row kind: Job takenOver -> takenOver");
                Check(TaskListRowKindFor(jobRow("waitingForPermit")) == "waitingForPermit",
                      "row kind: Job waitingForPermit -> waitingForPermit");
                Check(TaskListRowKindFor(jobRow("waitingForUser")) == "waitingForUser",
                      "row kind: Job waitingForUser -> waitingForUser");
                Check(TaskListRowKindFor(jobRow(kBtWaitLlmSupervisor)) == "waitingForLlm",
                      "row kind: Job waitForLLM(SV) -> waitingForLlm");
                Check(TaskListRowKindFor(jobRow(kBtWaitLlmAuto)) == "waitingForLlm",
                      "row kind: Job waitForLLM(Auto) -> waitingForLlm");

                auto dirRow = [](const std::string& state, const std::string& result,
                                 const std::string& supersededBy, bool isCard,
                                 const std::string& kind, std::vector<std::string> waitingFor) {
                    TaskDisplayRow r;
                    r.kind = TaskDisplayRowKind::DirectionHeading;
                    r.directionState = state;
                    r.directionResult = result;
                    r.supersededBy = supersededBy;
                    r.isCard = isCard;
                    r.directionKind = kind;
                    r.waitingFor = std::move(waitingFor);
                    return r;
                };
                Check(TaskListRowKindFor(dirRow("closed", "failed", "", true, "card", {})) == "failed",
                      "row kind: DirectionHeading closed+failed -> failed");
                Check(TaskListRowKindFor(dirRow("closed", "succeeded", "", true, "card", {})) == "succeeded",
                      "row kind: DirectionHeading closed+succeeded -> succeeded");
                Check(TaskListRowKindFor(dirRow("closed", "cancelled", "", true, "card", {})) == "cancelled",
                      "row kind: DirectionHeading closed+cancelled -> cancelled");
                Check(TaskListRowKindFor(dirRow("failed", "", "dir_2", true, "card", {})) == "taskHeading",
                      "row kind: DirectionHeading superseded -> taskHeading");
                Check(TaskListRowKindFor(dirRow("planned", "", "", false, "bt", {})) == "standby",
                      "row kind: DirectionHeading bt standby -> standby");
                Check(TaskListRowKindFor(dirRow("planned", "", "", true, "card", {"C-1"})) == "planned",
                      "row kind: DirectionHeading planned+waitingFor -> planned");
                Check(TaskListRowKindFor(dirRow("running", "", "", true, "card", {})) == "running",
                      "row kind: DirectionHeading running -> running");
                Check(TaskListRowKindFor(dirRow("succeeded", "", "", true, "card", {})) == "succeeded",
                      "row kind: DirectionHeading succeeded -> succeeded");
                Check(TaskListRowKindFor(dirRow("failed", "", "", true, "card", {})) == "failed",
                      "row kind: DirectionHeading failed -> failed");
                Check(TaskListRowKindFor(dirRow("paused", "", "", true, "card", {})) == "paused",
                      "row kind: DirectionHeading paused -> paused");
                Check(TaskListRowKindFor(dirRow("takenOver", "", "", true, "card", {})) == "takenOver",
                      "row kind: DirectionHeading takenOver -> takenOver");

                auto taskRow = [](const std::string& state) {
                    TaskDisplayRow r;
                    r.kind = TaskDisplayRowKind::TaskHeading;
                    r.taskState = state;
                    return r;
                };
                Check(TaskListRowKindFor(taskRow("open")) == "taskOpen", "row kind: TaskHeading open -> taskOpen");
                Check(TaskListRowKindFor(taskRow("running")) == "running", "row kind: TaskHeading running -> running");
                Check(TaskListRowKindFor(taskRow("paused")) == "paused", "row kind: TaskHeading paused -> paused");
                Check(TaskListRowKindFor(taskRow("failed")) == "failed", "row kind: TaskHeading failed -> failed");
                Check(TaskListRowKindFor(taskRow("succeeded")) == "succeeded", "row kind: TaskHeading succeeded -> succeeded");
                Check(TaskListRowKindFor(taskRow("cancelled")) == "cancelled", "row kind: TaskHeading cancelled -> cancelled");
                Check(TaskListRowKindFor(taskRow("closed")) == "closed", "row kind: TaskHeading closed -> closed");
            }

            // UI technical terms: normalization, formatting, contradiction rejection, and priority
            Check(NormalizeCardTerm("") == "card", "ui_terms: empty defaults to card");
            Check(NormalizeCardTerm("  TICKET ") == "ticket", "ui_terms: preset trims and lowercases");
            Check(NormalizeCardTerm("Issue") == "issue", "ui_terms: issue preset lowercases");
            Check(NormalizeCardTerm("  Story ") == "Story", "ui_terms: custom word preserves case");
            Check(FormatCardTerm("ticket", "ja", true) == "\xE3\x83\x81\xE3\x82\xB1\xE3\x83\x83\xE3\x83\x88",
                  "ui_terms: ticket in ja");
            Check(FormatCardTerm("issue", "en", true) == "Issue", "ui_terms: issue in en");
            Check(FormatCardTerm("issue", "es", false) == "incidencia", "ui_terms: issue in es lowercase");
            Check(FormatUiTerm(UiTermSlot::Task, "epic", "ja", true) == "\xE3\x82\xA8\xE3\x83\x94\xE3\x83\x83\xE3\x82\xAF",
                  "ui_terms: epic in ja");
            Check(FormatUiTerm(UiTermSlot::Job, "step", "ja", true) == "\xE3\x82\xB9\xE3\x83\x86\xE3\x83\x83\xE3\x83\x97",
                  "ui_terms: step in ja");
            Check(FormatCardTerm("Story", "ja", true) == "Story", "ui_terms: custom term returned as-is");

            {
                UiTerms validIn{"epic", "workflow", "ticket", "step", "manual"};
                UiTerms validOut;
                std::string vErr;
                Check(ValidateUiTerms(validIn, validOut, vErr) &&
                          validOut.task == "epic" && validOut.direction == "workflow" &&
                          validOut.card == "ticket" && validOut.job == "step",
                      "ui_terms: valid non-conflicting 4-slot terms accepted");

                Check(FormatUiTerm(UiTermSlot::Direction, "workflow", "ja", true) ==
                          "\xE3\x83\xAF\xE3\x83\xBC\xE3\x82\xAF\xE3\x83\x95\xE3\x83\xAD\xE3\x83\xBC",
                      "ui_terms: direction=workflow in ja");

                UiTerms jobAsTask{"epic", "workflow", "ticket", "task", "llm"};
                Check(!ValidateUiTerms(jobAsTask, validOut, vErr),
                      "ui_terms: rejects using 'task' for Hancho's 'job'");

                UiTerms jobAsTaskJa{"epic", "workflow", "ticket", "\xE3\x82\xBF\xE3\x82\xB9\xE3\x82\xAF", "llm"};
                Check(!ValidateUiTerms(jobAsTaskJa, validOut, vErr),
                      "ui_terms: rejects using Japanese 'タスク' for Hancho's 'job'");

                UiTerms taskAsJob{"job", "workflow", "ticket", "step", "llm"};
                Check(!ValidateUiTerms(taskAsJob, validOut, vErr),
                      "ui_terms: rejects using 'job' for Hancho's 'task'");

                UiTerms dirAsCard{"epic", "card", "ticket", "step", "llm"};
                Check(!ValidateUiTerms(dirAsCard, validOut, vErr),
                      "ui_terms: rejects using reserved 'card' for 'direction'");

                UiTerms cardAsDirection{"epic", "workflow", "direction", "step", "llm"};
                Check(!ValidateUiTerms(cardAsDirection, validOut, vErr),
                      "ui_terms: rejects using reserved 'direction' for 'card'");

                UiTerms jobAsProcess{"epic", "workflow", "ticket", "process", "llm"};
                Check(!ValidateUiTerms(jobAsProcess, validOut, vErr),
                      "ui_terms: rejects using Hancho reserved 'process' for 'job'");

                UiTerms dirAsRoutine{"epic", "routine", "ticket", "step", "llm"};
                Check(!ValidateUiTerms(dirAsRoutine, validOut, vErr),
                      "ui_terms: rejects using Hancho reserved 'routine' for 'direction'");

                UiTerms cardAsTriageJa{"epic", "workflow", "\xE3\x83\x88\xE3\x83\xAA\xE3\x82\xA2\xE3\x83\xBC\xE3\x82\xB8", "step", "llm"};
                Check(!ValidateUiTerms(cardAsTriageJa, validOut, vErr),
                      "ui_terms: rejects using Japanese reserved 'トリアージ' for 'card'");

                UiTerms taskAsAgent{"agent", "workflow", "ticket", "step", "llm"};
                Check(!ValidateUiTerms(taskAsAgent, validOut, vErr),
                      "ui_terms: rejects using Hancho reserved 'agent' for 'task'");

                UiTerms dupTerms{"ticket", "workflow", "ticket", "step", "llm"};
                Check(!ValidateUiTerms(dupTerms, validOut, vErr),
                      "ui_terms: rejects duplicate term across task and card");

                UiTerms hanchoPrio{"epic", "workflow", "ticket", "step", "hancho"};
                const UiTerms effHancho = EffectiveUiTerms(hanchoPrio);
                Check(effHancho.task == "task" && effHancho.direction == "direction" &&
                          effHancho.card == "card" && effHancho.job == "job",
                      "ui_terms: priority='hancho' forces canonical task/direction/card/job");

                UiTerms manualPrio{"epic", "workflow", "ticket", "step", "manual"};
                UiTerms llmSaved{"project", "plan", "issue", "work", "llm"};
                const UiTerms effManual = EffectiveUiTerms(manualPrio, llmSaved);
                Check(effManual.task == "epic" && effManual.direction == "workflow" &&
                          effManual.card == "ticket" && effManual.job == "step",
                      "ui_terms: priority='manual' uses manual settings while preserving llm terms");

                UiTerms llmPrio = manualPrio;
                llmPrio.priority = "llm";
                const UiTerms effLlm = EffectiveUiTerms(llmPrio, llmSaved);
                Check(effLlm.task == "project" && effLlm.direction == "plan" &&
                          effLlm.card == "issue" && effLlm.job == "work",
                      "ui_terms: priority='llm' activates preserved llm terms");

                const nlohmann::json cfgBoth = {
                    {"ui_term_priority", "manual"},
                    {"ui_terms", {{"task", "epic"}, {"direction", "workflow"}, {"card", "ticket"}, {"job", "step"}}},
                    {"llm_ui_terms", {{"task", "project"}, {"direction", "plan"}, {"card", "issue"}, {"job", "work"}}}
                };
                const UiTerms pMan = ParseUiTermsFromConfigJson(cfgBoth);
                const UiTerms pLlm = ParseLlmUiTermsFromConfigJson(cfgBoth);
                Check(pMan.card == "ticket" && pLlm.card == "issue",
                      "ui_terms: config preserves manual ui_terms and llm_ui_terms independently");

                // UI-only ID prefix formatting (including emojis & JSON round-trip)
                const UiTerms defTerms;
                Check(FormatUiId("task_1", defTerms) == "task_1" &&
                          FormatUiId("dir_2", defTerms) == "dir_2" &&
                          FormatUiId("direction:dir_2", defTerms) == "direction:dir_2" &&
                          FormatUiId("card-task_1-001", defTerms) == "card-task_1-001",
                      "ui_terms: FormatUiId leaves canonical IDs unchanged under default terms");

                Check(FormatUiId("task_1", manualPrio) == "epic_1" &&
                          FormatUiId("dir_2", manualPrio) == "workflow_2" &&
                          FormatUiId("direction:dir_2", manualPrio) == "workflow_2" &&
                          FormatUiId("card-task_1-001", manualPrio) == "ticket-epic_1-001" &&
                          FormatUiId("cards-task_1", manualPrio) == "tickets-epic_1" &&
                          FormatUiId("job_3", manualPrio) == "step_3" &&
                          FormatUiId("build-release", manualPrio) == "build-release",
                      "ui_terms: FormatUiId derives display ID prefixes from custom terms");

                UiTerms emojiIn;
                emojiIn.taskPrefix = "\xF0\x9F\x93\x8B_";      // 📋_
                emojiIn.directionPrefix = "\xF0\x9F\xA7\xAD_"; // 🧭_
                emojiIn.cardPrefix = "\xF0\x9F\x8E\xAB-";      // 🎫-
                emojiIn.jobPrefix = "\xE2\x9A\x99_";           // ⚙_
                UiTerms emojiOut;
                Check(ValidateUiTerms(emojiIn, emojiOut, vErr) &&
                          FormatUiId("task_1", emojiOut) == "\xF0\x9F\x93\x8B_1" &&
                          FormatUiId("dir_4", emojiOut) == "\xF0\x9F\xA7\xAD_4" &&
                          FormatUiId("direction:dir_4", emojiOut) == "\xF0\x9F\xA7\xAD_4" &&
                          FormatUiId("card-task_1-001", emojiOut) == "\xF0\x9F\x8E\xAB-\xF0\x9F\x93\x8B_1-001" &&
                          FormatUiId("job_7", emojiOut) == "\xE2\x9A\x99_7",
                      "ui_terms: explicit emoji ID prefixes validate and format cleanly");

                const nlohmann::json emojiCfg = {
                    {"ui_terms", {
                        {"task", emojiOut.task}, {"direction", emojiOut.direction},
                        {"card", emojiOut.card}, {"job", emojiOut.job},
                        {"task_prefix", emojiOut.taskPrefix}, {"direction_prefix", emojiOut.directionPrefix},
                        {"card_prefix", emojiOut.cardPrefix}, {"job_prefix", emojiOut.jobPrefix}
                    }}
                };
                const nlohmann::json reparsedEmoji = nlohmann::json::parse(emojiCfg.dump(), nullptr, false);
                const UiTerms parsedEmoji = ParseUiTermsFromConfigJson(reparsedEmoji);
                Check(parsedEmoji.taskPrefix == "\xF0\x9F\x93\x8B_" &&
                          parsedEmoji.cardPrefix == "\xF0\x9F\x8E\xAB-",
                      "ui_terms: emoji prefixes survive JSON dump/parse round-trip");

                UiTerms badOut;
                UiTerms badCtrl = emojiIn;
                badCtrl.taskPrefix = std::string("a\x01") + "b";
                Check(!ValidateUiTerms(badCtrl, badOut, vErr),
                      "ui_terms: rejects control characters in prefix");
                UiTerms badUtf8 = emojiIn;
                badUtf8.cardPrefix = std::string("\xFF\xFE");
                Check(!ValidateUiTerms(badUtf8, badOut, vErr),
                      "ui_terms: rejects invalid UTF-8 in prefix");

                // Regression: 32-byte UTF-8 boundary truncation with repeated 4-byte emojis must never split a codepoint
                UiTerms longEmoji;
                for (int k = 0; k < 10; ++k) longEmoji.taskPrefix += "\xF0\x9F\x93\x8B"; // 10 x 📋 = 40 bytes
                UiTerms truncOut;
                Check(ValidateUiTerms(longEmoji, truncOut, vErr) && truncOut.taskPrefix.size() == 32,
                      "ui_terms: 40-byte emoji prefix truncates cleanly on 32-byte UTF-8 boundary");
                {
                    const nlohmann::json j = {{"task_prefix", truncOut.taskPrefix}};
                    const std::string dumped = j.dump();
                    const nlohmann::json back = nlohmann::json::parse(dumped, nullptr, false);
                    Check(back.is_object() && back.value("task_prefix", std::string()) == truncOut.taskPrefix,
                          "ui_terms: truncated emoji prefix round-trips cleanly through JSON");
                }

                // Regression: priority switching with emoji prefixes (hancho / manual / llm)
                UiTerms emojiManual = emojiOut;
                emojiManual.priority = "manual";
                UiTerms emojiLlm;
                emojiLlm.taskPrefix = "\xF0\x9F\x8E\xAF_";      // 🎯_
                emojiLlm.directionPrefix = "\xF0\x9F\x93\x8C_"; // 📌_
                emojiLlm.cardPrefix = "\xF0\x9F\x8F\xB7-";      // 🏷-
                emojiLlm.jobPrefix = "\xF0\x9F\x94\xA7_";       // 🔧_
                {
                    UiTerms emojiHancho = emojiManual;
                    emojiHancho.priority = "hancho";
                    const UiTerms effH = EffectiveUiTerms(emojiHancho, emojiLlm);
                    Check(FormatUiId("task_15", effH) == "task_15" &&
                              FormatUiId("dir_3", effH) == "dir_3" &&
                              FormatUiId("card-task_15-001", effH) == "card-task_15-001",
                          "ui_terms: priority='hancho' reverts emoji prefixes to canonical IDs");

                    const UiTerms effM = EffectiveUiTerms(emojiManual, emojiLlm);
                    Check(FormatUiId("task_15", effM) == "\xF0\x9F\x93\x8B_15" &&
                              FormatUiId("dir_3", effM) == "\xF0\x9F\xA7\xAD_3" &&
                              FormatUiId("card-task_15-001", effM) == "\xF0\x9F\x8E\xAB-\xF0\x9F\x93\x8B_15-001",
                          "ui_terms: priority='manual' applies manual emoji prefixes");

                    UiTerms emojiLlmSel = emojiManual;
                    emojiLlmSel.priority = "llm";
                    const UiTerms effL = EffectiveUiTerms(emojiLlmSel, emojiLlm);
                    Check(FormatUiId("task_15", effL) == "\xF0\x9F\x8E\xAF_15" &&
                              FormatUiId("dir_3", effL) == "\xF0\x9F\x93\x8C_3" &&
                              FormatUiId("card-task_15-001", effL) == "\xF0\x9F\x8F\xB7-\xF0\x9F\x8E\xAF_15-001" &&
                              FormatUiId("job_9", effL) == "\xF0\x9F\x94\xA7_9",
                          "ui_terms: priority='llm' applies llm emoji prefixes independently");
                }

                // Regression: real CreateProcessW job execution & BuildTaskDisplayRows with emoji prefixes active
                {
                    const nlohmann::json emojiTaskRes = nlohmann::json::parse(
                        crudTm.TaskCreate("Emoji Prefix E2E", "verify canonical CreateProcess with emoji UI prefix", "", "", crudErr, kFallbackParams),
                        nullptr, false);
                    const std::string emojiTaskId = emojiTaskRes.value("id", std::string());
                    Check(emojiTaskRes.value("ok", false) && emojiTaskId.rfind("task_", 0) == 0,
                          "emoji e2e: TaskCreate still issues canonical ASCII task_<N>");

                    const nlohmann::json emojiJob = nlohmann::json::array({{
                        {"id", "job_emoji_1"},
                        {"command", "cmd /c echo emoji_prefix_ok"},
                        {"summary", "verify CreateProcessW under emoji prefix"},
                        {"timeoutSec", 30}
                    }});
                    std::string addErr;
                    const std::string addResStr = crudTm.TaskQueueAdd("emoji_q", emojiJob.dump(), 1, "", addErr, "", emojiTaskId);
                    const nlohmann::json addRes = nlohmann::json::parse(addResStr, nullptr, false);
                    Check(addRes.value("ok", false), "emoji e2e: TaskQueueAdd succeeds with canonical job id");

                    const bool emojiJobDone = WaitForState(crudTm, "job_emoji_1", "succeeded", 15000);
                    Check(emojiJobDone, "emoji e2e: real CreateProcessW job succeeded under canonical IDs");

                    std::string listErr;
                    const nlohmann::json tList = nlohmann::json::parse(
                        crudTm.TaskList("", 50, listErr), nullptr, false);
                    const nlohmann::json dList = nlohmann::json::parse(
                        crudTm.DirectionList(emojiTaskId, "", 50, listErr), nullptr, false);
                    const nlohmann::json jList = nlohmann::json::parse(
                        crudTm.TaskQueueList("emoji_q", "", 0, listErr, "", "", true, emojiTaskId), nullptr, false);
                    std::vector<nlohmann::json> vTasks, vDirs, vJobs;
                    if (tList.contains("tasks") && tList["tasks"].is_array()) {
                        for (const auto& x : tList["tasks"]) vTasks.push_back(x);
                    }
                    if (dList.contains("directions") && dList["directions"].is_array()) {
                        for (const auto& x : dList["directions"]) vDirs.push_back(x);
                    }
                    if (jList.contains("jobs") && jList["jobs"].is_array()) {
                        for (const auto& x : jList["jobs"]) vJobs.push_back(x);
                    }
                    std::unordered_map<std::string, bool> expMap;
                    expMap[emojiTaskId] = true;
                    for (const auto& d : vDirs) {
                        const std::string did = d.value("id", std::string());
                        if (!did.empty()) expMap["direction:" + did] = true;
                    }
                    std::unordered_set<std::string> allSet;
                    TaskViewCounts eCnt;
                    const auto drows = BuildTaskDisplayRows(vJobs, vTasks, true, expMap, allSet, eCnt, 8, vDirs);
                    bool sawEmojiTask = false, sawEmojiDir = false, sawEmojiJob = false;
                    for (const auto& dr : drows) {
                        if (dr.kind == TaskDisplayRowKind::TaskHeading && dr.taskId == emojiTaskId) {
                            const std::string disp = FormatUiId(dr.taskId, emojiOut);
                            sawEmojiTask = (disp.rfind("\xF0\x9F\x93\x8B_", 0) == 0);
                        }
                        if (dr.kind == TaskDisplayRowKind::DirectionHeading && dr.directionId.rfind("dir_", 0) == 0) {
                            const std::string disp = FormatUiId("direction:" + dr.directionId, emojiOut);
                            sawEmojiDir = (disp.rfind("\xF0\x9F\xA7\xAD_", 0) == 0);
                        }
                        if (dr.kind == TaskDisplayRowKind::Job && dr.jobId == "job_emoji_1") {
                            const std::string disp = FormatUiId(dr.jobId, emojiOut);
                            sawEmojiJob = (disp == "\xE2\x9A\x99_emoji_1");
                        }
                    }
                    Check(sawEmojiTask && sawEmojiDir && sawEmojiJob,
                          "emoji e2e: BuildTaskDisplayRows + FormatUiId renders emoji prefixes while keeping canonical stored IDs");
                }

                // Regression: authoritative stored ASCII ID prefixes (config.json id_prefixes)
                {
                    IdPrefixes okIn{"epic_", "wf_", "tkt-", "step_"};
                    IdPrefixes okOut;
                    std::string pErr;
                    Check(ValidateIdPrefixes(okIn, okOut, pErr) &&
                              okOut.task == "epic_" && okOut.direction == "wf_" &&
                              okOut.card == "tkt-" && okOut.job == "step_",
                          "id_prefixes: accepts valid safe ASCII prefixes");

                    IdPrefixes badEmoji{"\xF0\x9F\x93\x8B_", "wf_", "tkt-", "step_"};
                    IdPrefixes badOutP;
                    Check(!ValidateIdPrefixes(badEmoji, badOutP, pErr),
                          "id_prefixes: rejects non-ASCII/emoji in authoritative stored ID prefix");

                    IdPrefixes badNoSep{"epic", "wf_", "tkt-", "step_"};
                    Check(!ValidateIdPrefixes(badNoSep, badOutP, pErr),
                          "id_prefixes: requires trailing '_' or '-'");

                    IdPrefixes badReserved{"proc_", "wf_", "tkt-", "step_"};
                    Check(!ValidateIdPrefixes(badReserved, badOutP, pErr),
                          "id_prefixes: rejects reserved internal prefix 'proc_'");

                    IdPrefixes badDup{"epic_", "epic_", "tkt-", "step_"};
                    Check(!ValidateIdPrefixes(badDup, badOutP, pErr),
                          "id_prefixes: rejects duplicate prefixes across slots");

                    // Write id_prefixes to config.json in crudDir and verify TaskCreate & DirectionCreate
                    // allocate monotonic epic_<N> / wf_<N> while rejecting jobs starting with epic_.
                    const std::wstring cfgPath = PathJoinWide(crudDir, L"config.json");
                    const nlohmann::json cfgJson = {
                        {"id_prefixes", {{"task", "epic_"}, {"direction", "wf_"}, {"card", "tkt-"}, {"job", "step_"}}}
                    };
                    WriteFileAtomicWide(cfgPath, cfgJson.dump(2) + "\n");

                    std::string idErr;
                    const nlohmann::json epicTask = nlohmann::json::parse(
                        crudTm.TaskCreate("Epic Prefixed Task", "authoritative prefix test", "", "", idErr, kFallbackParams),
                        nullptr, false);
                    const std::string epicTaskId = epicTask.value("id", std::string());
                    Check(epicTask.value("ok", false) && epicTaskId.rfind("epic_", 0) == 0,
                          "id_prefixes e2e: TaskCreate generates epic_<N> when id_prefixes.task='epic_'");

                    const nlohmann::json wfDir = nlohmann::json::parse(
                        crudTm.DirectionCreate(epicTaskId, "Workflow Dir", "jobs", "", "", {}, "", "",
                                               true, false, "", idErr),
                        nullptr, false);
                    const std::string wfDirId = wfDir.value("id", std::string());
                    Check(wfDir.value("ok", false) && wfDirId.rfind("wf_", 0) == 0,
                          "id_prefixes e2e: DirectionCreate generates wf_<N> when id_prefixes.direction='wf_'");

                    // Job colliding with active task prefix 'epic_' must be rejected
                    const nlohmann::json badJob = nlohmann::json::array({{
                        {"id", "epic_999"},
                        {"command", "cmd /c echo no"},
                        {"summary", "should be rejected"},
                        {"timeoutSec", 10}
                    }});
                    std::string badJobErr;
                    const nlohmann::json badJobRes = nlohmann::json::parse(
                        crudTm.TaskQueueAdd("emoji_q", badJob.dump(), 1, "", badJobErr, "", epicTaskId),
                        nullptr, false);
                    Check(!badJobRes.value("ok", true),
                          "id_prefixes e2e: TaskQueueAdd rejects job id starting with active task prefix 'epic_'");

                    // Reset config.json back to defaults so subsequent tests in crudDir see canonical prefixes
                    WriteFileAtomicWide(cfgPath, "{}\n");
                }
            }
        }

        // 2. DirectionCreate / DirectionUpdate / DirectionDelete + logs
        Check(JsonGetBool(crudTm.TaskCreate("CRUD Task", "intent", "task_crud", "", crudErr, kFallbackParams), "ok", false),
              "dir crud: task created");

        const nlohmann::json createdJobs = nlohmann::json::parse(
            crudTm.DirectionCreate("task_crud", "Batch Jobs", "jobs", "", "", {}, "", "",
                                   true, false, R"({"session":"sess_crud"})", crudErr),
            nullptr, false);
        Check(createdJobs.value("ok", false) && createdJobs.value("kind", std::string()) == "jobs" &&
                  createdJobs.value("state", std::string()) == "open",
              "dir crud: DirectionCreate creates jobs direction in open state");
        const std::string jobsDirId = createdJobs.value("id", std::string());

        const nlohmann::json badBtCreate = nlohmann::json::parse(
            crudTm.DirectionCreate("task_crud", "Direct BT", "bt", "", "", {}, "", "",
                                   false, true, "", crudErr),
            nullptr, false);
        Check(!badBtCreate.value("ok", true), "dir crud: DirectionCreate rejects kind=bt");

        const nlohmann::json createdCard = nlohmann::json::parse(
            crudTm.DirectionCreate("task_crud", "Card Via Create", "card", "200-1", "initial body", {}, "", "",
                                   false, true, R"({"session":"sess_crud"})", crudErr),
            nullptr, false);
        Check(createdCard.value("ok", false) && createdCard.value("state", std::string()) == "planned",
              "dir crud: DirectionCreate creates planned card");
        const std::string cardDirId = createdCard.value("id", std::string());

        // DirectionUpdate works on jobs direction (with direction: prefix), card direction, and bt direction
        const nlohmann::json updJobs = nlohmann::json::parse(
            crudTm.DirectionUpdate("direction:" + jobsDirId, "", true, "Batch Jobs Renamed",
                                   true, true, false, "", "sess_crud", crudErr),
            nullptr, false);
        Check(updJobs.value("ok", false) && updJobs.value("title", std::string()) == "Batch Jobs Renamed" &&
                  updJobs["direction"].value("triage", false) == true,
              "dir crud: DirectionUpdate updates title and triage on jobs direction");

        const nlohmann::json badBodyOnJobs = nlohmann::json::parse(
            crudTm.DirectionUpdate(jobsDirId, "", false, "", false, true, true, "nope", "sess_crud", crudErr),
            nullptr, false);
        Check(!badBodyOnJobs.value("ok", true), "dir crud: DirectionUpdate rejects body on non-card direction");

        const nlohmann::json updCard = nlohmann::json::parse(
            crudTm.DirectionUpdate("200-1", "task_crud", true, "Card Renamed",
                                   false, true, true, "updated body", "sess_crud", crudErr),
            nullptr, false);
        Check(updCard.value("ok", false) && updCard.value("title", std::string()) == "Card Renamed" &&
                  updCard["direction"]["card"].value("title", std::string()) == "Card Renamed" &&
                  updCard["direction"]["card"].value("body", std::string()) == "updated body",
              "dir crud: DirectionUpdate updates planned card title and body");

        // Standby (bt_register) BT direction: update title and delete while planned; reject while running
        std::string btDirId;
        Check(crudTm.EnsureBtDirection("bt_crud_1", "", "task_crud", "Standby BT",
                                       R"({"session":"sess_crud"})", btDirId, crudErr),
              "dir crud: EnsureBtDirection created");

        // A retried card keeps its direction but the retry is a new tree. The direction must
        // follow the live tree; otherwise it stays stuck at the previous attempt's state
        // (Hancho incident 2026-12-09/10, H1).
        {
            std::string retryDirId;
            Check(crudTm.EnsureBtDirection("bt_retry_old", "", "task_crud", "Retried BT",
                                           R"({"session":"sess_crud"})", retryDirId, crudErr),
                  "dir retry: first attempt creates a direction");
            crudTm.SetDirectionBtState("bt_retry_old", "waitingForLlm", "", retryDirId);

            std::string reboundDirId;
            Check(crudTm.EnsureBtDirection("bt_retry_new", retryDirId, "task_crud", "Retried BT",
                                           R"({"session":"sess_crud"})", reboundDirId, crudErr) &&
                      reboundDirId == retryDirId,
                  "dir retry: the next attempt reuses the card direction");
            const nlohmann::json rebound = nlohmann::json::parse(
                crudTm.DirectionShow(retryDirId, crudErr), nullptr, false);
            Check(rebound["direction"].value("btId", std::string()) == "bt_retry_new",
                  "dir retry: the reused direction is rebound to the live tree");

            crudTm.SetDirectionBtState("bt_retry_new", "failed", "stop", reboundDirId);
            const nlohmann::json retryShow = nlohmann::json::parse(
                crudTm.DirectionShow(retryDirId, crudErr), nullptr, false);
            Check(retryShow["status"].value("state", std::string()) == "failed" &&
                      retryShow["direction"].value("btState", std::string()) == "failed",
                  "dir retry: answering the new tree updates the direction state");
        }
        crudTm.SetDirectionBtState("bt_crud_1", "running", "");
        const nlohmann::json updRunningBt = nlohmann::json::parse(
            crudTm.DirectionUpdate(btDirId, "", true, "Running BT Renamed",
                                   true, false, false, "", "sess_crud", crudErr),
            nullptr, false);
        Check(updRunningBt.value("ok", false) && updRunningBt.value("title", std::string()) == "Running BT Renamed",
              "dir crud: DirectionUpdate updates running BT direction title and triage");

        const nlohmann::json delRunningBt = nlohmann::json::parse(
            crudTm.DirectionDelete(btDirId, "", "sess_crud", crudErr), nullptr, false);
        Check(!delRunningBt.value("ok", true), "dir crud: DirectionDelete rejects running BT direction");

        crudTm.SetDirectionBtState("bt_crud_1", "planned", "");
        const nlohmann::json delStandbyBt = nlohmann::json::parse(
            crudTm.DirectionDelete(btDirId, "", "sess_crud", crudErr), nullptr, false);
        Check(delStandbyBt.value("ok", false) && delStandbyBt.value("deleted", false) &&
                  delStandbyBt.value("btId", std::string()) == "bt_crud_1",
              "dir crud: DirectionDelete deletes standby (planned) BT direction");

        const nlohmann::json delJobs = nlohmann::json::parse(
            crudTm.DirectionDelete(jobsDirId, "", "sess_crud", crudErr), nullptr, false);
        Check(delJobs.value("ok", false) && delJobs.value("deleted", false),
              "dir crud: DirectionDelete deletes jobs direction");
        const nlohmann::json showGone = nlohmann::json::parse(crudTm.DirectionShow(jobsDirId, crudErr), nullptr, false);
        Check(!showGone.value("ok", true), "dir crud: deleted direction is no longer found");

        // Monotonic ID generation: deleting the latest direction/task must NOT reuse its ID
        const nlohmann::json nextDirAfterDel = nlohmann::json::parse(
            crudTm.DirectionCreate("task_crud", "Fresh Dir", "jobs", "", "", {}, "", "",
                                   false, true, "", crudErr),
            nullptr, false);
        Check(nextDirAfterDel.value("ok", false) &&
                  nextDirAfterDel.value("id", std::string()) != btDirId &&
                  nextDirAfterDel.value("id", std::string()) != jobsDirId,
              "dir crud: deleted direction IDs are never reused");
        const std::string freshDirId = nextDirAfterDel.value("id", std::string());
        Check(JsonGetBool(crudTm.DirectionDelete(freshDirId, "", "sess_crud", crudErr), "ok", false),
              "dir crud: fresh direction deleted");
        const nlohmann::json nextDirAfterFreshDel = nlohmann::json::parse(
            crudTm.DirectionCreate("task_crud", "Fresh Dir 2", "jobs", "", "", {}, "", "",
                                   false, true, "", crudErr),
            nullptr, false);
        Check(nextDirAfterFreshDel.value("ok", false) &&
                  nextDirAfterFreshDel.value("id", std::string()) != freshDirId,
              "dir crud: deleting latest direction still advances NextId monotonically");

        const nlohmann::json autoTask1 = nlohmann::json::parse(
            crudTm.TaskCreate("Auto Task 1", "", "", "", crudErr, kFallbackParams), nullptr, false);
        const std::string autoTask1Id = autoTask1.value("id", std::string());
        Check(autoTask1.value("ok", false) && !autoTask1Id.empty(), "dir crud: auto task 1 created");
        Check(JsonGetBool(crudTm.TaskDelete(autoTask1Id, crudErr), "ok", false), "dir crud: auto task 1 deleted");
        const nlohmann::json autoTask2 = nlohmann::json::parse(
            crudTm.TaskCreate("Auto Task 2", "", "", "", crudErr, kFallbackParams), nullptr, false);
        Check(autoTask2.value("ok", false) && autoTask2.value("id", std::string()) != autoTask1Id,
              "dir crud: deleting latest task does not reuse its ID");

        // Phase 1 regression: CardAdd / CardEdit record 'after' in TaskLog (card_added / card_edited),
        // and resource-locked jobs record lock_wait_ms / lock_held_ms / caller_id.
        const nlohmann::json addedDepCard = nlohmann::json::parse(
            crudTm.CardAdd("task_crud", "200-2", "Card With After", "body", {"200-1"},
                           "", kFallbackParams, R"({"session":"sess_crud"})", crudErr, true),
            nullptr, false);
        Check(addedDepCard.value("ok", false), "p1 reg: CardAdd with after succeeds");
        const nlohmann::json editedDepCard = nlohmann::json::parse(
            crudTm.CardEdit("task_crud", "200-2", false, "", false, "", true, {"200-1"},
                            false, "", false, "", "sess_crud", crudErr),
            nullptr, false);
        Check(editedDepCard.value("ok", false), "p1 reg: CardEdit with after succeeds");

        {
            std::string lqErr;
            const std::string lqJobs = R"([
                {"id":"lk_hold","command":"powershell -NoProfile -Command \"Start-Sleep -Milliseconds 400\"","summary":"Hold lock","timeoutSec":30,"resources":{"write":["repo:main"]},"callerId":"dev-1"},
                {"id":"lk_wait","command":"cmd /c echo done","summary":"Wait lock","timeoutSec":30,"resources":{"write":["repo:main"]},"callerId":"dev-2"}
            ])";
            const nlohmann::json addRes = nlohmann::json::parse(
                crudTm.TaskQueueAdd("p1_lockq", lqJobs, 2, "", lqErr), nullptr, false);
            Check(addRes.value("ok", false), "p1 reg: lock test jobs added");
            Check(WaitForState(crudTm, "lk_wait", "succeeded", 15000), "p1 reg: lk_wait finished");
            const nlohmann::json gWait = nlohmann::json::parse(crudTm.TaskQueueGet("lk_wait", false, 0, lqErr), nullptr, false);
            Check(gWait.value("ok", false) && gWait["job"].value("caller_id", std::string()) == "dev-2",
                  "p1 reg: caller_id persisted on job");
            const auto& atts = gWait["job"]["attempts"];
            Check(atts.is_array() && !atts.empty() &&
                  atts[0].value("lock_wait_ms", int64_t(0)) > 0 &&
                  atts[0].contains("lock_held_ms"),
                  "p1 reg: lock_wait_ms > 0 and lock_held_ms recorded on contended job");
            const std::string evText = ReadFileUtf8Wide(TaskQueueManager::GetTaskEventsFileWide("p1_lockq"));
            Check(evText.find("\"caller_id\":\"dev-2\"") != std::string::npos &&
                  evText.find("\"lock_wait_ms\":") != std::string::npos &&
                  evText.find("\"lock_held_ms\":") != std::string::npos,
                  "p1 reg: .events.jsonl includes caller_id, lock_wait_ms, lock_held_ms");
        }

        // Verify TaskLog contains CRUD entries
        const nlohmann::json taskShown = nlohmann::json::parse(crudTm.TaskShow("task_crud", 200, crudErr), nullptr, false);
        bool sawCreated = false, sawUpdated = false, sawDeleted = false;
        bool sawCardAddedAfter = false, sawCardEditedAfter = false;
        for (const auto& entry : taskShown.value("log", nlohmann::json::array())) {
            const std::string k = entry.value("kind", std::string());
            if (k == "direction_created") sawCreated = true;
            if (k == "direction_updated") sawUpdated = true;
            if (k == "direction_deleted") sawDeleted = true;
            if (k == "card_added" && entry.value("cardNumber", std::string()) == "200-2" &&
                entry.contains("after") && entry["after"].is_array() && !entry["after"].empty() &&
                entry["after"][0] == "200-1") {
                sawCardAddedAfter = true;
            }
            if (k == "card_edited" && entry.value("cardNumber", std::string()) == "200-2" &&
                entry.contains("after") && entry["after"].is_array() && !entry["after"].empty() &&
                entry["after"][0] == "200-1") {
                sawCardEditedAfter = true;
            }
        }
        Check(sawCreated, "dir crud: task log records direction_created");
        Check(sawUpdated, "dir crud: task log records direction_updated");
        Check(sawDeleted, "dir crud: task log records direction_deleted");
        Check(sawCardAddedAfter, "p1 reg: task log card_added records after array");
        Check(sawCardEditedAfter, "p1 reg: task log card_edited records after array");

        // Verify audit log (hancho_YYYY-MM-DD.log) contains CRUD entries
        const std::string today = GetCurrentTimestampStr().substr(0, 10);
        const std::wstring auditPath = PathJoinWide(GetLogsDirectoryWide(), Utf8ToWide("hancho_" + today + ".log"));
        const std::string auditContent = ReadFileUtf8Wide(auditPath);
        Check(auditContent.find("[DIRECTION_CREATE]") != std::string::npos,
              "dir crud: audit log records DIRECTION_CREATE");
        Check(auditContent.find("[DIRECTION_ADD]") != std::string::npos,
              "dir crud: audit log records DIRECTION_ADD");
        Check(auditContent.find("[DIRECTION_UPDATE]") != std::string::npos,
              "dir crud: audit log records DIRECTION_UPDATE");
        Check(auditContent.find("[DIRECTION_DELETE]") != std::string::npos,
              "dir crud: audit log records DIRECTION_DELETE");

        crudTm.ShutdownTaskQueueManager();
        crudTm.SetProcessManager(nullptr);
        SetDataDirectoryOverride(dir);

        // Phase 2: Engine maxConcurrent + 429 AIMD throttling & recovery
        {
            TaskQueueManager aimdTm;
            aimdTm.SetEngineMaxConcurrent("claude", 4);
            Check(aimdTm.EffectiveEngineMaxConcurrent("claude") == 4, "p2 aimd: initial maxConcurrent=4");
            aimdTm.OnEngineRateLimited("claude");
            Check(aimdTm.EffectiveEngineMaxConcurrent("claude") == 2, "p2 aimd: halves to 2 on rate_limit");
            aimdTm.OnEngineRateLimited("claude");
            Check(aimdTm.EffectiveEngineMaxConcurrent("claude") == 1, "p2 aimd: floors at 1");
            for (int i = 0; i < 4; ++i) aimdTm.OnEngineSucceeded("claude");
            Check(aimdTm.EffectiveEngineMaxConcurrent("claude") == 1, "p2 aimd: stays at 1 before 5 successes");
            aimdTm.OnEngineSucceeded("claude");
            Check(aimdTm.EffectiveEngineMaxConcurrent("claude") == 2, "p2 aimd: recovers to 2 after 5 successes");
        }
    }

    TestCardMarkdown();
    TestCardMarkdownForms();
    TestCardMarkdownTranslation();
    TestVirtualRowDeltaTracking();
    TestDashboardVirtualRowMergingAndIncrementalRefresh();

    // 2026-12-04 review fixes: strict Status: DONE regex, required_tools / tool_counts,
    // and ReadReportStatusLine fallback for files_newer-only report jobs.
    {
        const std::wstring dir = GetEffectiveDataDirectoryWide();
        const std::wstring tmpDir = dir + L"\\review_20261204";
        CreateDirectoryW(tmpDir.c_str(), nullptr);
        SetDataDirectoryOverride(tmpDir);

        TaskQueueManager reviewTm;
        std::string err;
        const std::string tqName = "review20261204";
        const std::string cwdUtf8 = WideToUtf8(tmpDir);
        const std::string reportRel = "reports/913.md";
        CreateDirectoryW((tmpDir + L"\\reports").c_str(), nullptr);

        // 1. Strict contentRegex rejects "Status: DONE (partly: ...)" and accepts "Status: DONE".
        const std::string strictRegex = R"(^Status:\s*DONE[ \t]*(\r?\n|(?![\s\S]))[\s\S]*<!--\s*hancho:report-complete\s*-->\s*(?![\s\S]))";
        const nlohmann::json strictJobs = nlohmann::json::array({
            {
                {"id", "strict-1"},
                {"summary", "strict report check"},
                {"command", "cmd /c exit 0"},
                {"cwd", cwdUtf8},
                {"timeout_sec", 60},
                {"max_attempts", 1},
                {"success", {
                    {"exit_code", 0},
                    {"content_file", reportRel},
                    {"content_regex", strictRegex}
                }}
            }
        });
        Check(JsonGetBool(reviewTm.TaskQueueAdd(tqName, strictJobs.dump(), 1, "", err), "ok", false),
              "20261204: strict-1 added");

        // Write partial report and run EvaluateSuccess via ProcessManager-less check? Wait:
        // Use a real TaskQueueJob + EvaluateSuccess via TaskQueueManager? EvaluateSuccess is private,
        // so test through ClassifyTaskQueueFailure / regex + required_tools / TaskQueueAdd + LoadQueue.
        {
            std::regex re(strictRegex);
            const std::string partly = "Status: DONE (partly: no bash)\nbody\n<!-- hancho:report-complete -->\n";
            const std::string clean = "Status: DONE\nbody\n<!-- hancho:report-complete -->\n";
            Check(!std::regex_search(partly, re),
                  "20261204: strict contentRegex rejects Status: DONE (partly: ...)");
            Check(std::regex_search(clean, re),
                  "20261204: strict contentRegex accepts exact Status: DONE");
        }

        // 2. required_tools round-trip in TaskQueueAdd -> JobToJson -> ParseJob.
        const nlohmann::json reqJobs = nlohmann::json::array({
            {
                {"id", "req-bash-1"},
                {"summary", "requires bash"},
                {"command", "cmd /c exit 0"},
                {"cwd", cwdUtf8},
                {"timeout_sec", 60},
                {"max_attempts", 1},
                {"requiredTools", nlohmann::json::array({"bash"})}
            }
        });
        Check(JsonGetBool(reviewTm.TaskQueueAdd(tqName, reqJobs.dump(), 1, "", err), "ok", false),
              "20261204: req-bash-1 with requiredTools added");
        const nlohmann::json gotReq = nlohmann::json::parse(reviewTm.TaskQueueGet("req-bash-1", false, 0, err), nullptr, false);
        Check(gotReq.value("ok", false) &&
              gotReq.contains("job") &&
              gotReq["job"].contains("required_tools") &&
              gotReq["job"]["required_tools"] == nlohmann::json::array({"bash"}),
              "20261204: required_tools persisted and returned in TaskQueueGet");

        // 3. ClassifyTaskQueueFailure classifies "required tool not used: bash" as missing_required_tool.
        {
            TaskQueueFailureInput fin;
            fin.jobId = "req-bash-1";
            fin.endKind = "completed";
            fin.exitCode = 0;
            fin.expectedExitCode = 0;
            fin.success = false;
            fin.checkDetail = "required tool not used: bash";
            const TaskQueueFailureDiagnostic diag = ClassifyTaskQueueFailure(fin);
            Check(diag.failureClass == "missing_required_tool" && diag.suggestedAction == "fix_spec",
                  "20261204: missing_required_tool classified with fix_spec");
        }

        reviewTm.ShutdownTaskQueueManager();

        // 4. 2026-12-07 P1: a failed card with on:"success" blocks downstream close job.
        {
            const std::string tag = std::to_string(GetTickCount64());
            const std::string cardId = "card-fail-" + tag;
            const std::string closeId = "ww-close-" + tag;
            ProcessManager depPm;
            TaskQueueManager depTm;
            depTm.SetProcessManager(&depPm);
            depPm.SetProcessFinishedCallback(
                [&depTm](int pid, int ec, const std::string& kind) {
                    depTm.OnProcessFinished(pid, ec, kind);
                });

            const nlohmann::json depJobs = nlohmann::json::array({
                {
                    {"id", cardId},
                    {"summary", "failing card"},
                    {"command", "cmd /c exit 1"},
                    {"cwd", cwdUtf8},
                    {"timeout_sec", 60},
                    {"max_attempts", 1}
                },
                {
                    {"id", closeId},
                    {"summary", "close after card"},
                    {"command", "cmd /c exit 0"},
                    {"cwd", cwdUtf8},
                    {"timeout_sec", 60},
                    {"max_attempts", 1},
                    {"depends_on", nlohmann::json::array({
                        {{"id", cardId}, {"on", "success"}}
                    })}
                }
            });
            const std::string addResp = depTm.TaskQueueAdd("dep20261207", depJobs.dump(), 1, "", err);
            Check(JsonGetBool(addResp, "ok", false),
                  "20261207: card-fail-1 and ww-close-test added (" + addResp + ")");
            for (int i = 0; i < 100; ++i) {
                const nlohmann::json g = nlohmann::json::parse(
                    depTm.TaskQueueGet(cardId, false, 0, err), nullptr, false);
                if (g.value("ok", false) && g.contains("job") &&
                    g["job"].value("state", "") == "failed") {
                    break;
                }
                Sleep(50);
            }
            const nlohmann::json gFail = nlohmann::json::parse(
                depTm.TaskQueueGet(cardId, false, 0, err), nullptr, false);
            const nlohmann::json gClose = nlohmann::json::parse(
                depTm.TaskQueueGet(closeId, false, 0, err), nullptr, false);
            Check(gFail.value("ok", false) && gFail.contains("job") &&
                  gFail["job"].value("state", "") == "failed" &&
                  gClose.value("ok", false) && gClose.contains("job") &&
                  gClose["job"].value("state", "") == "blocked",
                  "20261207: failed card keeps on=success close job blocked");
            depPm.SetProcessFinishedCallback(nullptr);
            depTm.ShutdownTaskQueueManager();
        }

        SetDataDirectoryOverride(dir);
    }

    // --- 2026-12-23 perf C-2 (state eval index) and M-5 (batched rev persistence) ---
    {
        auto parse = [](const std::string& s) {
            return nlohmann::json::parse(s, nullptr, false);
        };
        const std::wstring perfDir = dir + L"_perf_c2m5";
        std::filesystem::remove_all(perfDir);
        std::filesystem::create_directories(perfDir);
        SetDataDirectoryOverride(perfDir);

        std::string t1, tOther, tClosed;
        std::string dir1, dir2, dir3, dir4, dir5, dir7, dir8, dirOther;
        {
            TaskQueueManager tm;
            std::string err;
            auto createTask = [&](const char* title) {
                const nlohmann::json r = parse(tm.TaskCreate(title, "perf index intent", "", "{}", err, kFallbackParams));
                Check(r.value("ok", false), std::string("perf index: task created ") + title);
                return r.value("id", std::string());
            };
            t1 = createTask("perf index t1");
            tOther = createTask("perf index other");
            tClosed = createTask("perf index closed");
            auto addCard = [&](const std::string& taskId, const char* number, const char* title,
                               const std::vector<std::string>& after) {
                const nlohmann::json r = parse(tm.CardAdd(taskId, number, title, "## body\n", after, "",
                                                         kFallbackParams, "{}", err));
                Check(r.value("ok", false), std::string("perf index: card added ") + number);
                return r.value("directionId", std::string());
            };
            dir1 = addCard(t1, "1-1", "Card 1-1", {});
            dir2 = addCard(t1, "1-2", "Card 1-2", {"1-1"});
            dir3 = addCard(t1, "1-3", "Card 1-3", {"1-2"});
            Check(parse(tm.DirectionForceState(dir3, "succeeded", "", "forced", false, err)).value("ok", false),
                  "perf index: forcedState set");
            dir4 = addCard(t1, "1-4", "Card 1-4", {});
            dir5 = addCard(t1, "1-5", "Card 1-5", {});
            Check(tm.DirectionSetRedo(dir1, dir4, "rescue1", err) &&
                      tm.DirectionSetRedo(dir4, dir5, "rescue2", err),
                  "perf index: supersededBy chain created");
            addCard(t1, "1-6", "Card 1-6", {"1-3"});
            dir7 = addCard(t1, "1-7", "Card 1-7", {});
            dir8 = addCard(t1, "1-8", "Card 1-8", {});
            dirOther = addCard(tOther, "2-1", "Other card", {});
            Check(parse(tm.DirectionClose(dirOther, "failed", "closed dir", err)).value("ok", false),
                  "perf index: closed direction created");
            Check(parse(tm.TaskClose(tClosed, "succeeded", "done", err)).value("ok", false),
                  "perf index: closed task created");
            tm.ShutdownTaskQueueManager();
        }

        const std::wstring dirsDir = PathJoinWide(perfDir, L"directions");
        const std::wstring tasksDir = PathJoinWide(perfDir, L"tasks");
        auto patchRemovedJobs = [&](const std::wstring& folder, const std::string& id,
                                    const nlohmann::json& removed) {
            const std::wstring path = PathJoinWide(folder, Utf8ToWide(id + ".json"));
            nlohmann::json rec = parse(ReadFileUtf8Wide(path));
            rec["removedJobs"] = removed;
            WriteFileAtomicWide(path, rec.dump(2) + "\n");
        };
        patchRemovedJobs(dirsDir, dir5,
                         nlohmann::json::array({{{"id", "gone_dir_job"}, {"state", "succeeded"}, {"supersededBy", ""}}}));
        patchRemovedJobs(dirsDir, dir7,
                         nlohmann::json::array({{{"id", "gone_ext_old"}, {"state", "failed"},
                                                 {"supersededBy", "gone_ext_new"}}}));
        patchRemovedJobs(dirsDir, dir8,
                         nlohmann::json::array({{{"id", "gone_ext_new"}, {"state", "succeeded"}, {"supersededBy", ""}}}));
        patchRemovedJobs(tasksDir, t1,
                         nlohmann::json::array({{{"id", "gone_task_job"}, {"state", "failed"}, {"supersededBy", ""}}}));

        const nlohmann::json queueDoc = {
            {"name", "default"},
            {"concurrency", 1},
            {"paused", false},
            {"version", 1},
            {"notify_file", ""},
            {"max_timeout_sec", 7200},
            {"default_max_attempts", 2},
            {"jobs", nlohmann::json::array({
                {{"id", "imp_job"}, {"name", "imp_job"}, {"summary", "Implicit job"},
                 {"command", "cmd /c exit 0"}, {"state", "cancelled"}, {"task_id", t1},
                 {"created_at", "2026-12-23T10:00:00Z"}, {"updated_at", "2026-12-23T10:01:00Z"}, {"rev", 1}},
                {{"id", "job_dir_match"}, {"name", "job_dir_match"}, {"summary", "Job matching dir"},
                 {"command", "cmd /c exit 0"}, {"state", "cancelled"}, {"task_id", t1},
                 {"direction_id", dirOther}, {"created_at", "2026-12-23T10:02:00Z"},
                 {"updated_at", "2026-12-23T10:03:00Z"}, {"rev", 1}}
            })}
        };
        WriteFileAtomicWide(TaskQueueManager::GetTaskQueueFileWide("default"), queueDoc.dump(2) + "\n");

        {
            TaskQueueManager tm;
            std::string err;
            const nlohmann::json dirsAll = tm.DirectionAll();
            std::unordered_map<std::string, nlohmann::json> recById;
            std::unordered_map<std::string, std::unordered_map<std::string, std::string>> numberToDir;
            for (const auto& rec : dirsAll) recById[rec.value("id", std::string())] = rec;
            for (const auto& rec : dirsAll) {
                if (!rec.contains("card") || !rec["card"].is_object()) continue;
                const std::string tid = rec.value("taskId", std::string());
                const std::string num = rec["card"].value("number", std::string());
                if (tid.empty() || num.empty()) continue;
                nlohmann::json cur = rec;
                std::unordered_set<std::string> seen;
                seen.insert(cur.value("id", std::string()));
                for (int step = 0; step < 1000; ++step) {
                    const std::string nextId = cur.value("supersededBy", std::string());
                    if (nextId.empty() || !seen.insert(nextId).second) break;
                    auto it = recById.find(nextId);
                    if (it == recById.end() || !it->second.is_object()) break;
                    cur = it->second;
                }
                const std::string headId = cur.value("id", std::string());
                if (!headId.empty()) numberToDir[tid][num] = headId;
            }
            auto expectedWaitingFor = [&](const nlohmann::json& item) {
                nlohmann::json waiting = nlohmann::json::array();
                if (!item.contains("after") || !item["after"].is_array() ||
                    !item.contains("card") || !item["card"].is_object()) {
                    return waiting;
                }
                const std::string tid = item.value("taskId", std::string());
                auto taskIt = numberToDir.find(tid);
                for (const auto& dep : item["after"]) {
                    if (!dep.is_string()) continue;
                    const std::string depNum = dep.get<std::string>();
                    if (taskIt == numberToDir.end() || taskIt->second.find(depNum) == taskIt->second.end()) {
                        waiting.push_back(depNum);
                        continue;
                    }
                    const nlohmann::json ds = tm.DirectionState(taskIt->second.at(depNum));
                    const std::string s = ds.value("state", std::string());
                    const bool satisfied = s == "succeeded" ||
                                           (s == "closed" && ds.value("result", std::string()) == "succeeded");
                    if (!satisfied) waiting.push_back(depNum);
                }
                return waiting;
            };

            const nlohmann::json listAll = parse(tm.DirectionList("", "", 0, err));
            bool dirStateParity = true;
            bool waitingParity = true;
            bool hasImplicit = false;
            for (const auto& item : listAll.value("directions", nlohmann::json::array())) {
                const std::string id = item.value("id", std::string());
                const nlohmann::json ds = tm.DirectionState(id);
                if (item.value("state", std::string()) != ds.value("state", std::string())) dirStateParity = false;
                if (item.contains("waitingFor") && item["waitingFor"] != expectedWaitingFor(item)) {
                    waitingParity = false;
                }
                if (id == "job:imp_job") hasImplicit = true;
            }
            Check(listAll.value("ok", false) && dirStateParity,
                  "perf index: direction_list states match direction_state");
            Check(waitingParity, "perf index: direction_list waitingFor matches individual states");
            Check(hasImplicit, "perf index: implicit job: direction is listed");

            const nlohmann::json listT1 = parse(tm.DirectionList(t1, "", 0, err));
            bool filteredStateParity = true;
            bool includesOtherViaJob = false;
            bool includesImplicitT1 = false;
            for (const auto& item : listT1.value("directions", nlohmann::json::array())) {
                const std::string id = item.value("id", std::string());
                if (item.value("state", std::string()) != tm.DirectionState(id).value("state", std::string())) {
                    filteredStateParity = false;
                }
                if (id == dirOther) includesOtherViaJob = true;
                if (id == "job:imp_job") includesImplicitT1 = true;
            }
            Check(listT1.value("ok", false) && filteredStateParity,
                  "perf index: task-filtered direction_list states match direction_state");
            Check(includesOtherViaJob, "perf index: task filter matches a job's direction via jobsByDir");
            Check(includesImplicitT1, "perf index: task-filtered list includes implicit job direction");

            const nlohmann::json listSucceeded = parse(tm.DirectionList("", "succeeded", 0, err));
            bool stateFilterOk = listSucceeded.value("ok", false);
            for (const auto& item : listSucceeded.value("directions", nlohmann::json::array())) {
                if (item.value("state", std::string()) != "succeeded") stateFilterOk = false;
            }
            Check(stateFilterOk, "perf index: state-filtered direction_list is consistent");

            const nlohmann::json taskList = parse(tm.TaskList("", 0, err));
            bool taskStateParity = taskList.value("ok", false);
            bool sawClosedTask = false;
            int listedTasks = 0;
            for (const auto& item : taskList.value("tasks", nlohmann::json::array())) {
                ++listedTasks;
                const std::string id = item.value("id", std::string());
                const nlohmann::json ts = tm.TaskState(id);
                if (item.value("state", std::string()) != ts.value("state", std::string())) taskStateParity = false;
                if (id == tClosed && item.value("state", std::string()) == "closed") sawClosedTask = true;
            }
            Check(taskStateParity && listedTasks >= 3,
                  "perf index: task_list states match task_state");
            Check(sawClosedTask, "perf index: task_list includes closed task state");

            const nlohmann::json changes = parse(tm.TaskQueueChanges(0, false, err));
            bool changesTaskParity = changes.value("ok", false);
            bool changesDirParity = changes.value("ok", false);
            for (const auto& item : changes.value("tasks", nlohmann::json::array())) {
                const std::string id = item.value("id", std::string());
                if (item.value("state", std::string()) != tm.TaskState(id).value("state", std::string())) {
                    changesTaskParity = false;
                }
            }
            for (const auto& item : changes.value("directions", nlohmann::json::array())) {
                const std::string id = item.value("id", std::string());
                if (item.value("state", std::string()) != tm.DirectionState(id).value("state", std::string())) {
                    changesDirParity = false;
                }
            }
            Check(changesTaskParity, "perf index: taskqueue_changes task states match task_state");
            Check(changesDirParity, "perf index: taskqueue_changes direction states match direction_state");
            tm.ShutdownTaskQueueManager();
        }

        // M-5: batched rev writes are flushed on stop and survive reload.
        const std::wstring revDir = dir + L"_perf_rev_batch";
        std::filesystem::remove_all(revDir);
        std::filesystem::create_directories(revDir);
        SetDataDirectoryOverride(revDir);
        uint64_t revBeforeStop = 0;
        {
            TaskQueueManager tm;
            std::string err;
            Check(parse(tm.TaskCreate("rev batch", "intent", "", "{}", err, kFallbackParams)).value("ok", false),
                  "perf M-5: task created");
            revBeforeStop = tm.GetCurrentRev();
            Check(revBeforeStop > 0, "perf M-5: rev advanced");
            tm.ShutdownTaskQueueManager();
            const nlohmann::json revDoc = parse(ReadFileUtf8Wide(PathJoinWide(revDir, L"taskqueue_rev.json")));
            Check(revDoc.value("last_rev", uint64_t(0)) == revBeforeStop,
                  "perf M-5: taskqueue_rev.json flushed on stop");
        }
        {
            TaskQueueManager tm;
            Check(tm.GetCurrentRev() == revBeforeStop,
                  "perf M-5: currentRev persists across reload after stop");
        }
        SetDataDirectoryOverride(dir);
    }

    // --- 2026-12-23 CL-01: TaskList / DirectionList effective version (R1) ---
    {
        auto parse = [](const std::string& s) {
            return nlohmann::json::parse(s, nullptr, false);
        };
        const std::wstring clDir = dir + L"_cl01_version";
        std::filesystem::remove_all(clDir);
        std::filesystem::create_directories(clDir);
        SetDataDirectoryOverride(clDir);

        ProcessManager clPm;
        TaskQueueManager clTm;
        clTm.SetProcessManager(&clPm);
        clPm.SetProcessFinishedCallback([&clTm](int pid, int ec, const std::string& kind) {
            clTm.OnProcessFinished(pid, ec, kind);
        });
        std::string err;

        const nlohmann::json task = parse(clTm.TaskCreate("CL-01 task", "effective version", "", "{}", err, kFallbackParams));
        const std::string taskId = task.value("id", std::string());
        Check(task.value("ok", false) && !taskId.empty(), "CL-01: task created");
        const nlohmann::json card = parse(clTm.CardAdd(
            taskId, "1-1", "CL-01 card", "## body\n", {}, "", kFallbackParams, "{}", err));
        const std::string dirId = card.value("directionId", std::string());
        Check(card.value("ok", false) && !dirId.empty(), "CL-01: card/direction created");

        // 1) Initial versions with btStateRev = 0.
        const nlohmann::json t0 = parse(clTm.TaskList("", 0, err, -1, 0, "", "", 0));
        const nlohmann::json d0 = parse(clTm.DirectionList("", "", 0, err, -1, 0));
        const int64_t vTask0 = t0.value("version", int64_t(-1));
        const int64_t vDir0 = d0.value("version", int64_t(-1));
        Check(t0.value("ok", false) && vTask0 >= 0, "CL-01: initial task_list version");
        Check(d0.value("ok", false) && vDir0 >= 0, "CL-01: initial direction_list version");

        // 2) No changes -> unchanged: true for both.
        const nlohmann::json t0b = parse(clTm.TaskList("", 0, err, vTask0, 0, "", "", 0));
        const nlohmann::json d0b = parse(clTm.DirectionList("", "", 0, err, vDir0, 0));
        Check(t0b.value("ok", false) && t0b.value("unchanged", false),
              "CL-01: task_list unchanged when nothing changed");
        Check(d0b.value("ok", false) && d0b.value("unchanged", false),
              "CL-01: direction_list unchanged when nothing changed");

        // 3) Job state change with btStateRev still 0 -> version advances for both lists.
        const std::string jobs = R"([{"id":"cl01-job","command":"cmd /c exit 0","summary":"cl01 job","timeoutSec":30,"maxAttempts":1}])";
        Check(parse(clTm.TaskQueueAdd("cl01q", jobs, 0, "", err, "", taskId)).value("ok", false),
              "CL-01: job added to task");
        Check(WaitForState(clTm, "cl01-job", "succeeded", 20000), "CL-01: job succeeded");

        const nlohmann::json t1 = parse(clTm.TaskList("", 0, err, vTask0, 0, "", "", 0));
        const nlohmann::json d1 = parse(clTm.DirectionList("", "", 0, err, vDir0, 0));
        const int64_t vTask1 = t1.value("version", int64_t(-1));
        const int64_t vDir1 = d1.value("version", int64_t(-1));
        Check(t1.value("ok", false) && !t1.value("unchanged", false) && vTask1 > vTask0,
              "CL-01: task_list advances after job state change");
        Check(d1.value("ok", false) && !d1.value("unchanged", false) && vDir1 > vDir0,
              "CL-01: direction_list advances after job state change");

        bool taskStateLatest = false;
        for (const auto& item : t1.value("tasks", nlohmann::json::array())) {
            if (item.value("id", std::string()) == taskId) {
                taskStateLatest = item.value("state", std::string()) ==
                                  clTm.TaskState(taskId).value("state", std::string());
            }
        }
        Check(taskStateLatest, "CL-01: task_list returns the latest task state");
        bool dirStateLatest = false;
        for (const auto& item : d1.value("directions", nlohmann::json::array())) {
            if (item.value("id", std::string()) == dirId) {
                dirStateLatest = item.value("state", std::string()) ==
                                 clTm.DirectionState(dirId).value("state", std::string());
            }
        }
        Check(dirStateLatest, "CL-01: direction_list returns the latest direction state");

        // 4) No job change, only btStateRev 0 -> 1 -> both lists advance.
        const nlohmann::json t2 = parse(clTm.TaskList("", 0, err, vTask1, 0, "", "", 1));
        const nlohmann::json d2 = parse(clTm.DirectionList("", "", 0, err, vDir1, 1));
        const int64_t vTask2 = t2.value("version", int64_t(-1));
        const int64_t vDir2 = d2.value("version", int64_t(-1));
        Check(t2.value("ok", false) && !t2.value("unchanged", false) && vTask2 > vTask1,
              "CL-01: task_list advances when btStateRev increases");
        Check(d2.value("ok", false) && !d2.value("unchanged", false) && vDir2 > vDir1,
              "CL-01: direction_list advances when btStateRev increases");

        // 5) Same version with btStateRev = 1 again -> unchanged: true.
        const nlohmann::json t3 = parse(clTm.TaskList("", 0, err, vTask2, 0, "", "", 1));
        const nlohmann::json d3 = parse(clTm.DirectionList("", "", 0, err, vDir2, 1));
        Check(t3.value("ok", false) && t3.value("unchanged", false),
              "CL-01: task_list unchanged again for the same version and btStateRev");
        Check(d3.value("ok", false) && d3.value("unchanged", false),
              "CL-01: direction_list unchanged again for the same version and btStateRev");

        clPm.SetProcessFinishedCallback(nullptr);
        clTm.ShutdownTaskQueueManager();
        clTm.SetProcessManager(nullptr);
        SetDataDirectoryOverride(dir);
    }

    // --- 2026-12-24 TD-01: Native task-to-task dependencies (after / afterAutoRun) ---
    {
        auto parse = [](const std::string& s) {
            return nlohmann::json::parse(s, nullptr, false);
        };
        const std::wstring tdDir = dir + L"_td01_task_deps";
        std::filesystem::remove_all(tdDir);
        std::filesystem::create_directories(tdDir);
        SetDataDirectoryOverride(tdDir);

        TaskQueueManager tdTm;
        std::string err;

        const std::string tA = "task_td_a";
        const std::string tB = "task_td_b";
        const std::string tC = "task_td_c";
        const std::string tD = "task_td_d";
        const std::string tX = "task_td_x";

        Check(parse(tdTm.TaskCreate("TD-01 A", "prereq", tA, "{}", err, kFallbackParams)).value("ok", false),
              "TD-01: create task A");
        Check(parse(tdTm.TaskCreate("TD-01 X", "second prereq", tX, "{}", err, kFallbackParams)).value("ok", false),
              "TD-01: create task X");

        // Unknown, empty, and self-dependency rejection on TaskCreate.
        Check(!parse(tdTm.TaskCreate("bad unknown", "", "", "{}", err, kFallbackParams, {"task_missing"})).value("ok", true),
              "TD-01: TaskCreate rejects unknown dependency task");
        Check(!parse(tdTm.TaskCreate("bad empty", "", "", "{}", err, kFallbackParams, {""})).value("ok", true),
              "TD-01: TaskCreate rejects empty dependency task");
        Check(!parse(tdTm.TaskCreate("bad self", "", "task_td_self", "{}", err, kFallbackParams, {"task_td_self"})).value("ok", true),
              "TD-01: TaskCreate rejects self-dependency");

        // Valid TaskCreate with after / afterAutoRun.
        Check(parse(tdTm.TaskCreate("TD-01 B", "auto chained", tB, "{}", err, kFallbackParams, {tA, tA}, true)).value("ok", false),
              "TD-01: create task B after A (autoRun=true, deduplicated)");
        Check(parse(tdTm.TaskCreate("TD-01 C", "manual chained", tC, "{}", err, kFallbackParams, {tA}, false)).value("ok", false),
              "TD-01: create task C after A (autoRun=false)");
        Check(parse(tdTm.TaskCreate("TD-01 D", "multi prereq", tD, "{}", err, kFallbackParams, {tA, tX}, true)).value("ok", false),
              "TD-01: create task D after A and X");

        // TaskUpdate validation: unknown, self, 2-node cycle (A -> B -> A), 3-node cycle (A -> E -> B -> A).
        Check(!parse(tdTm.TaskUpdate(tA, false, "", false, "", false, "", "", err, true, {"task_missing"})).value("ok", true),
              "TD-01: TaskUpdate rejects unknown dependency task");
        Check(!parse(tdTm.TaskUpdate(tA, false, "", false, "", false, "", "", err, true, {tA})).value("ok", true),
              "TD-01: TaskUpdate rejects self-dependency");
        Check(!parse(tdTm.TaskUpdate(tA, false, "", false, "", false, "", "", err, true, {tB})).value("ok", true),
              "TD-01: TaskUpdate rejects 2-node cycle A -> B -> A");
        const std::string tE = "task_td_e";
        Check(parse(tdTm.TaskCreate("TD-01 E", "chain", tE, "{}", err, kFallbackParams, {tB}, true)).value("ok", false),
              "TD-01: create task E after B");
        Check(!parse(tdTm.TaskUpdate(tA, false, "", false, "", false, "", "", err, true, {tE})).value("ok", true),
              "TD-01: TaskUpdate rejects 3-node cycle A -> E -> B -> A");

        // Clear E's after via TaskUpdate with empty vector.
        Check(parse(tdTm.TaskUpdate(tE, false, "", false, "", false, "", "", err, true, {})).value("ok", false),
              "TD-01: TaskUpdate clears after with empty vector");
        Check(tdTm.GetTaskWaitingFor(tE).empty(),
              "TD-01: GetTaskWaitingFor is empty after clearing after");

        // Add planned cards to task B: root 1-1 (empty after) and child 1-2 (after 1-1).
        Check(parse(tdTm.CardAdd(tB, "1-1", "Root card", "## root\n", {}, "", kFallbackParams, "{}", err)).value("ok", false),
              "TD-01: add root card 1-1 to B");
        Check(parse(tdTm.CardAdd(tB, "1-2", "Child card", "## child\n", {"1-1"}, "", kFallbackParams, "{}", err)).value("ok", false),
              "TD-01: add child card 1-2 to B");

        // While A is open: TaskOpenWhy, TaskShow, TaskList report task_waiting_for; GetAutoRunReadyCards(B) is empty.
        auto hasTaskWaitingFor = [](const nlohmann::json& whyArr, const std::string& depId) {
            if (!whyArr.is_array()) return false;
            for (const auto& w : whyArr) {
                if (w.value("kind", std::string()) == "task_waiting_for" &&
                    w.value("id", std::string()) == depId &&
                    w.value("waitingFor", std::string()) == depId &&
                    w.value("source", std::string()) == "task") {
                    return true;
                }
            }
            return false;
        };
        Check(hasTaskWaitingFor(tdTm.TaskOpenWhy(tB), tA),
              "TD-01: TaskOpenWhy(B) reports task_waiting_for A while A is open");
        const nlohmann::json showBOpen = parse(tdTm.TaskShow(tB, 10, err));
        Check(showBOpen.value("ok", false) &&
                  showBOpen.value("after", nlohmann::json::array()) == nlohmann::json::array({tA}) &&
                  showBOpen.value("waitingFor", nlohmann::json::array()) == nlohmann::json::array({tA}),
              "TD-01: TaskShow(B) exposes after and waitingFor while A is open");
        Check(tdTm.GetAutoRunReadyCards(tB).empty(),
              "TD-01: GetAutoRunReadyCards(B) is empty while A is open");
        Check(tdTm.GetDependentAutoRunTasks(tA).empty(),
              "TD-01: GetDependentAutoRunTasks(A) is empty while A is open");

        // Close A as failed -> still unsatisfied!
        Check(parse(tdTm.TaskClose(tA, "failed", "boom", err)).value("ok", false),
              "TD-01: close A as failed");
        Check(!tdTm.IsTaskSatisfiedForDep(tA),
              "TD-01: failed task does not satisfy dependency");
        Check(hasTaskWaitingFor(tdTm.TaskOpenWhy(tB), tA),
              "TD-01: TaskOpenWhy(B) still reports task_waiting_for A when A failed");
        Check(tdTm.GetAutoRunReadyCards(tB).empty(),
              "TD-01: GetAutoRunReadyCards(B) stays empty when A failed");

        // Reopen A and close as succeeded -> satisfies B and C, leaves D waiting on X.
        Check(parse(tdTm.TaskReopen(tA, "retry", err)).value("ok", false),
              "TD-01: reopen A");
        Check(parse(tdTm.TaskClose(tA, "succeeded", "done", err)).value("ok", false),
              "TD-01: close A as succeeded");
        Check(tdTm.IsTaskSatisfiedForDep(tA),
              "TD-01: succeeded task satisfies dependency");
        Check(!hasTaskWaitingFor(tdTm.TaskOpenWhy(tB), tA),
              "TD-01: TaskOpenWhy(B) clears task_waiting_for A after A succeeds");

        const nlohmann::json showBAfter = parse(tdTm.TaskShow(tB, 10, err));
        Check(showBAfter.value("ok", false) &&
                  showBAfter.value("waitingFor", nlohmann::json::array()).empty(),
              "TD-01: TaskShow(B) waitingFor is empty after A succeeds");

        const nlohmann::json listAfter = parse(tdTm.TaskList("", 0, err));
        bool listBMatched = false;
        bool listDMatched = false;
        for (const auto& item : listAfter.value("tasks", nlohmann::json::array())) {
            if (item.value("id", std::string()) == tB) {
                listBMatched = item.value("after", nlohmann::json::array()) == nlohmann::json::array({tA}) &&
                               item.value("waitingFor", nlohmann::json::array()).empty();
            } else if (item.value("id", std::string()) == tD) {
                listDMatched = item.value("after", nlohmann::json::array()) == nlohmann::json::array({tA, tX}) &&
                               item.value("waitingFor", nlohmann::json::array()) == nlohmann::json::array({tX});
            }
        }
        Check(listBMatched && listDMatched,
              "TD-01: TaskList exposes after and waitingFor on task items");

        const std::vector<std::string> readyB = tdTm.GetAutoRunReadyCards(tB);
        Check(readyB.size() == 1 && readyB[0] == "1-1",
              "TD-01: GetAutoRunReadyCards(B) returns root planned card 1-1 once A succeeds");

        const std::vector<std::string> depTasksA = tdTm.GetDependentAutoRunTasks(tA);
        Check(depTasksA.size() == 1 && depTasksA[0] == tB,
              "TD-01: GetDependentAutoRunTasks(A) returns B and omits C (afterAutoRun=false) and D (X open)");
        const std::vector<std::string> depTasksAll = tdTm.GetDependentAutoRunTasks("");
        Check(depTasksAll.size() == 1 && depTasksAll[0] == tB,
              "TD-01: GetDependentAutoRunTasks(\"\") returns B on startup recovery");

        // Close X as succeeded -> now D becomes ready!
        Check(parse(tdTm.TaskClose(tX, "succeeded", "done", err)).value("ok", false),
              "TD-01: close X as succeeded");
        const std::vector<std::string> depTasksX = tdTm.GetDependentAutoRunTasks(tX);
        Check(depTasksX.size() == 1 && depTasksX[0] == tD,
              "TD-01: GetDependentAutoRunTasks(X) returns D once both A and X succeed");

        tdTm.ShutdownTaskQueueManager();
        SetDataDirectoryOverride(dir);
    }

    // ---- PF-13: Performance & caching regression coverage ----
    {
        std::wstring pfDir = std::wstring(tmp) + L"pc_tq_pf13_" + std::to_wstring(GetCurrentProcessId());
        std::error_code pfEc;
        std::filesystem::remove_all(pfDir, pfEc);
        CreateDirectoryW(pfDir.c_str(), nullptr);
        SetDataDirectoryOverride(pfDir);

        // 1. CachedJsonFile / engine_health::Load / permit::Load / llm::Load
        {
            const std::wstring cjPath = PathJoinWide(pfDir, L"cached_test.json");
            WriteFileAtomicWide(cjPath, "{\"v\":1}");
            CachedJsonFile<int> cache;
            int parseCalls = 0;
            auto parser = [&parseCalls](const std::string& content, int& outVal, std::string& outErr) -> bool {
                ++parseCalls;
                auto j = nlohmann::json::parse(content, nullptr, false);
                if (!j.is_object() || !j.contains("v")) {
                    outErr = "bad";
                    return false;
                }
                outVal = j["v"].get<int>();
                return true;
            };
            int val = 0;
            std::string cErr;
            Check(cache.GetOrLoad(cjPath, parser, val, cErr) && val == 1 && parseCalls == 1,
                  "PF-13: CachedJsonFile parses on first load");
            Check(cache.GetOrLoad(cjPath, parser, val, cErr) && val == 1 && parseCalls == 1,
                  "PF-13: CachedJsonFile returns cached value without re-parsing");
            WriteFileAtomicWide(cjPath, "{\"v\":12345}");
            Check(cache.GetOrLoad(cjPath, parser, val, cErr) && val == 12345 && parseCalls == 2,
                  "PF-13: CachedJsonFile detects external file update");

            // engine_health::Load
            const std::wstring ehPath = engine_health::DefaultPath();
            engine_health::Store ehStore;
            ehStore.entries["claude/"] = engine_health::Entry::FromJson(
                {{"status", "down"}, {"reason", "rate_limited"}}, "claude", "");
            Check(engine_health::Save(ehPath, ehStore, cErr), "PF-13: engine_health::Save ok");
            engine_health::Store ehLoaded1, ehLoaded2;
            Check(engine_health::Load(ehPath, ehLoaded1, cErr) &&
                      engine_health::IsDown(ehLoaded1, "claude", ""),
                  "PF-13: engine_health::Load returns saved state");
            Check(engine_health::Load(ehPath, ehLoaded2, cErr) &&
                      engine_health::IsDown(ehLoaded2, "claude", ""),
                  "PF-13: engine_health::Load returns cached state when unchanged");
            ehStore.entries["codex/"] = engine_health::Entry::FromJson(
                {{"status", "down"}, {"reason", "provider_down"}}, "codex", "");
            WriteFileAtomicWide(ehPath, ehStore.ToJson().dump(2));
            engine_health::Store ehLoaded3;
            Check(engine_health::Load(ehPath, ehLoaded3, cErr) &&
                      engine_health::IsDown(ehLoaded3, "codex", ""),
                  "PF-13: engine_health::Load immediately detects external update");

            // permit::Load
            const std::wstring permPath = permit::DefaultPath();
            permit::Config permCfg;
            permit::Entry p1;
            p1.id = "perm_1";
            p1.kind = "network";
            p1.target = "example.com";
            p1.status = permit::kApproved;
            permCfg.permits.push_back(p1);
            Check(permit::Save(permPath, permCfg, cErr), "PF-13: permit::Save ok");
            permit::Config perm1, perm2;
            Check(permit::Load(permPath, perm1, cErr) && perm1.permits.size() == 1,
                  "PF-13: permit::Load returns saved config");
            Check(permit::Load(permPath, perm2, cErr) && perm2.permits.size() == 1,
                  "PF-13: permit::Load returns cached config when unchanged");
            permit::Entry p2 = p1;
            p2.id = "perm_2";
            p2.target = "example.org";
            permCfg.permits.push_back(p2);
            WriteFileAtomicWide(permPath, permCfg.ToJson().dump(2));
            permit::Config perm3;
            Check(permit::Load(permPath, perm3, cErr) && perm3.permits.size() == 2,
                  "PF-13: permit::Load immediately detects external update");

            // llm::Load
            const std::wstring llmPath = llm::DefaultPath();
            llm::Config llmCfg;
            llm::Entry le1;
            le1.engine = "claude";
            le1.model = "claude-sonnet";
            le1.status = "approved";
            le1.enabled = true;
            llmCfg.worker.push_back(le1);
            Check(llm::Save(llmPath, llmCfg, cErr), "PF-13: llm::Save ok");
            llm::Config llm1, llm2;
            Check(llm::Load(llmPath, llm1, cErr) && llm1.worker.size() == 1,
                  "PF-13: llm::Load returns saved config");
            Check(llm::Load(llmPath, llm2, cErr) && llm2.worker.size() == 1,
                  "PF-13: llm::Load returns cached config when unchanged");
            llm::Entry le2 = le1;
            le2.engine = "codex";
            le2.model = "gpt-5-codex";
            llmCfg.worker.push_back(le2);
            WriteFileAtomicWide(llmPath, llmCfg.ToJson().dump(2));
            llm::Config llm3;
            Check(llm::Load(llmPath, llm3, cErr) && llm3.worker.size() == 2,
                  "PF-13: llm::Load immediately detects external update");
        }

        // 2. Dirty-queue-only save & JobToJson completed / engine-down caching
        {
            TaskQueueManager pfTqm;
            std::string err;
            nlohmann::json addA = {
                {"id", "job-alpha"},
                {"name", "job-alpha"},
                {"summary", "alpha job"},
                {"command", "claude -p \"alpha\""},
                {"timeout_sec", 30},
                {"paused", true}
            };
            nlohmann::json addB = {
                {"id", "job-beta"},
                {"name", "job-beta"},
                {"summary", "beta job"},
                {"command", "echo beta"},
                {"timeout_sec", 30},
                {"paused", true}
            };
            std::string respA = pfTqm.TaskQueueAdd("pf_alpha", nlohmann::json::array({addA}).dump(), 0, "", err);
            std::string respB = pfTqm.TaskQueueAdd("pf_beta", nlohmann::json::array({addB}).dump(), 0, "", err);
            std::string idA = "job-alpha";
            std::string idB = "job-beta";
            Check(JsonGetBool(respA, "ok", false) && JsonGetBool(respB, "ok", false),
                  "PF-13: added jobs to pf_alpha and pf_beta");

            const std::wstring betaPath = PathJoinWide(PathJoinWide(pfDir, L"taskqueues"), L"pf_beta.json");
            const FileStamp betaBefore = GetFileStampWide(betaPath);
            Check(betaBefore.exists, "PF-13: pf_beta.json exists before mutation");

            // Mutate only job-alpha (cancel it -> terminal state, no hold_reason).
            std::string cancelResp = pfTqm.TaskQueueCancel(idA, err, "pf13 test");
            Check(JsonGetBool(cancelResp, "ok", false), "PF-13: TaskQueueCancel on pf_alpha ok");

            const FileStamp betaAfter = GetFileStampWide(betaPath);
            Check(betaAfter == betaBefore,
                  "PF-13: mutating job in pf_alpha leaves pf_beta.json mtime/size untouched");

            // Verify JobToJson does not attach hold_reason to completed/cancelled job and preserves cache
            // even when its engine ("claude") is marked down in engine-health.json.
            // Explicitly mark "claude" down here rather than relying on block 1's engine-health.json.
            const std::wstring ehPath2 = engine_health::DefaultPath();
            std::string ehErr2;
            engine_health::Store ehStore2;
            ehStore2.entries["claude/"] = engine_health::Entry::FromJson(
                {{"status", "down"}, {"reason", "rate_limited"}}, "claude", "");
            Check(engine_health::Save(ehPath2, ehStore2, ehErr2),
                  "PF-13: explicitly mark claude down for JobToJson cache test");
            std::string got1 = pfTqm.TaskQueueGet(idA, true, 0, err);
            std::string got2 = pfTqm.TaskQueueGet(idA, true, 0, err);
            nlohmann::json jA = ParseJobJson(got1);
            Check(jA.value("state", "") == "cancelled" && !jA.contains("hold_reason"),
                  "PF-13: JobToJson does not attach hold_reason to completed/cancelled job when engine is down");
            Check(!got1.empty() && got1 == got2,
                  "PF-13: JobToJson preserves cached JSON across repeated reads when engine is down");

            pfTqm.ShutdownTaskQueueManager();
        }

        // 3. DirectionStore / TaskStore internal saves do not trigger redundant external reload
        {
            const std::wstring dsDir = PathJoinWide(pfDir, L"directions");
            DirectionStore ds;
            ds.Open(dsDir);
            std::string err;
            nlohmann::json dRec = {{"id", "dir_pf13"}, {"title", "Initial"}, {"rev", 1}};
            Check(ds.Create(dRec, err), "PF-13: DirectionStore::Create ok");
            dRec["title"] = "Updated internally";
            dRec["rev"] = 2;
            Check(ds.Save(dRec, err), "PF-13: DirectionStore::Save ok");
            Check(!ds.ReloadExternal() && !ds.TakeExternalAnyChange() && ds.TakeExternalChangedIds().empty(),
                  "PF-13: DirectionStore internal saves do not trigger redundant external reload");

            // External edit must still be detected immediately.
            nlohmann::json dExt = dRec;
            dExt["title"] = "Updated externally with longer title";
            WriteFileAtomicWide(PathJoinWide(dsDir, L"dir_pf13.json"), dExt.dump(2));
            Check(ds.ReloadExternal(), "PF-13: DirectionStore detects external edit");
            const std::vector<std::string> dIds = ds.TakeExternalChangedIds();
            Check(ds.TakeExternalAnyChange() && dIds.size() == 1 && dIds[0] == "dir_pf13",
                  "PF-13: DirectionStore reports external changed id");
            nlohmann::json dGot;
            Check(ds.Get("dir_pf13", dGot) && dGot.value("title", "") == "Updated externally with longer title",
                  "PF-13: DirectionStore::Get reflects external edit");

            const std::wstring tsDir = PathJoinWide(pfDir, L"tasks");
            TaskStore ts;
            ts.Open(tsDir);
            nlohmann::json tRec = {{"id", "task_pf13"}, {"title", "Initial task"}, {"rev", 1}};
            Check(ts.Create(tRec, err), "PF-13: TaskStore::Create ok");
            tRec["title"] = "Updated task internally";
            tRec["rev"] = 2;
            Check(ts.Save(tRec, err), "PF-13: TaskStore::Save ok");
            Check(ts.AppendLog("task_pf13", {{"kind", "note"}, {"text", "internal log"}}, err),
                  "PF-13: TaskStore::AppendLog ok");
            Check(!ts.ReloadExternal() && !ts.TakeExternalAnyChange() && ts.TakeExternalChangedIds().empty(),
                  "PF-13: TaskStore internal saves/logs do not trigger redundant external reload");

            nlohmann::json tExt = tRec;
            tExt["title"] = "Updated task externally with longer title";
            WriteFileAtomicWide(PathJoinWide(tsDir, L"task_pf13.json"), tExt.dump(2));
            Check(ts.ReloadExternal(), "PF-13: TaskStore detects external edit");
            const std::vector<std::string> tIds = ts.TakeExternalChangedIds();
            Check(ts.TakeExternalAnyChange() && tIds.size() == 1 && tIds[0] == "task_pf13",
                  "PF-13: TaskStore reports external changed id");
            nlohmann::json tGot;
            Check(ts.Get("task_pf13", tGot) && tGot.value("title", "") == "Updated task externally with longer title",
                  "PF-13: TaskStore::Get reflects external edit");
        }

        // 4. PF-04a: an internal store write causes no directory scan on the next read, and external
        //    adds, edits and deletes are still picked up, including right after an internal write.
        {
            const std::wstring dsDir = PathJoinWide(pfDir, L"directions_pf04a");
            DirectionStore ds;
            ds.Open(dsDir);
            std::string err;
            nlohmann::json dRec = {{"id", "dir_pf04a"}, {"title", "Initial"}, {"rev", 1}};
            Check(ds.Create(dRec, err), "PF-04a: DirectionStore::Create ok");
            // A notification that arrives later than kOwnWriteAwaitMs is answered with a safe scan
            // (seen on a busy PC), so one scan-free try out of three is enough here.
            bool dScanFree = false;
            for (int attempt = 0; attempt < 3 && !dScanFree; ++attempt) {
                const uint64_t dScans = DirectionStore::DirectoryScanCountForTest();
                dRec["title"] = "Internal save";
                dRec["rev"] = 2 + attempt;
                Check(ds.Save(dRec, err), "PF-04a: DirectionStore::Save ok");
                Check(!ds.ReloadExternal(), "PF-04a: an internal save is not reported as external");
                dScanFree = DirectionStore::DirectoryScanCountForTest() == dScans;
            }
            Check(dScanFree,
                  "PF-04a: DirectionStore internal save causes no directory scan on the next read");

            nlohmann::json dExt = {{"id", "dir_pf04a_ext"}, {"title", "External add"}, {"rev", 1}};
            WriteFileAtomicWide(PathJoinWide(dsDir, L"dir_pf04a_ext.json"), dExt.dump(2));
            Check(ds.ReloadExternal() && ds.Exists("dir_pf04a_ext"),
                  "PF-04a: DirectionStore external add right after an internal save is picked up");
            dExt["title"] = "External edit";
            WriteFileAtomicWide(PathJoinWide(dsDir, L"dir_pf04a_ext.json"), dExt.dump(2));
            nlohmann::json dGot;
            Check(ds.ReloadExternal() && ds.Get("dir_pf04a_ext", dGot) && dGot.value("title", "") == "External edit",
                  "PF-04a: DirectionStore external edit is picked up");
            std::error_code dRmEc;
            std::filesystem::remove(PathJoinWide(dsDir, L"dir_pf04a_ext.json"), dRmEc);
            Check(ds.ReloadExternal() && !ds.Exists("dir_pf04a_ext"),
                  "PF-04a: DirectionStore external delete is picked up");

            const std::wstring tsDir = PathJoinWide(pfDir, L"tasks_pf04a");
            TaskStore ts;
            ts.Open(tsDir);
            nlohmann::json tRec = {{"id", "task_pf04a"}, {"title", "Initial task"}, {"rev", 1}};
            Check(ts.Create(tRec, err), "PF-04a: TaskStore::Create ok");
            bool tScanFree = false;
            for (int attempt = 0; attempt < 3 && !tScanFree; ++attempt) {
                const uint64_t tScans = TaskStore::DirectoryScanCountForTest();
                Check(ts.AppendLog("task_pf04a", {{"kind", "note"}, {"text", "internal log"}}, err),
                      "PF-04a: TaskStore::AppendLog ok");
                tRec["title"] = "Internal save";
                tRec["rev"] = 2 + attempt;
                Check(ts.Save(tRec, err), "PF-04a: TaskStore::Save ok");
                Check(!ts.ReloadExternal(), "PF-04a: an internal save or log append is not reported as external");
                tScanFree = TaskStore::DirectoryScanCountForTest() == tScans;
            }
            Check(tScanFree,
                  "PF-04a: TaskStore internal save and log append cause no directory scan on the next read");

            nlohmann::json tExt = {{"id", "task_pf04a_ext"}, {"title", "External add"}, {"rev", 1}};
            WriteFileAtomicWide(PathJoinWide(tsDir, L"task_pf04a_ext.json"), tExt.dump(2));
            Check(ts.ReloadExternal() && ts.Exists("task_pf04a_ext"),
                  "PF-04a: TaskStore external add right after an internal save is picked up");
            tExt["title"] = "External edit";
            WriteFileAtomicWide(PathJoinWide(tsDir, L"task_pf04a_ext.json"), tExt.dump(2));
            nlohmann::json tGot;
            Check(ts.ReloadExternal() && ts.Get("task_pf04a_ext", tGot) && tGot.value("title", "") == "External edit",
                  "PF-04a: TaskStore external edit is picked up");
            std::error_code tRmEc;
            std::filesystem::remove(PathJoinWide(tsDir, L"task_pf04a_ext.json"), tRmEc);
            Check(ts.ReloadExternal() && !ts.Exists("task_pf04a_ext"),
                  "PF-04a: TaskStore external delete is picked up");
        }

        // 5. PF-04a: repeated internal saves, saves on threads that exit, log appends, and an
        //    external edit right after an internal save. Run for DirectionStore and TaskStore.
        {
            using Clock = std::chrono::steady_clock;
            auto elapsedMs = [](Clock::time_point t0) {
                return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
            };
            // The median ignores the few saves that hit a disk or scheduler stall, but still rises
            // when every save waits (50 ms quiet wait, 100 ms kOwnWriteAwaitMs).
            auto medianMs = [](std::vector<double> v) {
                std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
                return v[v.size() / 2];
            };
            // A late notification costs one safe scan, so a busy PC may add a few. The defect these
            // checks guard against scans on every save (40 or more).
            constexpr uint64_t kMaxStrayScans = 4;
            auto runStoreChecks = [&](auto& store, uint64_t (*scanCount)(), const std::wstring& storeDir,
                                      const std::string& prefix, const std::string& label) {
                const std::string idA = prefix + "a";
                const std::string idB = prefix + "b";
                std::string e;
                nlohmann::json a = {{"id", idA}, {"title", "0"}, {"rev", 1}};
                nlohmann::json b = {{"id", idB}, {"title", "0"}, {"rev", 1}};
                store.Open(storeDir);
                Check(store.Create(a, e) && store.Create(b, e), label + ": two records created");

                // a) 40 internal saves, each followed by a read: no scan per save, fast, no lost update.
                {
                    const uint64_t before = scanCount();
                    bool ok = true;
                    std::vector<double> times;
                    for (int i = 1; i <= 40; ++i) {
                        const auto t0 = Clock::now();
                        a["title"] = std::to_string(i);
                        a["rev"] = i + 1;
                        ok = store.Save(a, e) && ok;
                        store.ReloadExternal();
                        times.push_back(elapsedMs(t0));
                    }
                    const uint64_t scans = scanCount() - before;
                    const double ms = medianMs(times);
                    nlohmann::json got;
                    Check(ok && store.Get(idA, got) && got.value("title", "") == "40",
                          label + " a: 40 internal save+read cycles keep the last value");
                    Check(scans <= kMaxStrayScans, label + " a: internal save+read cycles do not scan per save (" +
                                                       std::to_string(scans) + " scans in 40)");
                    Check(ms < 10.0, label + " a: median save+read cycle is under 10 ms (" + std::to_string(ms) + ")");
                }

                // b) the same loop, each iteration on a new thread that exits. The watch must survive
                //    the exit: Windows cancels the pending I/O of a thread that ends.
                //    Only the store calls are timed: on a busy PC an empty thread alone took 100 ms.
                {
                    const uint64_t before = scanCount();
                    std::atomic<bool> ok{true};
                    std::vector<double> times;
                    for (int i = 1; i <= 40; ++i) {
                        std::thread th([&, i] {
                            nlohmann::json r = {{"id", idB}, {"title", "t" + std::to_string(i)}, {"rev", 100 + i}};
                            std::string te;
                            const auto t0 = Clock::now();
                            if (!store.Save(r, te)) ok = false;
                            store.ReloadExternal();
                            times.push_back(elapsedMs(t0));
                        });
                        th.join();
                    }
                    const uint64_t scans = scanCount() - before;
                    const double ms = medianMs(times);
                    nlohmann::json got;
                    Check(ok.load() && store.Get(idB, got) && got.value("title", "") == "t40",
                          label + " b: saves on exiting threads keep the last value");
                    Check(scans <= kMaxStrayScans, label + " b: saves on exiting threads do not scan per save (" +
                                                       std::to_string(scans) + " scans in 40)");
                    Check(ms < 10.0, label + " b: median save on an exiting thread is under 10 ms (" +
                                         std::to_string(ms) + ")");
                }

                // d) an internal save followed at once by an external edit of another record: the
                //    edit is visible within 200 ms.
                {
                    const std::wstring bPath = PathJoinWide(storeDir, Utf8ToWide(idB + ".json"));
                    bool allVisible = true;
                    for (int i = 1; i <= 40; ++i) {
                        a["title"] = "d" + std::to_string(i);
                        a["rev"] = 200 + i;
                        const std::string want = "e" + std::to_string(i);
                        const bool savedA = store.Save(a, e);
                        b["title"] = want;
                        b["rev"] = 300 + i;
                        WriteFileAtomicWide(bPath, b.dump(2));
                        const auto t1 = Clock::now();
                        bool seen = false;
                        nlohmann::json got;
                        while (!seen && elapsedMs(t1) < 200.0) {
                            store.ReloadExternal();
                            seen = store.Get(idB, got) && got.value("title", "") == want;
                        }
                        allVisible = allVisible && savedA && seen;
                    }
                    Check(allVisible, label + " d: 40 external edits after internal saves are visible within 200 ms");
                }
            };

            const std::wstring dsLoopDir = PathJoinWide(pfDir, L"directions_pf04a_loop");
            DirectionStore dsLoop;
            runStoreChecks(dsLoop, &DirectionStore::DirectoryScanCountForTest, dsLoopDir, "dir_pf04a_", "DirectionStore");

            const std::wstring tsLoopDir = PathJoinWide(pfDir, L"tasks_pf04a_loop");
            TaskStore tsLoop;
            runStoreChecks(tsLoop, &TaskStore::DirectoryScanCountForTest, tsLoopDir, "task_pf04a_", "TaskStore");

            // c) 20 consecutive log appends, then a read: no scan, and every line is stored.
            {
                const std::wstring logDir = PathJoinWide(pfDir, L"tasks_pf04a_log");
                TaskStore ls;
                ls.Open(logDir);
                std::string e;
                nlohmann::json rec = {{"id", "task_pf04a_log"}, {"title", "log"}, {"rev", 1}};
                Check(ls.Create(rec, e), "PF-04a c: log task created");
                // As above: a late notification costs one safe scan, so one scan-free round of three
                // is enough.
                bool scanFree = false;
                size_t lines = 0;
                for (int attempt = 0; attempt < 3 && !scanFree; ++attempt) {
                    const uint64_t before = TaskStore::DirectoryScanCountForTest();
                    bool ok = true;
                    for (int i = 1; i <= 20; ++i) {
                        ok = ls.AppendLog("task_pf04a_log", {{"kind", "note"}, {"n", i}}, e) && ok;
                    }
                    lines += 20;
                    const bool changed = ls.ReloadExternal();
                    Check(ok, "PF-04a c: 20 AppendLog calls succeed");
                    Check(!changed, "PF-04a c: 20 log appends are not reported as external changes");
                    scanFree = TaskStore::DirectoryScanCountForTest() == before;
                }
                Check(scanFree, "PF-04a c: 20 consecutive AppendLog calls then a read cause no directory scan");
                Check(ls.ReadLog("task_pf04a_log", 0).size() == lines, "PF-04a c: all log lines are stored");
            }
        }

        // 6. PF-04a review fix 2: a Save whose rename is blocked (the record's .json is held open with
        //    FILE_SHARE_READ only, so MoveFileExW cannot replace it) must return quickly, because the
        //    store mutex is held. After the handle is closed, an external edit must still be seen by
        //    the next ReloadExternal.
        {
            using Clock = std::chrono::steady_clock;
            auto blockedSaveCheck = [&](auto& store, const std::wstring& storeDir, const std::string& id,
                                        const std::string& label) {
                std::string e;
                nlohmann::json rec = {{"id", id}, {"title", "before"}, {"rev", 1}};
                store.Open(storeDir);
                Check(store.Create(rec, e), label + " blocked-rename: record created");
                const std::wstring path = PathJoinWide(storeDir, Utf8ToWide(id + ".json"));
                HANDLE held = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                Check(held != INVALID_HANDLE_VALUE, label + " blocked-rename: record .json held open");

                rec["title"] = "blocked";
                rec["rev"] = 2;
                const auto t0 = Clock::now();
                const bool saved = store.Save(rec, e);
                const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
                Check(saved, label + " blocked-rename: Save returns true while the record is held open");
                Check(ms < 500.0, label + " blocked-rename: Save returns in under 500 ms (took " +
                                      std::to_string(static_cast<long long>(ms)) + " ms)");
                if (held != INVALID_HANDLE_VALUE) CloseHandle(held);

                nlohmann::json ext = {{"id", id}, {"title", "external"}, {"rev", 3}};
                WriteFileAtomicWide(path, ext.dump(2));
                Check(store.ReloadExternal(), label + " blocked-rename: external edit after the blocked save is reported");
                nlohmann::json got;
                Check(store.Get(id, got) && got.value("title", "") == "external",
                      label + " blocked-rename: next ReloadExternal shows the external edit");
            };

            DirectionStore dsBlk;
            blockedSaveCheck(dsBlk, PathJoinWide(pfDir, L"directions_pf04a_blk"), "dir_pf04a_blk", "DirectionStore");

            TaskStore tsBlk;
            blockedSaveCheck(tsBlk, PathJoinWide(pfDir, L"tasks_pf04a_blk"), "task_pf04a_blk", "TaskStore");
        }

        SetDataDirectoryOverride(dir);
        std::filesystem::remove_all(pfDir, pfEc);
    }

    // ---- 7. PF-04b: indexed state, memoized never-runnable count, dependents map, process-id hint ----
    {
        std::wstring pbDir = std::wstring(tmp) + L"pc_tq_pf04b_" + std::to_wstring(GetCurrentProcessId());
        std::error_code pbEc;
        std::filesystem::remove_all(pbDir, pbEc);
        CreateDirectoryW(pbDir.c_str(), nullptr);
        SetDataDirectoryOverride(pbDir);
        {
            ProcessManager pbPm;
            TaskQueueManager pbTqm;
            pbTqm.SetProcessManager(&pbPm);
            pbPm.SetProcessFinishedCallback([&pbTqm](int pid, int ec, const std::string& kind) {
                pbTqm.OnProcessFinished(pid, ec, kind);
            });
            std::string e;
            auto findJob = [](const nlohmann::json& doc, const std::string& id) -> nlohmann::json {
                if (!doc.is_object() || !doc.contains("jobs") || !doc["jobs"].is_array()) return nlohmann::json();
                for (const auto& j : doc["jobs"]) {
                    if (j.is_object() && j.value("id", std::string()) == id) return j;
                }
                return nlohmann::json();
            };

            // a. PB_F fails; PB_X waits on it (success) and is blocked; PB_Y waits on X (done), which is
            //    blocked, so PB_Y can never run.
            const std::string fJobs = "["
                "{\"id\":\"PB_F\",\"command\":\"cmd /c exit 1\",\"summary\":\"F\",\"timeoutSec\":30,\"maxAttempts\":1},"
                "{\"id\":\"PB_X\",\"command\":\"cmd /c exit 0\",\"summary\":\"X\",\"timeoutSec\":30,\"dependsOn\":[\"PB_F\"]},"
                "{\"id\":\"PB_Y\",\"command\":\"cmd /c exit 0\",\"summary\":\"Y\",\"timeoutSec\":30,"
                "\"dependsOn\":[{\"id\":\"PB_X\",\"on\":\"done\"}]}"
                "]";
            Check(JsonGetBool(pbTqm.TaskQueueAdd("pbq1", fJobs, 1, "", e), "ok", false),
                  "PF-04b: failure chain added: " + e);
            Check(WaitForState(pbTqm, "PB_F", "failed", 20000), "PF-04b: PB_F fails");
            Check(WaitForState(pbTqm, "PB_X", "blocked", 10000), "PF-04b: PB_X is blocked by the failed PB_F");

            // b. Ladder: 24 levels, each job depends on both jobs of the level below, the root PB_R is
            //    running. Without the never-runnable memo this walk is 2^24 paths per call.
            std::string lJobs = "["
                "{\"id\":\"PB_R\",\"command\":\"ping -n 30 127.0.0.1\",\"summary\":\"R\",\"timeoutSec\":120}";
            for (int lvl = 0; lvl < 24; ++lvl) {
                for (const char side : {'a', 'b'}) {
                    const std::string id = "PB_L" + std::to_string(lvl) + side;
                    const std::string deps = (lvl == 0)
                        ? std::string("[\"PB_R\"]")
                        : "[\"PB_L" + std::to_string(lvl - 1) + "a\",\"PB_L" + std::to_string(lvl - 1) + "b\"]";
                    lJobs += ",{\"id\":\"" + id + "\",\"command\":\"cmd /c exit 0\",\"summary\":\"L\",\"timeoutSec\":30,"
                             "\"dependsOn\":" + deps + "}";
                }
            }
            lJobs += "]";
            Check(JsonGetBool(pbTqm.TaskQueueAdd("pbq2", lJobs, 1, "", e), "ok", false), "PF-04b: ladder added: " + e);
            Check(WaitForState(pbTqm, "PB_R", "running", 15000), "PF-04b: ladder root PB_R runs");

            const auto t0 = std::chrono::steady_clock::now();
            const TaskQueueCounts lc = pbTqm.GetJobCounts();
            const double countMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            Check(lc.running == 1, "PF-04b: GetJobCounts sees the one running job");
            Check(lc.blocked == 1, "PF-04b: GetJobCounts sees the blocked PB_X");
            Check(lc.pending == 49, "PF-04b: GetJobCounts counts 48 ladder jobs and PB_Y as pending: " + std::to_string(lc.pending));
            Check(lc.neverRunnablePending == 1,
                  "PF-04b: only PB_Y is never runnable (ladder jobs wait on a running job): " +
                      std::to_string(lc.neverRunnablePending));
            Check(countMs < 1500.0, "PF-04b: GetJobCounts on a 24-level diamond ladder is fast (" +
                                        std::to_string(static_cast<long long>(countMs)) + " ms)");

            // c. Graph: root PB_Y keeps its upstream (PB_X, PB_F) and its dependents, and nothing from pbq2.
            const nlohmann::json gj = nlohmann::json::parse(pbTqm.TaskQueueGraph("", "PB_Y", e), nullptr, false);
            const nlohmann::json gF = findJob(gj, "PB_F");
            const nlohmann::json gX = findJob(gj, "PB_X");
            const nlohmann::json gY = findJob(gj, "PB_Y");
            Check(gF.is_object() && gF["dependents"] == nlohmann::json::array({"PB_X"}),
                  "PF-04b: graph dependents of PB_F are [PB_X]");
            Check(gX.is_object() && gX["dependents"] == nlohmann::json::array({"PB_Y"}),
                  "PF-04b: graph dependents of PB_X are [PB_Y]");
            Check(gY.is_object() && gY["dependents"].empty(), "PF-04b: graph PB_Y has no dependents");
            Check(gY.is_object() && gY["waiting_for"] == nlohmann::json::array({"PB_X"}),
                  "PF-04b: graph PB_Y waits for PB_X");
            Check(findJob(gj, "PB_R").is_null() && findJob(gj, "PB_L0a").is_null(),
                  "PF-04b: graph with a root leaves out unrelated jobs");

            // d. Retry: PB_RETRY fails on both attempts, so its process ends twice; each end must reach the
            //    job through the process-id hint (or the full scan) and the job must finish as failed.
            const std::string rJobs = "["
                "{\"id\":\"PB_RETRY\",\"command\":\"cmd /c exit 1\",\"summary\":\"retry\",\"timeoutSec\":30,\"maxAttempts\":2},"
                "{\"id\":\"PB_OK\",\"command\":\"cmd /c exit 0\",\"summary\":\"ok\",\"timeoutSec\":30}"
                "]";
            Check(JsonGetBool(pbTqm.TaskQueueAdd("pbq3", rJobs, 1, "", e), "ok", false), "PF-04b: retry jobs added: " + e);
            Check(WaitForState(pbTqm, "PB_RETRY", "failed", 30000), "PF-04b: PB_RETRY fails after its second attempt");
            Check(WaitForState(pbTqm, "PB_OK", "succeeded", 20000), "PF-04b: PB_OK succeeds (its process end is matched)");

            Check(JsonGetBool(pbTqm.TaskQueueCancel("PB_R", e), "ok", false), "PF-04b: ladder root cancelled");
            Check(WaitForState(pbTqm, "PB_R", "cancelled", 15000), "PF-04b: PB_R is cancelled");
        }
        SetDataDirectoryOverride(dir);
        std::filesystem::remove_all(pbDir, pbEc);
    }

    // ---- 8. dependsOn start conditions: checkPassed / checkFailed / done ----
    {
        std::wstring cfDir = std::wstring(tmp) + L"pc_tq_depon_" + std::to_wstring(GetCurrentProcessId());
        std::error_code cfEc;
        std::filesystem::remove_all(cfDir, cfEc);
        CreateDirectoryW(cfDir.c_str(), nullptr);
        SetDataDirectoryOverride(cfDir);
        std::string e;
        auto skippedBy = [](TaskQueueManager& m, const std::string& id) {
            TaskQueueJob j;
            return m.GetJobSnapshot(id, j) && j.state == "closed" ? j.skippedBy : std::string("<not skipped>");
        };
        {
            ProcessManager cfPm;
            TaskQueueManager cfTqm;
            cfTqm.SetProcessManager(&cfPm);
            cfPm.SetProcessFinishedCallback([&cfTqm](int pid, int ec, const std::string& kind) {
                cfTqm.OnProcessFinished(pid, ec, kind);
            });
            auto job = [&](const std::string& id, const std::string& cmd, const std::string& dep, const std::string& on) {
                nlohmann::json j = {{"id", id}, {"command", cmd}, {"summary", id}, {"timeoutSec", 30},
                                    {"maxAttempts", 1}, {"cwd", WideToUtf8(cfDir)}};
                if (!dep.empty()) j["dependsOn"] = nlohmann::json::array({{{"id", dep}, {"on", on}}});
                return j;
            };
            const std::string ok = "cmd /c exit 0";
            const std::string bad = "cmd /c exit 1";
            cfTqm.TaskQueueAdd("cfbad", nlohmann::json::array({job("CF_A0", ok, "", ""),
                               job("CF_A1", ok, "CF_A0", "failure")}).dump(), 1, "", e);
            Check(e.find("checkFailed") != std::string::npos, "dep on: an unknown condition is refused: " + e);

            // The checks pass: the checkFailed branch is skipped, and so is what needs it.
            Check(JsonGetBool(cfTqm.TaskQueueAdd("cf1", nlohmann::json::array({
                      job("CF_OK", ok, "", ""), job("CF_OK_NEXT", ok, "CF_OK", "checkPassed"),
                      job("CF_OK_FIX", ok, "CF_OK", "checkFailed"), job("CF_OK_FIX2", ok, "CF_OK_FIX", "success"),
                      job("CF_OK_CLEAN", ok, "CF_OK_FIX", "done")}).dump(), 1, "", e), "ok", false),
                  "dep on: passing chain added: " + e);
            Check(WaitForState(cfTqm, "CF_OK_NEXT", "succeeded", 20000), "dep on: checkPassed starts after a pass");
            Check(WaitForState(cfTqm, "CF_OK_CLEAN", "succeeded", 20000), "dep on: done starts after a skipped job");
            Check(skippedBy(cfTqm, "CF_OK_FIX") == "CF_OK", "dep on: checkFailed is skipped after a pass");
            Check(skippedBy(cfTqm, "CF_OK_FIX2") == "CF_OK_FIX", "dep on: a skip is passed on");
            TaskQueueJob fix;
            Check(cfTqm.GetJobSnapshot("CF_OK_FIX", fix) && fix.attempts.empty(), "dep on: a skipped job never ran");
            const std::string dirState = cfTqm.DirectionState(fix.directionId).value("state", std::string());
            Check(dirState == "succeeded", "dep on: a skipped job does not fail its direction: " + dirState);

            // The checks fail: only the checkFailed branch runs. CF_BAD passes once the marker exists.
            const std::string marker = "cmd /c dir cf_marker.txt";
            Check(JsonGetBool(cfTqm.TaskQueueAdd("cf2", nlohmann::json::array({
                      job("CF_BAD", marker, "", ""), job("CF_BAD_NEXT", bad, "CF_BAD", "checkPassed"),
                      job("CF_BAD_FIX", ok, "CF_BAD", "checkFailed"),
                      job("CF_NEXT_FIX", ok, "CF_BAD_NEXT", "checkFailed")}).dump(), 1, "", e), "ok", false),
                  "dep on: failing chain added: " + e);
            Check(WaitForState(cfTqm, "CF_BAD_FIX", "succeeded", 20000), "dep on: checkFailed starts after a failure");
            Check(WaitForState(cfTqm, "CF_BAD_NEXT", "blocked", 5000), "dep on: checkPassed is blocked by a failure");
            Check(skippedBy(cfTqm, "CF_NEXT_FIX") == "CF_BAD_NEXT", "dep on: a blocked job did not fail its checks");

            // A retry changes the outcome, so the skip is undone: CF_BAD_NEXT now runs and fails.
            std::ofstream(std::filesystem::path(PathJoinWide(cfDir, L"cf_marker.txt"))) << "x";
            Check(JsonGetBool(cfTqm.TaskQueueRetry("CF_BAD", true, false, e), "ok", false), "dep on: retry: " + e);
            Check(WaitForState(cfTqm, "CF_BAD_NEXT", "failed", 20000), "dep on: the unblocked job runs");
            Check(WaitForState(cfTqm, "CF_NEXT_FIX", "succeeded", 20000), "dep on: a skipped job comes back");

            // link takes the same names; removing the dependency job keeps the skip.
            Check(JsonGetBool(cfTqm.TaskQueueAdd("cf3", nlohmann::json::array({
                      job("CF_L0", "ping -n 3 127.0.0.1", "", ""), job("CF_L1", ok, "CF_L0", "done")}).dump(), 1, "", e),
                              "ok", false), "dep on: link jobs added: " + e);
            cfTqm.TaskQueueUnlink("CF_L1", "CF_L0", e);
            Check(JsonGetBool(cfTqm.TaskQueueLink("CF_L1", "CF_L0", "checkFailed", e), "ok", false),
                  "dep on: link accepts checkFailed: " + e);
            Check(WaitForState(cfTqm, "CF_L1", "closed", 20000), "dep on: the linked job is skipped");
            // An LLM worker judged by its exit code only is worth a warning when a job depends on the
            // outcome. CW_HOLD keeps the workers from starting.
            auto checked = job("CW_CHECKED", "claude -p x", "CW_HOLD", "checkPassed");
            checked["success"] = {{"contentFile", "r.md"}, {"contentRegex", "^Status: DONE"}};
            const nlohmann::json cw = nlohmann::json::parse(cfTqm.TaskQueueAdd("cf4", nlohmann::json::array({
                job("CW_HOLD", "ping -n 60 127.0.0.1", "", ""), job("CW_WORKER", "claude -p x", "CW_HOLD", "checkPassed"),
                checked, job("CW_N1", ok, "CW_WORKER", "checkPassed"), job("CW_N2", ok, "CW_WORKER", "checkFailed"),
                job("CW_N3", ok, "CW_CHECKED", "checkPassed")}).dump(), 1, "", e), nullptr, false);
            int unchecked = 0;
            std::string uncheckedJob;
            for (const auto& w : cw.value("warnings", nlohmann::json::array())) {
                if (w.value("warning", std::string()) != "worker_result_unchecked") continue;
                ++unchecked;
                uncheckedJob = w.value("job", std::string());
            }
            Check(unchecked == 1 && uncheckedJob == "CW_WORKER",
                  "dep on: only the unchecked LLM worker is warned about: " + cw.dump());
            // A findstr job that only looks for the Status line: contentRegex does this better. The same
            // advice comes from a dry run, and an ordinary findstr job gets none.
            const std::string statusJobs = nlohmann::json::array({
                job("CS_WORKER", "claude -p x", "CW_HOLD", "checkPassed"),
                job("CS_CHECK", "findstr /B /C:\"Status: DONE\" report.md", "CS_WORKER", "checkPassed"),
                job("CS_CHECK2", "cmd /c findstr /C:\"Status: DONE\" report.md", "CS_WORKER", "done"),
                job("CS_OTHER", "findstr /C:\"error\" build.log", "CW_HOLD", "checkPassed")}).dump();
            auto countStatus = [](const nlohmann::json& r) {
                int n = 0;
                for (const auto& w : r.value("warnings", nlohmann::json::array())) {
                    if (w.value("code", std::string()) == "status_check_job" &&
                        w.value("dependency", std::string()) == "CS_WORKER") ++n;
                    if (w.value("code", std::string()) == "worker_result_unchecked") n += 100;
                }
                return n;
            };
            const nlohmann::json cs = nlohmann::json::parse(
                cfTqm.TaskQueueAdd("cf4", statusJobs, 1, "", e), nullptr, false);
            Check(countStatus(cs) == 2, "dep on: findstr Status jobs get advice: " + cs.dump());
            cfTqm.TaskQueueCancel("CW_HOLD", e);

            cfTqm.TaskQueueRemove("CF_L0", false, e);
            cfTqm.TaskQueueLink("CF_BAD_NEXT", "CF_OK", "success", e);
            Check(skippedBy(cfTqm, "CF_L1") == "CF_L0", "dep on: still skipped after its dependency is removed");
        }
        {
            TaskQueueManager reloaded;
            Check(skippedBy(reloaded, "CF_OK_FIX") == "CF_OK", "dep on: the skip survives a restart");
        }
        SetDataDirectoryOverride(dir);
        std::filesystem::remove_all(cfDir, cfEc);

        TaskQueueRunJob rj = TaskQueueRunJobFromJson(
            nlohmann::json{{"id", "s"}, {"state", "closed"}, {"skipped_by", "d"}});
        Check(TaskQueueRunExitCode({rj}) == 0, "dep on: a skipped job does not fail `run`");
        const std::string xml = TaskQueueRunJUnitXml("s", {rj});
        Check(xml.find("<skipped") != std::string::npos && xml.find("<failure") == std::string::npos,
              "dep on: JUnit reports it as skipped");
    }

    std::printf("%s (%d failures)\n", g_failures == 0 ? "ALL PASSED" : "FAILURES", g_failures);
    return g_failures == 0 ? 0 : 1;
}
