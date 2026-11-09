/*
 * TestNotificationScannerCache.cxx
 *
 * Copyright (C) 2026, Charles Chiou
 */

#include <rapidcheck.h>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include <unistd.h>
#include <sqlite3.h>
#include "WebServer.hxx"
#include "MobileGateway.hxx"
#include "StateStore.hxx"
#include "HistoryStore.hxx"
#include <CppUTest/TestHarness.h>
#include <CppUTest/CommandLineTestRunner.h>
#include <CppUTest/MemoryLeakWarningPlugin.h>

namespace fs = std::filesystem;
using namespace aimon;
using json = nlohmann::json;

namespace {

std::string toHexString(const std::string& input) {
    static const char* kHex = "0123456789abcdef";
    std::string out;
    out.reserve(input.size() * 2);
    for (unsigned char c : input) {
        out.push_back(kHex[(c >> 4) & 0x0F]);
        out.push_back(kHex[c & 0x0F]);
    }
    return out;
}

void bumpFileMtime(const fs::path& p, int secondsOffset) {
    std::error_code ec;
    auto nowTp = fs::file_time_type::clock::now() + std::chrono::seconds(secondsOffset);
    fs::last_write_time(p, nowTp, ec);
}

void initSummariesSqliteDb(const fs::path& dbPath) {
    sqlite3* db = nullptr;
    CHECK_EQUAL(SQLITE_OK, sqlite3_open(dbPath.c_str(), &db));
    const char* createSql =
        "CREATE TABLE IF NOT EXISTS conversation_summaries ("
        "conversation_id TEXT PRIMARY KEY, "
        "title TEXT NOT NULL DEFAULT '', "
        "preview TEXT NOT NULL DEFAULT '', "
        "step_count INTEGER NOT NULL DEFAULT 0, "
        "last_modified_time TEXT NOT NULL DEFAULT '2026-11-09 12:00:00', "
        "workspace_uris TEXT NOT NULL DEFAULT '[]', "
        "status TEXT NOT NULL DEFAULT '', "
        "parent_conversation_id TEXT NOT NULL DEFAULT '', "
        "nesting_depth INTEGER NOT NULL DEFAULT 0, "
        "agent_name TEXT NOT NULL DEFAULT ''"
        ");";
    char* errMsg = nullptr;
    int rc = sqlite3_exec(db, createSql, nullptr, nullptr, &errMsg);
    if (errMsg) {
        sqlite3_free(errMsg);
    }
    CHECK_EQUAL(SQLITE_OK, rc);
    sqlite3_close(db);
}

void upsertSummaryRow(const fs::path& dbPath,
                      const std::string& cid,
                      const std::string& title,
                      const std::string& workspaceUri,
                      const std::string& parentCid = "") {
    sqlite3* db = nullptr;
    CHECK_EQUAL(SQLITE_OK, sqlite3_open(dbPath.c_str(), &db));
    std::string sql =
        "INSERT OR REPLACE INTO conversation_summaries "
        "(conversation_id, title, preview, step_count, last_modified_time, workspace_uris, parent_conversation_id, nesting_depth) "
        "VALUES ('" + cid + "', '" + title + "', '" + title + "', 2, '2026-11-09 12:00:00', "
        "'[\"" + workspaceUri + "\"]', '" + parentCid + "', " + (parentCid.empty() ? "0" : "1") + ");";
    char* errMsg = nullptr;
    int rc = sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &errMsg);
    if (errMsg) {
        sqlite3_free(errMsg);
    }
    CHECK_EQUAL(SQLITE_OK, rc);
    sqlite3_close(db);
}

void writeCursorStoreDb(const fs::path& storeDbPath, const std::string& metaJsonStr) {
    fs::create_directories(storeDbPath.parent_path());
    sqlite3* db = nullptr;
    CHECK_EQUAL(SQLITE_OK, sqlite3_open(storeDbPath.c_str(), &db));
    const char* createSql = "CREATE TABLE IF NOT EXISTS meta (key TEXT PRIMARY KEY, value TEXT);";
    char* errMsg = nullptr;
    int rc = sqlite3_exec(db, createSql, nullptr, nullptr, &errMsg);
    if (errMsg) {
        sqlite3_free(errMsg);
    }
    CHECK_EQUAL(SQLITE_OK, rc);

    std::string hexVal = toHexString(metaJsonStr);
    std::string upsertSql =
        "INSERT OR REPLACE INTO meta (key, value) VALUES ('0', '" + hexVal + "');";
    rc = sqlite3_exec(db, upsertSql.c_str(), nullptr, nullptr, &errMsg);
    if (errMsg) {
        sqlite3_free(errMsg);
    }
    CHECK_EQUAL(SQLITE_OK, rc);
    sqlite3_close(db);
}

} // namespace

