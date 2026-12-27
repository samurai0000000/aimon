/*
 * WebServer.hxx
 *
 * Copyright (C) 2026, Charles Chiou
 */

#ifndef AIMON_WEB_SERVER_HXX
#define AIMON_WEB_SERVER_HXX

#include <string>
#include <memory>
#include <thread>
#include <functional>
#include <map>
#include <set>
#include <vector>
#include <queue>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include "StateStore.hxx"
#include "HistoryStore.hxx"
#include "ConfigManager.hxx"

namespace httplib {
class Server;
class Request;
class Response;
}

namespace aimon {

class McpServer;
class TcpGateway;
class InsightEngine;
class MobileGateway;
class EdaBridge;

struct SseSession {
    std::string id;
    std::string profile;
    bool isStreamableHttp = false;
    std::string clientName;
    std::string clientVersion;
    std::chrono::steady_clock::time_point createdAt{std::chrono::steady_clock::now()};
    std::chrono::steady_clock::time_point lastActive{std::chrono::steady_clock::now()};
    std::queue<std::string> messageQueue;
    std::mutex mutex;
    std::condition_variable cv;
    std::atomic<bool> closed{false};
    std::atomic<int> activeStreams{0};

    void touch() {
        lastActive = std::chrono::steady_clock::now();
    }
};

class WebServer {
public:
    using RefreshCallback = std::function<void()>;
    static constexpr size_t MAX_MCP_SESSIONS = 256;

    WebServer(StateStore& stateStore, HistoryStore& historyStore,
              const WebConfig& config, RefreshCallback onRefresh = nullptr,
              McpServer* mcpServer = nullptr,
              TcpGateway* tcpGateway = nullptr);
    ~WebServer();

    bool start(bool async = false);
    void stop();
    void broadcastSseNotification(const std::string& jsonRpcNotification);
    void scanTranscriptsForNotifications(bool seedOnly = false);

    std::shared_ptr<SseSession> createMcpSession(const std::string& profile,
                                                 bool isStreamableHttp,
                                                 const std::string& remoteIp = "127.0.0.1");
    bool terminateMcpSession(const std::string& sessionId);
    size_t reapIdleMcpSessions(std::chrono::seconds maxIdle = std::chrono::seconds(900));
    size_t getActiveMcpSessionCount() const;

    void setInsightEngine(InsightEngine* engine) {
        _insightEngine = engine;
    }

    void setMobileGateway(MobileGateway* gateway) {
        _mobileGateway = gateway;
    }

    void setEdaBridge(EdaBridge* edaBridge) {
        _edaBridge = edaBridge;
    }

    void setAntigravityRecoveryCallback(RefreshCallback onRecover) {
        _onRecoverAntigravity = std::move(onRecover);
    }

    void setConfigManager(ConfigManager* configManager) {
        _configManager = configManager;
        if (_configManager) {
            std::lock_guard<std::mutex> lock(_gatewayConfigMutex);
            _runtimeGatewayConfig = _configManager->getConfigSnapshot().gateway;
        }
    }

    void setGatewayConfig(const GatewayConfig& cfg) {
        std::lock_guard<std::mutex> lock(_gatewayConfigMutex);
        _runtimeGatewayConfig = cfg;
        _hasExplicitGatewayConfig = true;
    }

    GatewayConfig getGatewayConfig() const {
        std::lock_guard<std::mutex> lock(_gatewayConfigMutex);
        if (_hasExplicitGatewayConfig) {
            return _runtimeGatewayConfig;
        }
        if (_configManager) {
            return _configManager->getConfigSnapshot().gateway;
        }
        return _runtimeGatewayConfig;
    }

    int getPort() const {
        return _config.port;
    }

    struct FileStamp {
        int64_t mtimeTicks = -1;
        uintmax_t fileSize = 0;
        bool exists = false;

        bool operator==(const FileStamp& other) const {
            return exists == other.exists &&
                   mtimeTicks == other.mtimeTicks &&
                   fileSize == other.fileSize;
        }

        bool operator!=(const FileStamp& other) const {
            return !(*this == other);
        }
    };

    struct SqliteFileStamp {
        FileStamp db;
        FileStamp wal;
        FileStamp shm;

        bool operator==(const SqliteFileStamp& other) const {
            return db == other.db && wal == other.wal && shm == other.shm;
        }

        bool operator!=(const SqliteFileStamp& other) const {
            return !(*this == other);
        }
    };

    struct DbConvSummary {
        std::string id;
        std::string title;
        std::string preview;
        int stepCount = 0;
        uint64_t lastModifiedSec = 0;
        std::string workspacePath;
        std::string workspaceShort;
        std::string status;
        std::string parentConversationId;
        int nestingDepth = 0;
        std::string agentName;
    };

    uint64_t metadataParseCount() const {
        return _metadataParseCount.load(std::memory_order_relaxed);
    }

    uint64_t summariesDbQueryCount() const {
        return _summariesDbQueryCount.load(std::memory_order_relaxed);
    }

    uint64_t cursorStoreDbOpenCount() const {
        return _cursorStoreDbOpenCount.load(std::memory_order_relaxed);
    }

    uint64_t transcriptFullReadCount() const {
        return _transcriptFullReadCount.load(std::memory_order_relaxed);
    }

    uint64_t transcriptTailReadCount() const {
        return _transcriptTailReadCount.load(std::memory_order_relaxed);
    }

