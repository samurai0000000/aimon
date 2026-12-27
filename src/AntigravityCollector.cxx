/*
 * AntigravityCollector.cxx
 *
 * Copyright (C) 2026, Charles Chiou
 */

#include "AntigravityCollector.hxx"
#include <iostream>
#include <fstream>
#include <sstream>
#include <filesystem>
#include <iomanip>
#include <ctime>
#include <cstring>
#include <algorithm>
#include <functional>
#include <set>
#include <thread>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <sqlite3.h>
#ifndef CPPHTTPLIB_OPENSSL_SUPPORT
#define CPPHTTPLIB_OPENSSL_SUPPORT
#endif
#include <httplib.h>
#include <nlohmann/json.hpp>
#include "AgentTelemetryDb.hxx"

namespace fs = std::filesystem;

namespace aimon {

AntigravityCollector::AntigravityCollector(const AntigravityConfig& config)
    : _config(config),
      _cachedPort(config.port),
      _cachedCsrf(config.csrfToken) {
}

static std::chrono::system_clock::time_point parseIsoTimestamp(const std::string& isoStr) {
    std::tm tm = {};
    std::istringstream ss(isoStr);
    ss >> std::get_time(&tm, "%Y-%m-%dT%H:%M:%SZ");
    if (ss.fail()) {
        std::tm tm2 = {};
        std::istringstream ss2(isoStr);
        ss2 >> std::get_time(&tm2, "%Y-%m-%d %H:%M:%S");
        if (!ss2.fail()) {
            return std::chrono::system_clock::from_time_t(timegm(&tm2));
        }
        return std::chrono::system_clock::now();
    }
    return std::chrono::system_clock::from_time_t(timegm(&tm));
}

static bool postLsJson(int port, const std::string& csrfToken, const std::string& path,
                       std::string& outBody, int& outStatus) {
    outStatus = 0;
    if (port <= 0 || port > 65535) {
        return false;
    }
    httplib::Headers headers = {
        {"Content-Type", "application/json"},
        {"x-codeium-csrf-token", csrfToken}
    };
    try {
        httplib::Client httpCli("127.0.0.1", port);
        httpCli.set_connection_timeout(1, 0);
        httpCli.set_read_timeout(3, 0);
        auto res = httpCli.Post(path.c_str(), headers, "{}", "application/json");
        if (res && res->status == 200) {
            outStatus = res->status;
            outBody = res->body;
            return true;
        }
        if (res) {
            outStatus = res->status;
        }
    } catch (...) {}

    try {
        httplib::SSLClient sslCli("127.0.0.1", port);
        sslCli.enable_server_certificate_verification(false);
        sslCli.set_connection_timeout(1, 0);
        sslCli.set_read_timeout(3, 0);
        auto res = sslCli.Post(path.c_str(), headers, "{}", "application/json");
        if (res && res->status == 200) {
            outStatus = res->status;
            outBody = res->body;
            return true;
        }
        if (res) {
            outStatus = res->status;
        }
    } catch (...) {}

    return false;
}

bool AntigravityCollector::probePort(int port, const std::string& csrfToken) {
    std::string body;
    int status = 0;
    if (postLsJson(port, csrfToken,
                   "/exa.language_server_pb.LanguageServerService/GetUserStatus",
                   body, status)) {
        nlohmann::json j = nlohmann::json::parse(body, nullptr, false);
        if (!j.is_discarded() && j.contains("userStatus")) {
            return true;
        }
    }
    return false;
}

std::vector<int> AntigravityCollector::findCandidateListeningPorts(pid_t pid) {
    std::vector<int> candidatePorts;
    std::set<std::string> socketInodes;

    std::string fdDir = "/proc/" + std::to_string(pid) + "/fd";
    if (!fs::exists(fdDir)) {
        return candidatePorts;
    }

    try {
        for (const auto& entry : fs::directory_iterator(fdDir)) {
            try {
                if (fs::is_symlink(entry.path())) {
                    std::string target = fs::read_symlink(entry.path()).string();
                    if (target.rfind("socket:[", 0) == 0) {
                        std::string inodeStr = target.substr(8, target.length() - 9);
                        socketInodes.insert(inodeStr);
                    }
                }
            } catch (...) {
            }
        }
    } catch (...) {
        return candidatePorts;
    }

    if (socketInodes.empty()) {
        return candidatePorts;
    }

    auto parseProcNet = [&](const std::string& path) {
        std::ifstream file(path);
        if (!file.is_open()) return;

        std::string line;
        // Skip header
        std::getline(file, line);

        while (std::getline(file, line)) {
            std::istringstream ss(line);
            std::string sl, localAddr, remAddr, state, txRx, trTm, retrnsmt, uid, timeout, inode;
            if (ss >> sl >> localAddr >> remAddr >> state >> txRx >> trTm >> retrnsmt >> uid >> timeout >> inode) {
                if (state == "0A" && socketInodes.find(inode) != socketInodes.end()) {
                    auto colonPos = localAddr.find(':');
                    if (colonPos != std::string::npos) {
                        std::string portHex = localAddr.substr(colonPos + 1);
                        int port = std::stoi(portHex, nullptr, 16);
                        if (port > 0) {
                            candidatePorts.push_back(port);
                        }
                    }
                }
            }
        }
    };

    parseProcNet("/proc/net/tcp");
    parseProcNet("/proc/net/tcp6");

    return candidatePorts;
}

static std::set<int> scanAllListeningTcpPorts() {
    std::set<int> ports;
    auto parseFile = [&](const std::string& path) {
        std::ifstream file(path);
        if (!file.is_open()) {
            return;
        }
        std::string line;
        std::getline(file, line);
        while (std::getline(file, line)) {
            std::istringstream ss(line);
            std::string sl, localAddr, remAddr, state;
            if (ss >> sl >> localAddr >> remAddr >> state) {
                if (state == "0A") {
                    auto colonPos = localAddr.rfind(':');
                    if (colonPos != std::string::npos) {
                        try {
                            int p = std::stoi(localAddr.substr(colonPos + 1), nullptr, 16);
                            if (p > 0 && p <= 65535) {
                                ports.insert(p);
                            }
                        } catch (...) {
                        }
                    }
                }
            }
        }
    };
    parseFile("/proc/net/tcp");
    parseFile("/proc/net/tcp6");
    return ports;
}

static fs::path resolveAgyEndpointsPath() {
    const char* envEp = std::getenv("AIMON_AGY_ENDPOINTS_FILE");
    if (envEp && *envEp) {
        return fs::path(envEp);
    }
    const char* homeDir = std::getenv("HOME");
    if (homeDir && *homeDir) {
        return fs::path(homeDir) / ".cursor" / "hooks" / "state" / "agy_ls_endpoints.json";
    }
    return {};
}

bool AntigravityCollector::hasCandidateProcess() const {
    if (_config.port > 0 && !_config.csrfToken.empty()) {
        return true;
    }
    const char* envEp = std::getenv("AIMON_AGY_ENDPOINTS_FILE");
    if (envEp && *envEp) {
        std::error_code ec;
        if (fs::exists(envEp, ec)) {
            return true;
        }
    }
    std::error_code ec;
    if (!fs::exists("/proc", ec)) {
        return false;
    }
    const pid_t selfPid = ::getpid();
    for (const auto& entry : fs::directory_iterator("/proc", ec)) {
        if (ec || !entry.is_directory()) continue;
        std::string dirName = entry.path().filename().string();
        if (dirName.empty() || !std::all_of(dirName.begin(), dirName.end(), ::isdigit)) {
            continue;
        }
        pid_t pid = 0;
        try {
            pid = std::stoi(dirName);
        } catch (...) {
            continue;
        }
        if (pid <= 0 || pid == selfPid) {
            continue;
        }
        std::ifstream commFile(entry.path() / "comm");
        if (!commFile.is_open()) {
            continue;
        }
        std::string comm;
        std::getline(commFile, comm);
        while (!comm.empty() && (comm.back() == '\n' || comm.back() == '\r')) {
            comm.pop_back();
        }
        if (comm == "agy" || comm.rfind("language_server", 0) == 0) {
            return true;
        }
    }
    return false;
}

bool AntigravityCollector::triggerSidecarRegistration() {
    auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    if (_lastSidecarTouchMs > 0 && (nowMs - _lastSidecarTouchMs) < 2500) {
        return false;
    }

    fs::path sidecarPath;
    const char* envSidecar = std::getenv("AIMON_SIDECAR_PATH");
    if (envSidecar && *envSidecar) {
        sidecarPath = fs::path(envSidecar);
    } else {
        const char* envEp = std::getenv("AIMON_AGY_ENDPOINTS_FILE");
        if (envEp && *envEp) {
            return false;
        }
        const char* homeDir = std::getenv("HOME");
        if (!homeDir || !*homeDir) {
            return false;
        }
        sidecarPath = fs::path(homeDir) / ".gemini" / "config" / "sidecars" /
                      "aimon-ls-registrar" / "sidecar.json";
    }

    std::error_code ec;
    if (!fs::exists(sidecarPath, ec)) {
        return false;
    }
    _lastSidecarTouchMs = nowMs;
    return (::utimensat(AT_FDCWD, sidecarPath.c_str(), nullptr, 0) == 0);
}

bool AntigravityCollector::discoverProcess(int& outPort, std::string& outCsrf) {
    if (!_config.csrfToken.empty() && _config.port > 0) {
        if (probePort(_config.port, _config.csrfToken)) {
            _cachedPort = _config.port;
            _cachedCsrf = _config.csrfToken;
            outPort = _cachedPort;
            outCsrf = _cachedCsrf;
            return true;
        }
    }

    std::set<int> listeningPorts = scanAllListeningTcpPorts();

    // Fast path: reuse last verified port + CSRF token if still listening and responsive
    if (_cachedPort > 0 && !_cachedCsrf.empty()) {
        if (listeningPorts.empty() || listeningPorts.count(_cachedPort) > 0) {
            if (probePort(_cachedPort, _cachedCsrf)) {
                outPort = _cachedPort;
                outCsrf = _cachedCsrf;
                return true;
            }
        }
    }

    const fs::path epStatePath = resolveAgyEndpointsPath();
    auto probeRegisteredEndpoints = [&](const std::set<int>& liveListening, bool pruneDead) -> bool {
        if (epStatePath.empty()) {
            return false;
        }
        std::error_code existsEc;
        if (!fs::exists(epStatePath, existsEc)) {
            return false;
        }

        struct CliEpCandidate {
            int port = 0;
            std::string csrf;
            int64_t updatedAt = 0;
        };
        std::vector<CliEpCandidate> cliEps;
        std::vector<std::string> deadPortKeys;
        const int64_t nowSec = static_cast<int64_t>(std::time(nullptr));

        std::string lockPath = epStatePath.string() + ".lock";
        int lockFd = ::open(lockPath.c_str(), O_CREAT | O_RDWR, 0600);
        if (lockFd >= 0) {
            (void)::flock(lockFd, LOCK_SH);
        }
        try {
            std::ifstream ef(epStatePath);
            auto ej = nlohmann::json::parse(ef, nullptr, false);
            if (!ej.is_discarded() && ej.is_object() &&
                ej.contains("endpoints") && ej["endpoints"].is_object()) {
                for (auto it = ej["endpoints"].begin(); it != ej["endpoints"].end(); ++it) {
                    if (!it.value().is_object()) continue;
                    int p = it.value().value("port", 0);
                    if (p <= 0) {
                        try { p = std::stoi(it.key()); } catch (...) { p = 0; }
                    }
                    std::string tok = it.value().value("csrf_token", "");
                    int64_t upd = it.value().value("updated_at", static_cast<int64_t>(0));
                    if (p <= 0 || p > 65535 || tok.empty()) {
                        continue;
                    }
                    if (!liveListening.empty() && liveListening.count(p) == 0) {
                        if (upd <= 0 || (nowSec - upd) >= 15) {
                            deadPortKeys.push_back(it.key());
                        }
                        continue;
                    }
                    cliEps.push_back({p, tok, upd});
                }
            }
        } catch (...) {
        }
        if (lockFd >= 0) {
            (void)::flock(lockFd, LOCK_UN);
            ::close(lockFd);
        }

        if (pruneDead && !deadPortKeys.empty()) {
            int wLockFd = ::open(lockPath.c_str(), O_CREAT | O_RDWR, 0600);
            if (wLockFd >= 0) {
                (void)::flock(wLockFd, LOCK_EX);
            }
            try {
                std::ifstream ef(epStatePath);
                auto ej = nlohmann::json::parse(ef, nullptr, false);
                if (!ej.is_discarded() && ej.is_object() &&
                    ej.contains("endpoints") && ej["endpoints"].is_object()) {
                    bool modified = false;
                    for (const auto& k : deadPortKeys) {
                        auto it = ej["endpoints"].find(k);
                        if (it != ej["endpoints"].end()) {
                            int p = it.value().is_object() ? it.value().value("port", 0) : 0;
                            int64_t upd = it.value().is_object()
                                ? it.value().value("updated_at", static_cast<int64_t>(0)) : 0;
                            if (p > 0 && liveListening.count(p) == 0 &&
                                (upd <= 0 || (nowSec - upd) >= 15)) {
                                ej["endpoints"].erase(it);
                                modified = true;
                            }
                        }
                    }
                    if (modified) {
                        std::string tmpPath = epStatePath.string() + ".tmp." + std::to_string(::getpid());
                        int tmpFd = ::open(tmpPath.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0600);
                        if (tmpFd >= 0) {
                            std::string dumped = ej.dump(2);
                            ssize_t wr = ::write(tmpFd, dumped.data(), dumped.size());
                            ::close(tmpFd);
                            if (wr == static_cast<ssize_t>(dumped.size())) {
                                std::error_code renEc;
                                fs::rename(tmpPath, epStatePath, renEc);
                                if (renEc) {
                                    fs::remove(tmpPath, renEc);
                                }
                            } else {
                                std::error_code rmEc;
                                fs::remove(tmpPath, rmEc);
                            }
                        }
                    }
                }
            } catch (...) {
            }
            if (wLockFd >= 0) {
                (void)::flock(wLockFd, LOCK_UN);
                ::close(wLockFd);
            }
        }

        std::sort(cliEps.begin(), cliEps.end(),
                  [](const CliEpCandidate& a, const CliEpCandidate& b) {
                      return a.updatedAt > b.updatedAt;
                  });
        for (const auto& cand : cliEps) {
            if (probePort(cand.port, cand.csrf)) {
                _cachedPort = cand.port;
                _cachedCsrf = cand.csrf;
                outPort = cand.port;
                outCsrf = cand.csrf;
                return true;
            }
        }
        return false;
    };

    // 1. Prefer active agy CLI LanguageServer endpoints registered in agy_ls_endpoints.json
    if (probeRegisteredEndpoints(listeningPorts, true)) {
        return true;
    }

    std::string envCsrf;
    const char* envTok = std::getenv("ANTIGRAVITY_CSRF_TOKEN");
    if (envTok && *envTok && !_envEndpointDead) {
        envCsrf = envTok;
    }

    const pid_t selfPid = ::getpid();
    bool sawUnregisteredAgy = false;

    if (fs::exists("/proc")) {
        std::vector<pid_t> candidatePids;
        try {
            for (const auto& entry : fs::directory_iterator("/proc")) {
                if (!entry.is_directory()) continue;
                std::string dirName = entry.path().filename().string();
                if (!std::all_of(dirName.begin(), dirName.end(), ::isdigit)) continue;

                pid_t pid = std::stoi(dirName);
                if (pid > 0 && pid != selfPid) {
                    candidatePids.push_back(pid);
                }
            }
        } catch (...) {
        }

        // Sort PIDs in descending order (highest/newest PID first)
        std::sort(candidatePids.begin(), candidatePids.end(), std::greater<pid_t>());

        // 2. Scan /proc/<pid>/environ for ANTIGRAVITY_LS_ADDRESS and ANTIGRAVITY_CSRF_TOKEN
        //    (set on MCP servers and child processes spawned by active agy CLI / IDE sessions;
        //    skip selfPid so stale env inherited by a long-running screen shell is ignored)
        std::set<std::pair<int, std::string>> probedEnvEndpoints;
        for (pid_t pid : candidatePids) {
            std::string envPath = "/proc/" + std::to_string(pid) + "/environ";
            std::string envContent;
            try {
                std::ifstream envFile(envPath, std::ios::binary);
                if (!envFile.is_open()) continue;
                envContent.assign((std::istreambuf_iterator<char>(envFile)),
                                  std::istreambuf_iterator<char>());
            } catch (...) {
                continue;
            }
            if (envContent.find("ANTIGRAVITY_LS_ADDRESS=") == std::string::npos) {
                continue;
            }

            std::string procAddr;
            std::string procCsrf;
            size_t pos = 0;
            while (pos < envContent.size()) {
                std::string entry = envContent.c_str() + pos;
                if (entry.rfind("ANTIGRAVITY_LS_ADDRESS=", 0) == 0) {
                    procAddr = entry.substr(std::strlen("ANTIGRAVITY_LS_ADDRESS="));
                } else if (entry.rfind("ANTIGRAVITY_CSRF_TOKEN=", 0) == 0) {
                    procCsrf = entry.substr(std::strlen("ANTIGRAVITY_CSRF_TOKEN="));
                }
                pos += entry.length() + 1;
            }

            if (!procAddr.empty() && !procCsrf.empty()) {
                auto colon = procAddr.rfind(':');
                if (colon != std::string::npos) {
                    try {
                        int p = std::stoi(procAddr.substr(colon + 1));
                        if (p > 0 && p <= 65535 &&
                            (listeningPorts.empty() || listeningPorts.count(p) > 0) &&
                            probedEnvEndpoints.insert({p, procCsrf}).second) {
                            if (probePort(p, procCsrf)) {
                                _cachedPid = pid;
                                _cachedPort = p;
                                _cachedCsrf = procCsrf;
                                outPort = p;
                                outCsrf = procCsrf;
                                return true;
                            }
                        }
                    } catch (...) {}
                }
            }
        }

        // 3. Scan /proc/<pid>/comm and /proc/<pid>/cmdline for language_server or agy processes
        for (pid_t pid : candidatePids) {
            std::string comm;
            try {
                std::ifstream commFile("/proc/" + std::to_string(pid) + "/comm");
                if (commFile.is_open()) {
                    std::getline(commFile, comm);
                    while (!comm.empty() && (comm.back() == '\n' || comm.back() == '\r')) {
                        comm.pop_back();
                    }
                }
            } catch (...) {
            }

            std::string cmdlinePath = "/proc/" + std::to_string(pid) + "/cmdline";
            std::string content;
            try {
                std::ifstream cmdlineFile(cmdlinePath);
                if (!cmdlineFile.is_open()) continue;

                content.assign((std::istreambuf_iterator<char>(cmdlineFile)),
                               std::istreambuf_iterator<char>());
            } catch (...) {
                continue;
            }

            const bool isAgyComm = (comm == "agy" || comm.rfind("language_server", 0) == 0);
            if (!isAgyComm &&
                content.find("language_server") == std::string::npos &&
                content.find("agy") == std::string::npos) {
                continue;
            }
            if (comm == "aimon") {
                continue;
            }

            // Extract CSRF token (--csrf_token <val> or --csrf_token=<val>)
            std::string discoveredCsrf;
            size_t pos = 0;
            while (pos < content.size()) {
                std::string arg = content.c_str() + pos;
                if (arg == "--csrf_token" && (pos + arg.length() + 1) < content.size()) {
                    discoveredCsrf = content.c_str() + pos + arg.length() + 1;
                    break;
                }
                if (arg.rfind("--csrf_token=", 0) == 0) {
                    discoveredCsrf = arg.substr(std::strlen("--csrf_token="));
                    break;
                }
                pos += arg.length() + 1;
            }

            std::vector<int> ports = findCandidateListeningPorts(pid);
            if (isAgyComm && !ports.empty()) {
                sawUnregisteredAgy = true;
            }

            if (discoveredCsrf.empty()) {
                if (!envCsrf.empty()) {
                    discoveredCsrf = envCsrf;
                } else if (!_config.csrfToken.empty()) {
                    discoveredCsrf = _config.csrfToken;
                }
            }

            if (discoveredCsrf.empty()) {
                continue;
            }

            if (pid == _cachedPid && _cachedPort > 0 && probePort(_cachedPort, discoveredCsrf)) {
                _cachedCsrf = discoveredCsrf;
                outPort = _cachedPort;
                outCsrf = discoveredCsrf;
                return true;
            }

            for (int p : ports) {
                if (probePort(p, discoveredCsrf)) {
                    _cachedPid = pid;
                    _cachedPort = p;
                    _cachedCsrf = discoveredCsrf;
                    outPort = p;
                    outCsrf = discoveredCsrf;
                    return true;
                }
            }
        }
    }

    // 4. Auto-heal: if a live agy CLI process is listening on TCP without a registered
    //    CSRF token yet, touch the aimon-ls-registrar sidecar and await registration.
    if (sawUnregisteredAgy && triggerSidecarRegistration()) {
        for (int waitStep = 0; waitStep < 25; ++waitStep) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            listeningPorts = scanAllListeningTcpPorts();
            if (probeRegisteredEndpoints(listeningPorts, false)) {
                return true;
            }
        }
    }