TEST_GROUP(NotificationScannerCache) {
    std::string _baseDir;
    std::string _cliRoot;
    std::string _cliBrain;
    std::string _ideBrain;
    std::string _claudeProjects;
    std::string _cursorProjects;

    void setup() override {
        static int s_counter = 0;
        ++s_counter;
        _baseDir = "/tmp/aimon_notif_cache_test_" + std::to_string(getpid()) + "_" + std::to_string(s_counter);
        fs::remove_all(_baseDir);

        _cliRoot = _baseDir + "/cli_root";
        _cliBrain = _cliRoot + "/brain";
        _ideBrain = _baseDir + "/ide_root/brain";
        _claudeProjects = _baseDir + "/claude/projects";
        _cursorProjects = _baseDir + "/cursor/projects";

        fs::create_directories(_cliBrain);
        fs::create_directories(_ideBrain);
        fs::create_directories(_claudeProjects);
        fs::create_directories(_cursorProjects);

        setenv("AIMON_CLI_BRAIN_DIR", _cliBrain.c_str(), 1);
        setenv("AIMON_IDE_BRAIN_DIR", _ideBrain.c_str(), 1);
        setenv("AIMON_CLAUDE_PROJECTS_DIR", _claudeProjects.c_str(), 1);
        setenv("AIMON_CURSOR_PROJECTS_DIR", _cursorProjects.c_str(), 1);
    }

    void teardown() override {
        unsetenv("AIMON_CLI_BRAIN_DIR");
        unsetenv("AIMON_IDE_BRAIN_DIR");
        unsetenv("AIMON_CLAUDE_PROJECTS_DIR");
        unsetenv("AIMON_CURSOR_PROJECTS_DIR");
        unsetenv("AIMON_NOTIFICATION_SETTLE_MS");
        std::error_code ec;
        fs::remove_all(_baseDir, ec);
    }
};

TEST(NotificationScannerCache, MetadataAndSummariesCacheHitAndInvalidation) {
    fs::path metaCachePath = fs::path(_cliRoot) / "cache" / "conversation_metadata.json";
    fs::create_directories(metaCachePath.parent_path());
    {
        std::ofstream mf(metaCachePath);
        mf << "{\"conversations\":{\"sub-1\":{\"is_internal\":true}}}\n";
    }
    bumpFileMtime(metaCachePath, 1);

    fs::path summariesDbPath = fs::path(_cliRoot) / "conversation_summaries.db";
    initSummariesSqliteDb(summariesDbPath);
    upsertSummaryRow(summariesDbPath, "conv-main-1", "Main Session", "file:///workspace/aimon");
    bumpFileMtime(summariesDbPath, 1);

    StateStore& stateStore = StateStore::getInstance();
    HistoryStore historyStore;
    WebConfig config;
    config.host = "127.0.0.1";
    config.port = 0;
    config.endpointsEnabled = false;

    MobileGateway gw;
    CHECK_TRUE(gw.init(_baseDir + "/mobile_gw.json"));

    WebServer server(stateStore, historyStore, config);
    server.setMobileGateway(&gw);
    server.resetNotificationScannerCounters();

    // Initial seed parses metadata JSON once and queries conversation_summaries.db once
    server.scanTranscriptsForNotifications(true);
    LONGS_EQUAL(1, server.metadataParseCount());
    LONGS_EQUAL(1, server.summariesDbQueryCount());

    // 5 subsequent ticks with unchanged files must hit cache (0 additional parses/queries)
    for (int i = 0; i < 5; ++i) {
        server.scanTranscriptsForNotifications(false);
        LONGS_EQUAL(1, server.metadataParseCount());
        LONGS_EQUAL(1, server.summariesDbQueryCount());
    }

    // Mutate conversation_metadata.json -> metadataParseCount increments immediately
    {
        std::ofstream mf(metaCachePath, std::ios::trunc);
        mf << "{\"conversations\":{\"sub-1\":{\"is_internal\":true},\"sub-2\":{\"parent_conversation_id\":\"conv-main-1\"}}}\n";
    }
    bumpFileMtime(metaCachePath, 5);

    server.scanTranscriptsForNotifications(false);
    LONGS_EQUAL(2, server.metadataParseCount());
    LONGS_EQUAL(1, server.summariesDbQueryCount());

    // Mutate conversation_summaries.db -> summariesDbQueryCount increments immediately
    upsertSummaryRow(summariesDbPath, "conv-main-2", "Second Session", "file:///workspace/netmon");
    bumpFileMtime(summariesDbPath, 5);

    server.scanTranscriptsForNotifications(false);
    LONGS_EQUAL(2, server.metadataParseCount());
    LONGS_EQUAL(2, server.summariesDbQueryCount());

    // Mutate companion -wal file -> summariesDbQueryCount invalidates and increments immediately
    fs::path walPath = fs::path(summariesDbPath.string() + "-wal");
    {
        std::ofstream wf(walPath, std::ios::binary | std::ios::trunc);
        wf << "wal-frame-mutation-bytes";
    }
    bumpFileMtime(walPath, 10);

    server.scanTranscriptsForNotifications(false);
    LONGS_EQUAL(2, server.metadataParseCount());
    LONGS_EQUAL(3, server.summariesDbQueryCount());

    // Subsequent tick without -wal change hits cache
    server.scanTranscriptsForNotifications(false);
    LONGS_EQUAL(2, server.metadataParseCount());
    LONGS_EQUAL(3, server.summariesDbQueryCount());
}