    void resetNotificationScannerCounters() {
        _metadataParseCount.store(0, std::memory_order_relaxed);
        _summariesDbQueryCount.store(0, std::memory_order_relaxed);
        _cursorStoreDbOpenCount.store(0, std::memory_order_relaxed);
        _transcriptFullReadCount.store(0, std::memory_order_relaxed);
        _transcriptTailReadCount.store(0, std::memory_order_relaxed);
    }

private:
    void setupRoutes();

    void loadCachedAntigravityMetadata(
        const std::filesystem::path& metaCachePath,
        std::set<std::string>& subagentIds);
    void loadCachedConversationSummaries(
        const std::filesystem::path& summariesDbPath,
        std::map<std::string, std::string>& summariesMap,
        std::set<std::string>& subagentIds,
        std::map<std::string, std::vector<std::string>>* dbWorkspacesByConvId = nullptr);
    void loadCachedConversationSummaries(
        const std::filesystem::path& summariesDbPath,
        std::map<std::string, DbConvSummary>& summariesMap,
        std::set<std::string>& subagentIds);

    std::string createUiSession();
    bool isValidUiSession(const httplib::Request& req) const;
    bool isValidMobileToken(const httplib::Request& req) const;
    bool isValidMobileOrUiRequest(const httplib::Request& req) const;
    static std::string extractMobileToken(const httplib::Request& req);
    static bool isLoopbackRequest(const httplib::Request& req);
    static std::string getMcpHintForPath(const std::string& path, const std::string& body);

    StateStore& _stateStore;
    HistoryStore& _historyStore;
    WebConfig _config;
    RefreshCallback _onRefresh;
    RefreshCallback _onRecoverAntigravity;
    McpServer* _mcpServer = nullptr;
    TcpGateway* _tcpGateway = nullptr;
    InsightEngine* _insightEngine = nullptr;
    MobileGateway* _mobileGateway = nullptr;
    EdaBridge* _edaBridge = nullptr;
    ConfigManager* _configManager = nullptr;
    mutable std::mutex _gatewayConfigMutex;
    GatewayConfig _runtimeGatewayConfig;
    bool _hasExplicitGatewayConfig = false;

    bool _endpointsEnabled = false;
    mutable std::mutex _sessionMutex;
    std::map<std::string, time_t> _uiSessions;

    std::map<std::string, std::shared_ptr<SseSession>> _sseSessions;
    mutable std::mutex _sessionsMutex;

    struct AntigravityMetadataCache {
        std::string path;
        FileStamp stamp;
        std::set<std::string> subagentIds;
    };

    struct ConversationSummariesDbCache {
        std::string path;
        SqliteFileStamp stamp;
        std::map<std::string, std::string> summariesMap;
        std::map<std::string, DbConvSummary> fullSummariesMap;
        std::set<std::string> subagentIds;
        std::map<std::string, std::vector<std::string>> workspacesByConvId;
    };

    mutable std::mutex _metadataCacheMutex;
    AntigravityMetadataCache _antigravityMetadataCache;
    std::map<std::string, AntigravityMetadataCache> _antigravityMetadataCacheByPath;
    ConversationSummariesDbCache _summariesDbCache;
    std::map<std::string, ConversationSummariesDbCache> _summariesDbCacheByPath;

    std::atomic<uint64_t> _metadataParseCount{0};
    std::atomic<uint64_t> _summariesDbQueryCount{0};
    std::atomic<uint64_t> _cursorStoreDbOpenCount{0};
    std::atomic<uint64_t> _transcriptFullReadCount{0};
    std::atomic<uint64_t> _transcriptTailReadCount{0};

    struct WatchedTranscriptState {
        bool seeded = false;
        bool isSubagent = false;
        bool subagentChecked = false;
        bool isCachedSubagent = false;
        int64_t lastMtimeTicks = 0;
        uintmax_t lastFileSize = 0;
        uintmax_t parsedOffset = 0;
        int maxStepIdx = -1;
        bool seenFirstValidStep = false;
        bool seenUserInput = false;
        std::string firstUserPrompt;
        std::string prevGenericContent;
        std::string cachedLastStepJson;
        std::string cachedTitle;
        std::string cachedWorkspace;
        int lastNotifiedStepIndex = -1;
        std::string lastNotifiedEvent;
        int pendingStepIndex = -1;
        std::string pendingEvent;
        std::string pendingSnippet;
        std::chrono::steady_clock::time_point pendingSince{};
        int64_t pendingSinceMs = 0;
        std::string lastTurnCheckDigest;
        int64_t lastTurnCheckMs = 0;
        bool lastTurnCheckComplete = true;
    };
    std::mutex _watchedTranscriptsMutex;
    std::map<std::string, WatchedTranscriptState> _watchedTranscripts;
    std::unique_ptr<std::thread> _notificationThread;
    std::mutex _notificationStopMutex;
    std::condition_variable _notificationStopCv;

    std::unique_ptr<httplib::Server> _server;
    std::unique_ptr<std::thread> _thread;
    bool _running = false;
};

} // namespace aimon

#endif // AIMON_WEB_SERVER_HXX

/*
 * Local variables:
 * mode: C++
 * c-file-style: "BSD"
 * c-basic-offset: 4
 * tab-width: 4
 * indent-tabs-mode: nil
 * End:
 */