    // 5. Last-resort fallback: daemon's own ANTIGRAVITY_LS_ADDRESS env (cached dead after 1 miss)
    if (!_envEndpointDead) {
        const char* envAddr = std::getenv("ANTIGRAVITY_LS_ADDRESS");
        if (envAddr && *envAddr && !envCsrf.empty()) {
            std::string addrStr(envAddr);
            auto colon = addrStr.rfind(':');
            if (colon != std::string::npos) {
                try {
                    int p = std::stoi(addrStr.substr(colon + 1));
                    if (p > 0 && p <= 65535 &&
                        (listeningPorts.empty() || listeningPorts.count(p) > 0) &&
                        probePort(p, envCsrf)) {
                        _cachedPort = p;
                        _cachedCsrf = envCsrf;
                        outPort = p;
                        outCsrf = envCsrf;
                        return true;
                    }
                } catch (...) {}
            }
            _envEndpointDead = true;
        }
    }

    return false;
}

AntigravityStatus AntigravityCollector::fetchStatus() {
    AntigravityStatus status;
    int port = 0;
    std::string csrf;

    if (!discoverProcess(port, csrf)) {
        status.isRunning = false;
        status.errorMessage = "Antigravity language server process not running or unreachable";
        return status;
    }

    try {
        std::string statusBody;
        int httpStatus = 0;
        if (!postLsJson(port, csrf,
                        "/exa.language_server_pb.LanguageServerService/GetUserStatus",
                        statusBody, httpStatus)) {
            status.isRunning = false;
            status.errorMessage = "RPC call GetUserStatus failed (status: " +
                (httpStatus > 0 ? std::to_string(httpStatus) : "connection error") + ")";
            return status;
        }

        nlohmann::json j = nlohmann::json::parse(statusBody, nullptr, false);
        if (j.is_discarded() || !j.contains("userStatus")) {
            status.isRunning = false;
            status.errorMessage = "Invalid JSON response received from language server";
            return status;
        }

        status.isRunning = true;
        const auto& userStatus = j["userStatus"];

        if (userStatus.contains("userTier") && userStatus["userTier"].contains("name") &&
            userStatus["userTier"]["name"].is_string()) {
            status.planTier = userStatus["userTier"]["name"].get<std::string>();
        } else if (userStatus.contains("planStatus")) {
            const auto& ps = userStatus["planStatus"];
            if (ps.contains("planInfo") && ps["planInfo"].contains("planName")) {
                status.planTier = ps["planInfo"]["planName"];
            }
        }

        auto parseIntOrString = [](const nlohmann::json& jVal, int defaultVal = 0) -> int {
            if (jVal.is_number_integer()) {
                return jVal.get<int>();
            } else if (jVal.is_string()) {
                try {
                    return std::stoi(jVal.get<std::string>());
                } catch (...) {}
            }
            return defaultVal;
        };

        // Parse available credits from userTier or userStatus
        const nlohmann::json* creditsArray = nullptr;
        if (userStatus.contains("userTier") && userStatus["userTier"].contains("availableCredits") &&
            userStatus["userTier"]["availableCredits"].is_array()) {
            creditsArray = &userStatus["userTier"]["availableCredits"];
        } else if (userStatus.contains("availableCredits") && userStatus["availableCredits"].is_array()) {
            creditsArray = &userStatus["availableCredits"];
        }

        if (creditsArray) {
            for (const auto& c : *creditsArray) {
                if (!c.is_object()) continue;
                UserCredit uc;
                if (c.contains("creditType") && c["creditType"].is_string()) {
                    uc.creditType = c["creditType"].get<std::string>();
                }
                if (c.contains("creditAmount")) {
                    uc.creditAmount = parseIntOrString(c["creditAmount"], 0);
                }
                if (c.contains("minimumCreditAmountForUsage")) {
                    uc.minimumCreditAmountForUsage = parseIntOrString(c["minimumCreditAmountForUsage"], 0);
                }
                status.availableCredits.push_back(uc);
            }
        }

        // Parse prompt and flow credits from planStatus
        if (userStatus.contains("planStatus") && userStatus["planStatus"].is_object()) {
            const auto& ps = userStatus["planStatus"];
            if (ps.contains("availablePromptCredits")) {
                status.availablePromptCredits = parseIntOrString(ps["availablePromptCredits"], 0);
            }
            if (ps.contains("availableFlowCredits")) {
                status.availableFlowCredits = parseIntOrString(ps["availableFlowCredits"], 0);
            }
            if (ps.contains("planInfo") && ps["planInfo"].is_object()) {
                const auto& pi = ps["planInfo"];
                if (pi.contains("monthlyPromptCredits")) {
                    status.monthlyPromptCredits = parseIntOrString(pi["monthlyPromptCredits"], 0);
                }
                if (pi.contains("monthlyFlowCredits")) {
                    status.monthlyFlowCredits = parseIntOrString(pi["monthlyFlowCredits"], 0);
                }
            }
        }


        if (userStatus.contains("cascadeModelConfigData") &&
            userStatus["cascadeModelConfigData"].contains("clientModelConfigs")) {
            for (const auto& mc : userStatus["cascadeModelConfigData"]["clientModelConfigs"]) {
                ModelQuota mq;
                if (mc.contains("label")) mq.modelName = mc["label"];
                if (mc.contains("modelId")) mq.modelId = mc["modelId"];
                if (mc.contains("quotaInfo")) {
                    const auto& qi = mc["quotaInfo"];
                    if (qi.contains("remainingFraction")) {
                        mq.remainingFraction = qi["remainingFraction"];
                    }
                    if (qi.contains("resetTime")) {
                        mq.resetTimeIso = qi["resetTime"];
                        mq.resetTimestamp = parseIsoTimestamp(mq.resetTimeIso);
                    }
                }
                status.models.push_back(mq);
            }
        }

        // Query authoritative quota groups (Weekly & 5-Hour limits matching the IDE)
        try {
            std::string quotaBody;
            int quotaHttpStatus = 0;
            if (postLsJson(port, csrf,
                           "/exa.language_server_pb.LanguageServerService/RetrieveUserQuotaSummary",
                           quotaBody, quotaHttpStatus)) {
                nlohmann::json qj = nlohmann::json::parse(quotaBody, nullptr, false);
                if (!qj.is_discarded() && qj.contains("response") && qj["response"].contains("groups")) {
                    status.quotaGroups.clear();
                    for (const auto& g : qj["response"]["groups"]) {
                        if (!g.is_object()) continue;
                        QuotaGroup qg;
                        if (g.contains("displayName") && g["displayName"].is_string()) {
                            qg.displayName = g["displayName"].get<std::string>();
                        }
                        if (g.contains("description") && g["description"].is_string()) {
                            qg.description = g["description"].get<std::string>();
                        }

                        if (g.contains("buckets") && g["buckets"].is_array()) {
                            for (const auto& b : g["buckets"]) {
                                if (!b.is_object()) continue;
                                QuotaBucket qb;
                                if (b.contains("bucketId") && b["bucketId"].is_string()) {
                                    qb.bucketId = b["bucketId"].get<std::string>();
                                }
                                if (b.contains("displayName") && b["displayName"].is_string()) {
                                    qb.displayName = b["displayName"].get<std::string>();
                                }
                                if (b.contains("window") && b["window"].is_string()) {
                                    qb.window = b["window"].get<std::string>();
                                }
                                if (b.contains("description") && b["description"].is_string()) {
                                    qb.description = b["description"].get<std::string>();
                                }
                                if (b.contains("remainingFraction") && b["remainingFraction"].is_number()) {
                                    qb.remainingFraction = b["remainingFraction"].get<double>();
                                }
                                if (b.contains("resetTime") && b["resetTime"].is_string()) {
                                    qb.resetTimeIso = b["resetTime"].get<std::string>();
                                    qb.resetTimestamp = parseIsoTimestamp(qb.resetTimeIso);
                                }
                                qg.buckets.push_back(qb);
                            }
                        }
                        status.quotaGroups.push_back(qg);
                    }
                }
            }
        } catch (...) {}

    } catch (const std::exception& e) {
        status.isRunning = false;
        status.errorMessage = std::string("Exception fetching Antigravity status: ") + e.what();
    }

    return status;
}