TEST(NotificationScannerCache, CursorStoreDbCacheHitAndInvalidation) {
    std::string cid = "cursor-conv-cache-1";
    fs::path storeDbPath = fs::path(_cursorProjects).parent_path() / "chats" / "user1" / cid / "store.db";
    writeCursorStoreDb(storeDbPath, "{\"agentId\":\"cursor-conv-cache-1\",\"name\":\"Main Cursor Chat\"}");
    bumpFileMtime(storeDbPath, 1);

    fs::path transcriptPath = fs::path(_cursorProjects) / "proj" / "agent-transcripts" / cid / (cid + ".jsonl");
    fs::create_directories(transcriptPath.parent_path());
    {
        std::ofstream tf(transcriptPath);
        tf << "{\"role\":\"user\",\"message\":{\"content\":[{\"type\":\"text\",\"text\":\"<user_query>\\nCheck Cursor cache\\n</user_query>\"}]}}\n";
        tf << "{\"role\":\"assistant\",\"message\":{\"content\":[{\"type\":\"text\",\"text\":\"Cursor cache verified.\"}]}}\n";
    }
    bumpFileMtime(transcriptPath, 1);

    StateStore& stateStore = StateStore::getInstance();
    HistoryStore historyStore;
    WebConfig config;
    config.host = "127.0.0.1";
    config.port = 0;
    config.endpointsEnabled = false;

    MobileGateway gw;
    CHECK_TRUE(gw.init(_baseDir + "/mobile_gw_cursor.json"));

    WebServer server(stateStore, historyStore, config);
    server.setMobileGateway(&gw);
    server.resetNotificationScannerCounters();

    // First scan opens store.db once
    server.scanTranscriptsForNotifications(true);
    LONGS_EQUAL(1, server.cursorStoreDbOpenCount());

    // 5 subsequent scans when store.db is unchanged must not re-open store.db
    for (int i = 0; i < 5; ++i) {
        server.scanTranscriptsForNotifications(false);
        LONGS_EQUAL(1, server.cursorStoreDbOpenCount());
    }

    // Update store.db -> cursorStoreDbOpenCount increments by 1 on next scan
    writeCursorStoreDb(
        storeDbPath,
        "{\"agentId\":\"cursor-conv-cache-1\",\"parentAgentId\":\"parent-root-id\",\"subagentInfo\":{\"type\":\"task\"}}");
    bumpFileMtime(storeDbPath, 10);

    server.scanTranscriptsForNotifications(false);
    LONGS_EQUAL(2, server.cursorStoreDbOpenCount());

    // Subsequent scan with unchanged store.db stays at 2
    server.scanTranscriptsForNotifications(false);
    LONGS_EQUAL(2, server.cursorStoreDbOpenCount());
}

TEST(NotificationScannerCache, SettleWindowZeroTranscriptRead) {
    setenv("AIMON_NOTIFICATION_SETTLE_MS", "1200", 1);

    std::string cid = "agy-settle-zero-io";
    fs::path convDir = fs::path(_cliBrain) / cid;
    fs::path logDir = convDir / ".system_generated" / "logs";
    fs::create_directories(logDir);

    {
        std::ofstream taskFile(convDir / "task.md");
        taskFile << "# Settle Window Zero I/O Task\n";
    }

    fs::path transcriptPath = logDir / "transcript.jsonl";
    {
        std::ofstream tf(transcriptPath);
        tf << "{\"step_index\":0,\"type\":\"USER_INPUT\",\"status\":\"DONE\","
           << "\"content\":\"Command Working Directory: /workspace/aimon\\n<USER_REQUEST>\\nVerify settle window fast path\\n</USER_REQUEST>\"}\n";
    }
    bumpFileMtime(transcriptPath, 1);

    StateStore& stateStore = StateStore::getInstance();
    HistoryStore historyStore;
    WebConfig config;
    config.host = "127.0.0.1";
    config.port = 0;
    config.endpointsEnabled = false;

    MobileGateway gw;
    CHECK_TRUE(gw.init(_baseDir + "/mobile_gw_settle.json"));
    gw.clearAgentEvents();

    WebServer server(stateStore, historyStore, config);
    server.setMobileGateway(&gw);
    server.resetNotificationScannerCounters();

    // 1. Seed scanner: 1 full read, 0 tail reads
    server.scanTranscriptsForNotifications(true);
    LONGS_EQUAL(1, server.transcriptFullReadCount());
    LONGS_EQUAL(0, server.transcriptTailReadCount());
    CHECK_TRUE(gw.getRecentAgentEventsSince(0).empty());

    // 2. Append terminal PLANNER_RESPONSE step (status: DONE)
    {
        std::ofstream tf(transcriptPath, std::ios::app);
        tf << "{\"step_index\":1,\"type\":\"PLANNER_RESPONSE\",\"status\":\"DONE\","
           << "\"content\":\"Settle window fast path is active and verified.\",\"tool_calls\":[]}\n";
    }
    bumpFileMtime(transcriptPath, 3);

    // 3. First non-seed scan stages pendingStepIndex via incremental tail read
    server.scanTranscriptsForNotifications(false);
    LONGS_EQUAL(1, server.transcriptFullReadCount());
    LONGS_EQUAL(1, server.transcriptTailReadCount());
    CHECK_TRUE(gw.getRecentAgentEventsSince(0).empty());

    // 4. Call scanTranscriptsForNotifications(false) 3 times during the 1200 ms settle window
    for (int i = 0; i < 3; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        server.scanTranscriptsForNotifications(false);
        LONGS_EQUAL(1, server.transcriptFullReadCount());
        LONGS_EQUAL(1, server.transcriptTailReadCount());
        CHECK_TRUE(gw.getRecentAgentEventsSince(0).empty());
    }

    // 5. Sleep past the 1200 ms settle window and scan once more
    std::this_thread::sleep_for(std::chrono::milliseconds(1250));
    server.scanTranscriptsForNotifications(false);

    // Zero additional full or tail transcript reads occurred on the emission tick
    LONGS_EQUAL(1, server.transcriptFullReadCount());
    LONGS_EQUAL(1, server.transcriptTailReadCount());

    auto events = gw.getRecentAgentEventsSince(0);
    LONGS_EQUAL(1, static_cast<long>(events.size()));
    STRCMP_EQUAL("prompt_answered", events[0].event.c_str());
    STRCMP_EQUAL(cid.c_str(), events[0].conversationId.c_str());
    STRCMP_EQUAL("cli", events[0].source.c_str());
    STRCMP_EQUAL("Settle Window Zero I/O Task", events[0].title.c_str());
    STRCMP_EQUAL("/workspace/aimon", events[0].workspace.c_str());
    STRCMP_EQUAL("Settle window fast path is active and verified.", events[0].snippet.c_str());
    LONGS_EQUAL(1, events[0].stepIndex);
}