void AntigravityCollector::syncTranscriptTelemetry() {
    if (!_config.autoDiscover) {
        return;
    }

    time_t now = time(nullptr);
    if (_lastTranscriptScan != 0 && (now - _lastTranscriptScan < 5)) {
        return; // Throttle scan to every 5s
    }
    _lastTranscriptScan = now;

    const char *home = getenv("HOME");
    if (!home) return;

    // Ensure any uninitialized 4096-byte conversation .db files have empty tables so ccusage antigravity succeeds
    static const char* kConvSchemaSql =
        "CREATE TABLE IF NOT EXISTS `trajectory_meta` (`trajectory_id` text,`cascade_id` text,`trajectory_type` integer,`source` integer,PRIMARY KEY (`trajectory_id`));"
        "CREATE TABLE IF NOT EXISTS `steps` (`idx` integer,`step_type` integer NOT NULL DEFAULT 0,`status` integer NOT NULL DEFAULT 0,`has_subtrajectory` numeric NOT NULL DEFAULT false,`metadata` blob,`error_details` blob,`permissions` blob,`task_details` blob,`render_info` blob,`step_payload` blob,`step_format` integer NOT NULL DEFAULT 0,PRIMARY KEY (`idx`));"
        "CREATE TABLE IF NOT EXISTS `gen_metadata` (`idx` integer,`data` blob,`size` integer NOT NULL DEFAULT 0,PRIMARY KEY (`idx`));"
        "CREATE TABLE IF NOT EXISTS `executor_metadata` (`idx` integer,`data` blob,PRIMARY KEY (`idx`));"
        "CREATE TABLE IF NOT EXISTS `parent_references` (`idx` integer,`data` blob,PRIMARY KEY (`idx`));"
        "CREATE TABLE IF NOT EXISTS `trajectory_metadata_blob` (`id` text DEFAULT \"main\",`data` blob,PRIMARY KEY (`id`));"
        "CREATE TABLE IF NOT EXISTS `battle_mode_infos` (`idx` integer,`data` blob,PRIMARY KEY (`idx`));";

    for (const char* sub : {"antigravity-ide", "antigravity-cli"}) {
        fs::path convDir = fs::path(home) / ".gemini" / sub / "conversations";
        if (fs::exists(convDir) && fs::is_directory(convDir)) {
            try {
                for (const auto& entry : fs::directory_iterator(convDir)) {
                    if (!entry.is_regular_file() || entry.path().extension() != ".db") continue;
                    if (fs::file_size(entry.path()) <= 4096) {
                        sqlite3* db = nullptr;
                        if (sqlite3_open(entry.path().c_str(), &db) == SQLITE_OK && db) {
                            sqlite3_exec(db, kConvSchemaSql, nullptr, nullptr, nullptr);
                        }
                        if (db) sqlite3_close(db);
                    }
                }
            } catch (...) {}
        }
    }

    std::vector<fs::path> brainDirs = {
        fs::path(home) / ".gemini" / "antigravity-ide" / "brain",
        fs::path(home) / ".gemini" / "antigravity-cli" / "brain"
    };

    for (const auto& brainDir : brainDirs) {
        if (!fs::exists(brainDir) || !fs::is_directory(brainDir)) {
            continue;
        }

        try {
            for (const auto& entry : fs::directory_iterator(brainDir)) {
            if (!entry.is_directory()) continue;
            std::string convId = entry.path().filename().string();
            fs::path transcriptPath = entry.path() / ".system_generated" / "logs" / "transcript.jsonl";
            if (!fs::exists(transcriptPath)) continue;

            auto ftime = fs::last_write_time(transcriptPath);
            auto sctp = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
                ftime - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
            std::time_t mtime = std::chrono::system_clock::to_time_t(sctp);
            if (now - mtime > 60 * 86400) continue; // Skip stale files older than 60d

            int64_t lastOffset = 0;
            auto it = _transcriptOffsets.find(transcriptPath.string());
            if (it != _transcriptOffsets.end()) {
                lastOffset = it->second;
            }

            uintmax_t curSize = fs::file_size(transcriptPath);
            std::string sessionId = "sess-" + (convId.length() >= 8 ? convId.substr(0, 8) : convId);
            std::string sessionStatus = (now - mtime < 300) ? "RUNNING" : "COMPLETED";
            if (curSize <= static_cast<uintmax_t>(lastOffset)) {
                AgentTelemetryDb::getInstance().touchSession(sessionId, sessionStatus, mtime);
                continue; // No new data
            }

            std::ifstream ifs(transcriptPath);
            if (!ifs.is_open()) continue;

            if (lastOffset > 0) {
                ifs.seekg(lastOffset);
            }

            std::string line;
            std::vector<nlohmann::json> parsedSteps;

            while (std::getline(ifs, line)) {
                if (line.empty()) continue;
                try {
                    auto j = nlohmann::json::parse(line, nullptr, false);
                    if (!j.is_discarded() && j.is_object()) {
                        parsedSteps.push_back(std::move(j));
                    }
                } catch (...) {}
            }

            _transcriptOffsets[transcriptPath.string()] = curSize;
            if (parsedSteps.empty()) continue;

            std::vector<AgentLifecycleEvent> eventsBatch;
            int64_t lastTs = 0;

            for (size_t i = 0; i < parsedSteps.size(); ++i) {
                const auto& j = parsedSteps[i];
                std::string stype = j.value("type", "");
                std::string status = j.value("status", "DONE");
                std::string iso = j.value("created_at", "");
                int stepIdx = j.value("step_index", static_cast<int>(i));

                int64_t stepTs = mtime;
                if (!iso.empty()) {
                    stepTs = std::chrono::system_clock::to_time_t(parseIsoTimestamp(iso));
                }
                lastTs = stepTs;

                double stepDurationMs = 0.0;
                if (i + 1 < parsedSteps.size()) {
                    std::string nextIso = parsedSteps[i + 1].value("created_at", "");
                    if (!iso.empty() && !nextIso.empty()) {
                        auto tp1 = parseIsoTimestamp(iso);
                        auto tp2 = parseIsoTimestamp(nextIso);
                        double dms = std::chrono::duration<double, std::milli>(tp2 - tp1).count();
                        if (dms >= 0.0 && dms <= 300000.0) {
                            stepDurationMs = dms;
                        }
                    }
                }

                if (stype == "USER_INPUT") {
                    AgentLifecycleEvent ev;
                    ev.timestamp = stepTs;
                    ev.sessionId = sessionId;
                    ev.agentType = "antigravity";
                    ev.eventType = "USER_TURN";
                    ev.stepIndex = stepIdx;
                    ev.durationMs = 0.0;
                    ev.status = (status == "ERROR" ? "ERROR" : "OK");
                    eventsBatch.push_back(ev);
                } else if (stype == "PLANNER_RESPONSE") {
                    AgentLifecycleEvent ev;
                    ev.timestamp = stepTs;
                    ev.sessionId = sessionId;
                    ev.agentType = "antigravity";
                    ev.eventType = "THINKING";
                    ev.stepIndex = stepIdx;
                    ev.durationMs = stepDurationMs;
                    ev.status = (status == "ERROR" ? "ERROR" : "OK");
                    eventsBatch.push_back(ev);
                }

                if (j.contains("tool_calls") && j["tool_calls"].is_array()) {
                    for (const auto& tc : j["tool_calls"]) {
                        if (tc.is_object() && tc.contains("name")) {
                            AgentLifecycleEvent ev;
                            ev.timestamp = stepTs;
                            ev.sessionId = sessionId;
                            ev.agentType = "antigravity";
                            ev.eventType = "TOOL_CALL";
                            ev.stepIndex = stepIdx;
                            ev.toolName = tc["name"].get<std::string>();
                            ev.durationMs = stepDurationMs;
                            ev.status = (status == "ERROR" ? "ERROR" : "OK");
                            eventsBatch.push_back(ev);
                        }
                    }
                }

                if (stype == "RUN_COMMAND" || stype == "VIEW_FILE" || stype == "WRITE_TO_FILE" ||
                    stype == "REPLACE_FILE_CONTENT" || stype == "MULTI_REPLACE_FILE_CONTENT" ||
                    stype == "GREP_SEARCH" || stype == "LIST_DIRECTORY") {
                    std::string tname = stype;
                    std::transform(tname.begin(), tname.end(), tname.begin(), ::tolower);
                    AgentLifecycleEvent ev;
                    ev.timestamp = stepTs;
                    ev.sessionId = sessionId;
                    ev.agentType = "antigravity";
                    ev.eventType = "TOOL_CALL";
                    ev.stepIndex = stepIdx;
                    ev.toolName = tname;
                    ev.durationMs = stepDurationMs;
                    ev.status = (status == "ERROR" ? "ERROR" : "OK");
                    eventsBatch.push_back(ev);
                }
            }

            if (!eventsBatch.empty()) {
                AgentTelemetryDb::getInstance().insertEventsBatch(eventsBatch);
            }
            int64_t sessionEnd = lastTs > 0 ? lastTs : mtime;
            sessionStatus = (now - sessionEnd < 300) ? "RUNNING" : "COMPLETED";
            AgentTelemetryDb::getInstance().touchSession(sessionId, sessionStatus, sessionEnd);
            }
        } catch (...) {}
    }
}

} // namespace aimon

/*
 * Local variables:
 * mode: C++
 * c-file-style: "BSD"
 * c-basic-offset: 4
 * tab-width: 4
 * indent-tabs-mode: nil
 * End:
 */