TEST(NotificationScannerCache, IncrementalTailParseParityProperty) {
    setenv("AIMON_NOTIFICATION_SETTLE_MS", "0", 1);
    setenv("RC_PARAMS", "max_success=100", 0);

    int iterCounter = 0;
    bool propOk = rc::check(
        "incremental byte-offset JSONL tail parser matches fresh full-file scanner across multi-step appends, partial writes, and truncations",
        [&]() {
            ++iterCounter;
            const auto opKinds = *rc::gen::container<std::vector<int>>(
                *rc::gen::inRange<size_t>(3, 10),
                rc::gen::inRange(0, 6));
            const auto tagToken = *rc::gen::nonEmpty(rc::gen::container<std::string>(
                rc::gen::elementOf(std::string("abcdefghijklmnopqrstuvwxyz0123456789"))));

            std::string iterDir = _baseDir + "/rc_" + std::to_string(iterCounter);
            std::string incCliBrain = iterDir + "/inc_cli/brain";
            std::string freshCliBrain = iterDir + "/fresh_cli/brain";
            std::string emptyIdeBrain = iterDir + "/empty_ide/brain";
            fs::create_directories(incCliBrain);
            fs::create_directories(freshCliBrain);
            fs::create_directories(emptyIdeBrain);

            std::string cid = "rc-conv-1";
            fs::path incTransPath = fs::path(incCliBrain) / cid / ".system_generated" / "logs" / "transcript.jsonl";
            fs::path freshTransPath = fs::path(freshCliBrain) / cid / ".system_generated" / "logs" / "transcript.jsonl";
            fs::create_directories(incTransPath.parent_path());
            fs::create_directories(freshTransPath.parent_path());

            std::string step0Line =
                "{\"step_index\":0,\"type\":\"USER_INPUT\",\"status\":\"DONE\","
                "\"content\":\"Command Working Directory: /workspace/" + tagToken +
                "\\n<USER_REQUEST>\\nPrompt " + tagToken + "\\n</USER_REQUEST>\"}\n";

            {
                std::ofstream f1(incTransPath, std::ios::binary | std::ios::trunc);
                f1 << step0Line;
                std::ofstream f2(freshTransPath, std::ios::binary | std::ios::trunc);
                f2 << step0Line;
            }
            int mtimeTickSec = 1;
            bumpFileMtime(incTransPath, mtimeTickSec);
            bumpFileMtime(freshTransPath, mtimeTickSec);

            StateStore& stateStore = StateStore::getInstance();
            HistoryStore historyStore;
            WebConfig config;
            config.host = "127.0.0.1";
            config.port = 0;
            config.endpointsEnabled = false;

            MobileGateway gwInc;
            RC_ASSERT(gwInc.init(iterDir + "/gw_inc.json"));
            WebServer serverInc(stateStore, historyStore, config);
            serverInc.setMobileGateway(&gwInc);

            setenv("AIMON_IDE_BRAIN_DIR", emptyIdeBrain.c_str(), 1);
            setenv("AIMON_CLI_BRAIN_DIR", incCliBrain.c_str(), 1);
            serverInc.scanTranscriptsForNotifications(true);

            std::string currentContent = step0Line;
            int nextStepIdx = 1;

            for (size_t i = 0; i < opKinds.size(); ++i) {
                int kind = opKinds[i];
                std::string prevContent = currentContent;

                if (kind == 5 && nextStepIdx > 2) {
                    // Truncate / rewrite transcript back to step 0 and append a fresh step 1
                    currentContent = step0Line;
                    nextStepIdx = 1;
                    {
                        std::ofstream fInc(incTransPath, std::ios::binary | std::ios::trunc);
                        fInc << currentContent;
                    }
                    ++mtimeTickSec;
                    bumpFileMtime(incTransPath, mtimeTickSec);
                    setenv("AIMON_CLI_BRAIN_DIR", incCliBrain.c_str(), 1);
                    serverInc.scanTranscriptsForNotifications(false);
                    prevContent = currentContent;
                }

                json stepObj;
                stepObj["step_index"] = nextStepIdx;
                stepObj["status"] = "DONE";
                if (kind == 0) {
                    stepObj["type"] = "USER_INPUT";
                    stepObj["content"] = "<USER_REQUEST>\nFollowup " + std::to_string(nextStepIdx) + "\n</USER_REQUEST>";
                } else if (kind == 1 || kind == 5) {
                    stepObj["type"] = "PLANNER_RESPONSE";
                    stepObj["content"] = "Completed answer at step " + std::to_string(nextStepIdx) + " (" + tagToken + ")";
                    stepObj["tool_calls"] = json::array();
                } else if (kind == 2) {
                    stepObj["type"] = "PLANNER_RESPONSE";
                    stepObj["content"] = "";
                    stepObj["tool_calls"] = json::array({
                        {
                            {"name", "ask_question"},
                            {"args", {
                                {"questions", json::array({
                                    {{"question", "Question at step " + std::to_string(nextStepIdx) + "?"}}
                                })}
                            }}
                        }
                    });
                } else if (kind == 3) {
                    stepObj["type"] = "PLANNER_RESPONSE";
                    stepObj["content"] = "Running build command";
                    stepObj["tool_calls"] = json::array({
                        {
                            {"name", "run_command"},
                            {"args", {{"CommandLine", "make test"}}}
                        }
                    });
                } else {
                    stepObj["type"] = "GENERIC";
                    stepObj["content"] = (nextStepIdx % 2 == 0)
                        ? "Tool is running as a background task with task id: bg-99"
                        : "Normal tool output";
                }

                std::string newLine = stepObj.dump() + "\n";
                ++nextStepIdx;

                // On odd steps, test partial line write followed by completion
                if (i % 2 == 1 && newLine.size() > 10) {
                    size_t splitPos = newLine.size() / 2;
                    std::string half1 = newLine.substr(0, splitPos);
                    {
                        std::ofstream fInc(incTransPath, std::ios::binary | std::ios::trunc);
                        fInc << currentContent << half1;
                    }
                    ++mtimeTickSec;
                    bumpFileMtime(incTransPath, mtimeTickSec);
                    gwInc.clearAgentEvents();
                    setenv("AIMON_CLI_BRAIN_DIR", incCliBrain.c_str(), 1);
                    serverInc.scanTranscriptsForNotifications(false);
                    // Partial unclosed JSON line at EOF must not emit premature notifications
                    RC_ASSERT(gwInc.getRecentAgentEventsSince(0).empty());
                }

                currentContent += newLine;
                {
                    std::ofstream fInc(incTransPath, std::ios::binary | std::ios::trunc);
                    fInc << currentContent;
                }
                ++mtimeTickSec;
                bumpFileMtime(incTransPath, mtimeTickSec);
                gwInc.clearAgentEvents();
                setenv("AIMON_CLI_BRAIN_DIR", incCliBrain.c_str(), 1);
                serverInc.scanTranscriptsForNotifications(false);
                auto incEvents = gwInc.getRecentAgentEventsSince(0);

                // Run fresh reference scanner from byte 0 seeded at prevContent, then scanning currentContent
                MobileGateway gwFresh;
                RC_ASSERT(gwFresh.init(iterDir + "/gw_fresh_" + std::to_string(i) + ".json"));
                WebServer serverFresh(stateStore, historyStore, config);
                serverFresh.setMobileGateway(&gwFresh);

                {
                    std::ofstream fFresh(freshTransPath, std::ios::binary | std::ios::trunc);
                    fFresh << prevContent;
                }
                ++mtimeTickSec;
                bumpFileMtime(freshTransPath, mtimeTickSec);
                setenv("AIMON_CLI_BRAIN_DIR", freshCliBrain.c_str(), 1);
                serverFresh.scanTranscriptsForNotifications(true);

                {
                    std::ofstream fFresh(freshTransPath, std::ios::binary | std::ios::trunc);
                    fFresh << currentContent;
                }
                ++mtimeTickSec;
                bumpFileMtime(freshTransPath, mtimeTickSec);
                gwFresh.clearAgentEvents();
                serverFresh.scanTranscriptsForNotifications(false);
                auto freshEvents = gwFresh.getRecentAgentEventsSince(0);

                RC_ASSERT(incEvents.size() == freshEvents.size());
                for (size_t eIdx = 0; eIdx < incEvents.size(); ++eIdx) {
                    RC_ASSERT(incEvents[eIdx].event == freshEvents[eIdx].event);
                    RC_ASSERT(incEvents[eIdx].conversationId == freshEvents[eIdx].conversationId);
                    RC_ASSERT(incEvents[eIdx].title == freshEvents[eIdx].title);
                    RC_ASSERT(incEvents[eIdx].workspace == freshEvents[eIdx].workspace);
                    RC_ASSERT(incEvents[eIdx].snippet == freshEvents[eIdx].snippet);
                    RC_ASSERT(incEvents[eIdx].stepIndex == freshEvents[eIdx].stepIndex);
                }
            }

            std::error_code rmEc;
            fs::remove_all(iterDir, rmEc);
        });

    CHECK_TRUE(propOk);
}

int main(int argc, char** argv) {
    MemoryLeakWarningPlugin::turnOffNewDeleteOverloads();
    return CommandLineTestRunner::RunAllTests(argc, argv);
}

/*
 * Local variables:
 * mode: C++
 * c-file-style: "BSD"
 * c-basic-offset: 4
 * tab-width: 4
 * indent-tabs-mode: nil
 * End:
 */
