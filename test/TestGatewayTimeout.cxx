/*
 * TestGatewayTimeout.cxx
 *
 * Copyright (C) 2026, Charles Chiou
 */

#include "DynamicToolRegistry.hxx"
#include "TcpGateway.hxx"
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <cassert>
#include <chrono>
#include <iostream>
#include <thread>
#include <atomic>
#include <vector>
#include <string>

using namespace aimon;

static void testTimeoutCalculation() {
    std::cout << "[TEST] 1. Timeout calculation formula..." << std::endl;

    // Default case (no timeout_sec, non-flash tool)
    {
        nlohmann::json args = nlohmann::json::object();
        int t = TcpGateway::calculateToolTimeoutMs("embdevenv_get_target_status", args);
        assert(t == 45000);
    }

    // Console catch bootloader with default 30s timeout_sec
    {
        nlohmann::json args = {{"timeout_sec", 30}};
        int t = TcpGateway::calculateToolTimeoutMs("embdevenv_console_catch_bootloader", args);
        assert(t == 40000);
    }

    // Console catch bootloader with 60s timeout_sec
    {
        nlohmann::json args = {{"timeout_sec", 60}};
        int t = TcpGateway::calculateToolTimeoutMs("embdevenv_console_catch_bootloader", args);
        assert(t == 70000);
    }

    // Console expect with timeout_ms (2000ms + 10s grace = 12000ms)
    {
        nlohmann::json args = {{"timeout_ms", 2000}};
        int t = TcpGateway::calculateToolTimeoutMs("embdevenv_console_expect", args);
        assert(t == 12000);
    }

    // Console expect without explicit timeout (60s default + 10s grace = 70000ms)
    {
        nlohmann::json args = nlohmann::json::object();
        int t = TcpGateway::calculateToolTimeoutMs("embdevenv_console_expect", args);
        assert(t == 70000);
    }

    // Console load without explicit timeout (300s default + 10s grace = 310000ms)
    {
        nlohmann::json args = nlohmann::json::object();
        int t = TcpGateway::calculateToolTimeoutMs("embdevenv_console_load", args);
        assert(t == 310000);
    }

    // Flash tool without timeout_sec
    {
        nlohmann::json args = nlohmann::json::object();
        int t = TcpGateway::calculateToolTimeoutMs("embdevenv_flash_target", args);
        assert(t == 180000);
    }

    // Flash tool with custom timeout_sec
    {
        nlohmann::json args = {{"timeout_sec", 300}};
        int t = TcpGateway::calculateToolTimeoutMs("embdevenv_flash_target", args);
        assert(t == 310000);
    }

    std::cout << "  [PASS] Timeout calculation formula verified." << std::endl;
}

static void testTcpGatewayTimeoutExecution() {
    std::cout << "[TEST] 2. End-to-end TcpGateway timeout execution on ephemeral port..." << std::endl;

    const int testPort = 29885;
    DynamicToolRegistry registry;
    TcpGateway gateway(registry);

    bool started = gateway.start("127.0.0.1", testPort);
    assert(started);
    assert(gateway.isRunning());

    // Connect mock client socket
    int clientFd = ::socket(AF_INET, SOCK_STREAM, 0);
    assert(clientFd >= 0);

    struct sockaddr_in saddr;
    std::memset(&saddr, 0, sizeof(saddr));
    saddr.sin_family = AF_INET;
    saddr.sin_port = htons(testPort);
    ::inet_pton(AF_INET, "127.0.0.1", &saddr.sin_addr);

    // Connect with retries
    bool connected = false;
    for (int i = 0; i < 20; ++i) {
        if (::connect(clientFd, (struct sockaddr*)&saddr, sizeof(saddr)) == 0) {
            connected = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    assert(connected);

    // Start background receiver/responder loop for mock client
    std::atomic<bool> clientRunning{true};
    std::thread clientThread([clientFd, &clientRunning]() {
        std::string buffer;
        char buf[1024];
        while (clientRunning.load()) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(clientFd, &rfds);
            struct timeval tv;
            tv.tv_sec = 0;
            tv.tv_usec = 30000;
            int ret = ::select(clientFd + 1, &rfds, nullptr, nullptr, &tv);
            if (ret <= 0) continue;

            ssize_t n = ::read(clientFd, buf, sizeof(buf));
            if (n <= 0) break;
            buffer.append(buf, n);

            size_t pos;
            while ((pos = buffer.find('\n')) != std::string::npos) {
                std::string line = buffer.substr(0, pos);
                buffer.erase(0, pos + 1);
                if (line.empty()) continue;

                auto j = nlohmann::json::parse(line, nullptr, false);
                if (j.is_discarded()) continue;

                if (j.contains("method") && j["method"] == "tools/call") {
                    std::string tool = j["params"]["name"];
                    auto reqId = j["id"];
                    if (tool == "mock_quick_tool") {
                        nlohmann::json resp = {
                            {"jsonrpc", "2.0"},
                            {"id", reqId},
                            {"result", {{"status", "ok"}, {"caught", true}}}
                        };
                        std::string respStr = resp.dump() + "\n";
                        ::write(clientFd, respStr.data(), respStr.size());
                    }
                    // For mock_console_catch_bootloader: intentionally do nothing (simulating silence)
                }
            }
        }
    });

    // Register mock tools
    nlohmann::json regMsg = {
        {"jsonrpc", "2.0"},
        {"id", 1},
        {"method", "gateway/register"},
        {"params", {
            {"subsystem", "embdevenv"},
            {"tools", {
                {
                    {"name", "mock_console_catch_bootloader"},
                    {"description", "Mock bootloader catcher"},
                    {"inputSchema", {{"type", "object"}}}
                },
                {
                    {"name", "mock_quick_tool"},
                    {"description", "Mock fast tool"},
                    {"inputSchema", {{"type", "object"}}}
                }
            }}
        }}
    };

    std::string regStr = regMsg.dump() + "\n";
    ssize_t sent = ::write(clientFd, regStr.data(), regStr.size());
    assert(sent == (ssize_t)regStr.size());

    // Allow registration to process
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    assert(registry.hasTool("mock_console_catch_bootloader"));
    assert(registry.hasTool("mock_quick_tool"));

    // Sub-test A: Test callTool timeout expiration
    {
        std::cout << "  Sub-test 2a: Testing callTool timeout expiration (300ms)..." << std::endl;
        nlohmann::json args = {{"timeout_sec", 30}};
        nlohmann::json result;
        std::string err;

        auto t0 = std::chrono::steady_clock::now();
        bool ok = gateway.callTool("mock_console_catch_bootloader", args, result, err, 300);
        auto t1 = std::chrono::steady_clock::now();
        auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();

        assert(!ok);
        assert(err.find("Timed out waiting for subsystem 'embdevenv'") != std::string::npos);
        std::cout << "    Timeout returned error: '" << err << "' in " << elapsedMs << " ms" << std::endl;
        assert(elapsedMs >= 250 && elapsedMs <= 600);
        std::cout << "  [PASS] 2a. Expired timeout handled cleanly within tolerance." << std::endl;
    }

    // Sub-test B: Test callTool successful response before timeout
    {
        std::cout << "  Sub-test 2b: Testing callTool quick success before timeout..." << std::endl;
        nlohmann::json args = nlohmann::json::object();
        nlohmann::json result;
        std::string err;

        auto t0 = std::chrono::steady_clock::now();
        bool ok = gateway.callTool("mock_quick_tool", args, result, err, 2000);
        auto t1 = std::chrono::steady_clock::now();
        auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();

        assert(ok);
        assert(result.contains("status") && result["status"] == "ok");
        assert(result.contains("caught") && result["caught"] == true);
        std::cout << "    Response: " << result.dump() << " received in " << elapsedMs << " ms" << std::endl;
        std::cout << "  [PASS] 2b. Successful tool execution received." << std::endl;
    }

    // Sub-test C: Subsystem disconnect handling
    {
        std::cout << "  Sub-test 2c: Testing socket disconnect during tool execution..." << std::endl;
        std::thread caller([&gateway]() {
            nlohmann::json args = nlohmann::json::object();
            nlohmann::json result;
            std::string err;
            bool ok = gateway.callTool("mock_console_catch_bootloader", args, result, err, 5000);
            assert(!ok);
            assert(err.find("Subsystem disconnected") != std::string::npos ||
                   err.find("Timed out") != std::string::npos);
            std::cout << "    Caller correctly received on disconnect: '" << err << "'" << std::endl;
        });

        // Give caller a moment to send the request
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        clientRunning.store(false);
        ::close(clientFd);

        caller.join();
        std::cout << "  [PASS] 2c. Subsystem disconnect handled immediately." << std::endl;
    }

    if (clientThread.joinable()) {
        clientThread.join();
    }

    gateway.stop();
    assert(!gateway.isRunning());
    std::cout << "  [PASS] 2. End-to-end TcpGateway timeout verification passed." << std::endl;
}

static void testMonitorDeduplicationUnregisterAndTtl() {
    std::cout << "[TEST] 3. Monitor deduplication, gateway/unregister, TTL eviction & multi-client tool fallback..." << std::endl;

    // 3a. Multi-client tool fallback in DynamicToolRegistry
    {
        DynamicToolRegistry reg;
        nlohmann::json tools = nlohmann::json::array({
            {
                {"name", "abc80_read_cpu"},
                {"description", "Read Z80 CPU state"},
                {"inputSchema", {{"type", "object"}}}
            }
        });
        std::vector<std::string> added1, added2, removed;
        assert(reg.registerTools(1, "abc80", tools, added1));
        assert(reg.getToolClientId("abc80_read_cpu") == 1);

        // Second (ephemeral) client registers same tool name
        assert(reg.registerTools(2, "abc80", tools, added2));
        assert(reg.getToolClientId("abc80_read_cpu") == 2);

        // When client 2 disconnects, ownership must fall back to client 1!
        reg.unregisterClient(2, removed);
        assert(reg.hasTool("abc80_read_cpu"));
        assert(reg.getToolClientId("abc80_read_cpu") == 1);

        // When client 1 disconnects, tool is finally removed
        assert(reg.unregisterClient(1, removed));
        assert(!reg.hasTool("abc80_read_cpu"));
        std::cout << "  [PASS] 3a. Multi-client DynamicToolRegistry fallback verified." << std::endl;
    }

    // 3b. Same-host stale monitor eviction, gateway/unregister, and TTL pruning
    const int testPort = 29886;
    DynamicToolRegistry registry;
    TcpGateway gateway(registry);
    assert(gateway.start("127.0.0.1", testPort));

    auto connectClient = [testPort]() -> int {
        int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        assert(fd >= 0);
        struct sockaddr_in saddr;
        std::memset(&saddr, 0, sizeof(saddr));
        saddr.sin_family = AF_INET;
        saddr.sin_port = htons(testPort);
        ::inet_pton(AF_INET, "127.0.0.1", &saddr.sin_addr);
        bool ok = false;
        for (int i = 0; i < 20; ++i) {
            if (::connect(fd, (struct sockaddr*)&saddr, sizeof(saddr)) == 0) {
                ok = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        assert(ok);
        return fd;
    };

    // Client A connects on web_port 18081 and disconnects ungracefully
    int fdA = connectClient();
    nlohmann::json regA = {
        {"jsonrpc", "2.0"},
        {"id", 1},
        {"method", "gateway/register"},
        {"params", {
            {"subsystem", "abc80"},
            {"display_name", "ABC-80 Microcomputer"},
            {"short_name", "ABC-80"},
            {"web_port", 18081},
            {"tools", {{{"name", "abc80_read_cpu"}, {"description", "cpu"}, {"inputSchema", {{"type", "object"}}}}}}
        }}
    };
    std::string regAStr = regA.dump() + "\n";
    assert(::write(fdA, regAStr.data(), regAStr.size()) == (ssize_t)regAStr.size());
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    ::close(fdA);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    // Verify 18081 is currently retained as disconnected
    {
        auto mons = gateway.getDiscoveredMonitors();
        int abcCount = 0;
        for (const auto& m : mons) {
            if (m.subsystem == "abc80") {
                abcCount++;
                assert(!m.connected);
                assert(m.port == 18081);
            }
        }
        assert(abcCount == 1);
    }

    // Client B connects on web_port 18082 from the same host; stale 18081 must be evicted
    int fdB = connectClient();
    nlohmann::json regB = {
        {"jsonrpc", "2.0"},
        {"id", 2},
        {"method", "gateway/register"},
        {"params", {
            {"subsystem", "abc80"},
            {"display_name", "ABC-80 Microcomputer"},
            {"short_name", "ABC-80"},
            {"web_port", 18082},
            {"tools", {{{"name", "abc80_read_cpu"}, {"description", "cpu"}, {"inputSchema", {{"type", "object"}}}}}}
        }}
    };
    std::string regBStr = regB.dump() + "\n";
    assert(::write(fdB, regBStr.data(), regBStr.size()) == (ssize_t)regBStr.size());
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    {
        auto mons = gateway.getDiscoveredMonitors();
        int abcCount = 0;
        for (const auto& m : mons) {
            if (m.subsystem == "abc80") {
                abcCount++;
                assert(m.connected);
                assert(m.port == 18082);
                assert(m.shortName == "ABC-80");
            }
        }
        assert(abcCount == 1);
    }
    std::cout << "  [PASS] 3b. Stale disconnected monitor evicted when new port registers on same host." << std::endl;

    // Client B sends explicit gateway/unregister
    nlohmann::json unregB = {
        {"jsonrpc", "2.0"},
        {"id", 3},
        {"method", "gateway/unregister"},
        {"params", {
            {"subsystem", "abc80"},
            {"web_port", 18082}
        }}
    };
    std::string unregBStr = unregB.dump() + "\n";
    assert(::write(fdB, unregBStr.data(), unregBStr.size()) == (ssize_t)unregBStr.size());
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    ::close(fdB);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    {
        auto mons = gateway.getDiscoveredMonitors();
        for (const auto& m : mons) {
            assert(m.subsystem != "abc80");
        }
        assert(!registry.hasTool("abc80_read_cpu"));
    }
    std::cout << "  [PASS] 3c. Explicit gateway/unregister immediately removes monitor and tools." << std::endl;

    // 3d. Disconnected monitor TTL expiration
    gateway.setDisconnectedMonitorTtlSec(1);
    int fdC = connectClient();
    std::string regCStr = regA.dump() + "\n";
    assert(::write(fdC, regCStr.data(), regCStr.size()) == (ssize_t)regCStr.size());
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    ::close(fdC);
    std::this_thread::sleep_for(std::chrono::milliseconds(2200));

    {
        auto mons = gateway.getDiscoveredMonitors();
        for (const auto& m : mons) {
            assert(m.subsystem != "abc80");
        }
    }
    std::cout << "  [PASS] 3d. Expired disconnected monitor pruned by TTL." << std::endl;

    gateway.stop();
}

static void testCapabilityRankedMultiClientRouting() {
    std::cout << "[TEST] 4. Capability-ranked multi-client tool routing and dynamic failover..." << std::endl;

    // Part A: DynamicToolRegistry ranking in both registration orders
    {
        nlohmann::json cpuTools = nlohmann::json::array({
            {
                {"name", "cad_calc_print_orientation_dfm"},
                {"description", "DFM Solver"},
                {"inputSchema", {{"type", "object"}}},
                {"capability_score", 1200}
            }
        });
        nlohmann::json gpuTools = nlohmann::json::array({
            {
                {"name", "cad_calc_print_orientation_dfm"},
                {"description", "DFM Solver"},
                {"inputSchema", {{"type", "object"}}},
                {"capability_score", 1089480}
            }
        });

        // 4a-1: Order 1 (CPU) then 2 (GPU)
        {
            DynamicToolRegistry reg;
            std::vector<std::string> added;
            assert(reg.registerTools(1, "eda", cpuTools, added));
            assert(reg.getToolClientId("cad_calc_print_orientation_dfm") == 1);

            assert(reg.registerTools(2, "eda", gpuTools, added));
            assert(reg.getToolClientId("cad_calc_print_orientation_dfm") == 2);

            DynamicTool best;
            assert(reg.getTool("cad_calc_print_orientation_dfm", best));
            assert(best.clientId == 2);
            assert(best.capabilityScore == 1089480);

            auto cands = reg.getToolCandidates("cad_calc_print_orientation_dfm");
            assert(cands.size() == 2);
            assert(cands[0].clientId == 2 && cands[0].capabilityScore == 1089480);
            assert(cands[1].clientId == 1 && cands[1].capabilityScore == 1200);
        }

        // 4a-2: Order 2 (GPU) then 1 (CPU) - CPU must not demote GPU!
        {
            DynamicToolRegistry reg;
            std::vector<std::string> added;
            assert(reg.registerTools(2, "eda", gpuTools, added));
            assert(reg.getToolClientId("cad_calc_print_orientation_dfm") == 2);

            assert(reg.registerTools(1, "eda", cpuTools, added));
            assert(reg.getToolClientId("cad_calc_print_orientation_dfm") == 2);

            DynamicTool best;
            assert(reg.getTool("cad_calc_print_orientation_dfm", best));
            assert(best.clientId == 2);
            assert(best.capabilityScore == 1089480);

            auto cands = reg.getToolCandidates("cad_calc_print_orientation_dfm");
            assert(cands.size() == 2);
            assert(cands[0].clientId == 2 && cands[0].capabilityScore == 1089480);
            assert(cands[1].clientId == 1 && cands[1].capabilityScore == 1200);
        }
        std::cout << "  [PASS] 4a. DynamicToolRegistry capability ranking invariant verified across both registration orders." << std::endl;
    }

    // Part B: End-to-end TcpGateway routing and failover across live sockets
    {
        const int testPort = 29887;
        DynamicToolRegistry registry;
        TcpGateway gateway(registry);
        assert(gateway.start("127.0.0.1", testPort));

        auto connectClient = [testPort]() -> int {
            int fd = ::socket(AF_INET, SOCK_STREAM, 0);
            assert(fd >= 0);
            struct sockaddr_in saddr;
            std::memset(&saddr, 0, sizeof(saddr));
            saddr.sin_family = AF_INET;
            saddr.sin_port = htons(testPort);
            ::inet_pton(AF_INET, "127.0.0.1", &saddr.sin_addr);
            bool ok = false;
            for (int i = 0; i < 20; ++i) {
                if (::connect(fd, (struct sockaddr*)&saddr, sizeof(saddr)) == 0) {
                    ok = true;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            assert(ok);
            return fd;
        };

        int fdCpu = connectClient();
        int fdGpu = connectClient();

        std::atomic<bool> cpuRunning{true};
        std::thread cpuThread([fdCpu, &cpuRunning]() {
            std::string buffer;
            char buf[1024];
            while (cpuRunning.load()) {
                fd_set rfds;
                FD_ZERO(&rfds);
                FD_SET(fdCpu, &rfds);
                struct timeval tv{0, 20000};
                int ret = ::select(fdCpu + 1, &rfds, nullptr, nullptr, &tv);
                if (ret <= 0) continue;
                ssize_t n = ::read(fdCpu, buf, sizeof(buf));
                if (n <= 0) break;
                buffer.append(buf, n);
                size_t pos;
                while ((pos = buffer.find('\n')) != std::string::npos) {
                    std::string line = buffer.substr(0, pos);
                    buffer.erase(0, pos + 1);
                    if (line.empty()) continue;
                    auto j = nlohmann::json::parse(line, nullptr, false);
                    if (j.is_discarded()) continue;
                    if (j.value("method", "") == "tools/call") {
                        auto reqId = j["id"];
                        nlohmann::json resp = {
                            {"jsonrpc", "2.0"},
                            {"id", reqId},
                            {"result", {{"status", "ok"}, {"provider", "cpu"}, {"capability_score", 1200}}}
                        };
                        std::string respStr = resp.dump() + "\n";
                        ssize_t w = ::write(fdCpu, respStr.data(), respStr.size());
                        (void)w;
                    }
                }
            }
        });

        std::atomic<bool> gpuRunning{true};
        std::thread gpuThread([fdGpu, &gpuRunning]() {
            std::string buffer;
            char buf[1024];
            while (gpuRunning.load()) {
                fd_set rfds;
                FD_ZERO(&rfds);
                FD_SET(fdGpu, &rfds);
                struct timeval tv{0, 20000};
                int ret = ::select(fdGpu + 1, &rfds, nullptr, nullptr, &tv);
                if (ret <= 0) continue;
                ssize_t n = ::read(fdGpu, buf, sizeof(buf));
                if (n <= 0) break;
                buffer.append(buf, n);
                size_t pos;
                while ((pos = buffer.find('\n')) != std::string::npos) {
                    std::string line = buffer.substr(0, pos);
                    buffer.erase(0, pos + 1);
                    if (line.empty()) continue;
                    auto j = nlohmann::json::parse(line, nullptr, false);
                    if (j.is_discarded()) continue;
                    if (j.value("method", "") == "tools/call") {
                        auto reqId = j["id"];
                        nlohmann::json resp = {
                            {"jsonrpc", "2.0"},
                            {"id", reqId},
                            {"result", {{"status", "ok"}, {"provider", "gpu"}, {"capability_score", 1089480}}}
                        };
                        std::string respStr = resp.dump() + "\n";
                        ssize_t w = ::write(fdGpu, respStr.data(), respStr.size());
                        (void)w;
                    }
                }
            }
        });

        // Register CPU client first
        nlohmann::json regCpu = {
            {"jsonrpc", "2.0"},
            {"id", 1},
            {"method", "gateway/register"},
            {"params", {
                {"subsystem", "eda"},
                {"capabilities", {{"capability_score", 1200}}},
                {"tools", {
                    {
                        {"name", "eda_calc_pcb_placement"},
                        {"description", "Placement"},
                        {"inputSchema", {{"type", "object"}}}
                    }
                }}
            }}
        };
        std::string regCpuStr = regCpu.dump() + "\n";
        assert(::write(fdCpu, regCpuStr.data(), regCpuStr.size()) == (ssize_t)regCpuStr.size());

        // Register GPU client second
        nlohmann::json regGpu = {
            {"jsonrpc", "2.0"},
            {"id", 2},
            {"method", "gateway/register"},
            {"params", {
                {"subsystem", "eda"},
                {"capabilities", {{"capability_score", 1089480}}},
                {"tools", {
                    {
                        {"name", "eda_calc_pcb_placement"},
                        {"description", "Placement"},
                        {"inputSchema", {{"type", "object"}}}
                    }
                }}
            }}
        };
        std::string regGpuStr = regGpu.dump() + "\n";
        assert(::write(fdGpu, regGpuStr.data(), regGpuStr.size()) == (ssize_t)regGpuStr.size());

        std::this_thread::sleep_for(std::chrono::milliseconds(150));

        DynamicTool bestTool;
        std::string bestRemoteAddr;
        nlohmann::json bestCaps;
        assert(gateway.getBestToolProvider("eda_calc_pcb_placement", bestTool, bestRemoteAddr, &bestCaps));
        assert(bestTool.capabilityScore == 1089480);
        assert(bestCaps.value("capability_score", 0) == 1089480);

        // Call tool -> must route to GPU client!
        nlohmann::json res;
        std::string err;
        assert(gateway.callTool("eda_calc_pcb_placement", nlohmann::json::object(), res, err, 3000));
        assert(res.value("provider", "") == "gpu");
        assert(res.value("capability_score", 0) == 1089480);

        // Disconnect GPU client socket
        gpuRunning.store(false);
        ::close(fdGpu);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        // Call tool again -> must automatically fail over to CPU client!
        res.clear();
        err.clear();
        assert(gateway.callTool("eda_calc_pcb_placement", nlohmann::json::object(), res, err, 3000));
        assert(res.value("provider", "") == "cpu");
        assert(res.value("capability_score", 0) == 1200);

        // Cleanup
        cpuRunning.store(false);
        ::close(fdCpu);
        if (cpuThread.joinable()) cpuThread.join();
        if (gpuThread.joinable()) gpuThread.join();
        gateway.stop();
        std::cout << "  [PASS] 4b. End-to-end capability routing and dynamic CPU fallback on GPU disconnect verified." << std::endl;
    }
}

static void testOctibotMultiHostRouting() {
    std::cout << "[TEST] 5. Multi-host octibot_* bot_handle routing, fallback, and fleet status merge..." << std::endl;

    const int testPort = 29888;
    DynamicToolRegistry registry;
    TcpGateway gateway(registry);
    assert(gateway.start("127.0.0.1", testPort));

    auto connectClient = [testPort]() -> int {
        int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        assert(fd >= 0);
        struct sockaddr_in saddr;
        std::memset(&saddr, 0, sizeof(saddr));
        saddr.sin_family = AF_INET;
        saddr.sin_port = htons(testPort);
        ::inet_pton(AF_INET, "127.0.0.1", &saddr.sin_addr);
        bool ok = false;
        for (int i = 0; i < 20; ++i) {
            if (::connect(fd, (struct sockaddr*)&saddr, sizeof(saddr)) == 0) {
                ok = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        assert(ok);
        return fd;
    };

    struct MockOctiHost {
        std::string hostLabel;
        std::string shortName;
        std::vector<std::string> bots;
        int fd = -1;
        std::atomic<bool> running{true};
        std::atomic<int> callCount{0};
        std::thread worker{};

        MockOctiHost(const std::string& h, const std::string& s, const std::vector<std::string>& b)
            : hostLabel(h), shortName(s), bots(b) {}
    };

    auto startMockHost = [&](MockOctiHost& host, int regId) {
        host.fd = connectClient();
        int fd = host.fd;
        host.worker = std::thread([fd, &host]() {
            std::string buffer;
            char buf[2048];
            while (host.running.load()) {
                fd_set rfds;
                FD_ZERO(&rfds);
                FD_SET(fd, &rfds);
                struct timeval tv{0, 20000};
                int ret = ::select(fd + 1, &rfds, nullptr, nullptr, &tv);
                if (ret <= 0) continue;
                ssize_t n = ::read(fd, buf, sizeof(buf));
                if (n <= 0) break;
                buffer.append(buf, n);
                size_t pos;
                while ((pos = buffer.find('\n')) != std::string::npos) {
                    std::string line = buffer.substr(0, pos);
                    buffer.erase(0, pos + 1);
                    if (line.empty()) continue;
                    auto j = nlohmann::json::parse(line, nullptr, false);
                    if (j.is_discarded()) continue;
                    if (j.value("method", "") != "tools/call") continue;

                    host.callCount.fetch_add(1);
                    auto reqId = j["id"];
                    std::string toolName = j["params"].value("name", "");
                    nlohmann::json args = j["params"].value("arguments", nlohmann::json::object());
                    std::string bh = args.value("bot_handle", "");
                    while (!bh.empty() && (bh.front() == ' ' || bh.front() == '@')) bh.erase(bh.begin());
                    while (!bh.empty() && bh.back() == ' ') bh.pop_back();

                    nlohmann::json payload;
                    bool isError = false;

                    if (toolName == "octibot_get_status" && (bh == "all" || bh == "*")) {
                        nlohmann::json botArr = nlohmann::json::array();
                        for (const auto& b : host.bots) {
                            botArr.push_back({
                                {"handle", b},
                                {"ok", true},
                                {"running", true},
                                {"host", host.hostLabel}
                            });
                        }
                        payload = {
                            {"ok", true},
                            {"bots", botArr},
                            {"in_process_bots", botArr}
                        };
                    } else if (bh.empty()) {
                        nlohmann::json botArr = nlohmann::json::array();
                        for (const auto& b : host.bots) {
                            botArr.push_back({{"handle", b}, {"ok", true}, {"running", true}});
                        }
                        payload = {
                            {"ok", true},
                            {"handle", host.shortName},
                            {"host", host.hostLabel},
                            {"in_process_bots", botArr}
                        };
                    } else {
                        std::string matchedBot;
                        for (const auto& b : host.bots) {
                            if (b == bh || (b.size() > bh.size() &&
                                b.compare(b.size() - bh.size(), bh.size(), bh) == 0 &&
                                b[b.size() - bh.size() - 1] == '-')) {
                                matchedBot = b;
                                break;
                            }
                        }
                        if (matchedBot.empty()) {
                            isError = true;
                            payload = {
                                {"ok", false},
                                {"error", "Bot @" + bh + " is not active in this process"}
                            };
                        } else {
                            payload = {
                                {"ok", true},
                                {"handle", matchedBot},
                                {"host", host.hostLabel},
                                {"tool", toolName}
                            };
                        }
                    }

                    nlohmann::json resp = {
                        {"jsonrpc", "2.0"},
                        {"id", reqId},
                        {"result", {
                            {"content", nlohmann::json::array({
                                {{"type", "text"}, {"text", payload.dump()}}
                            })},
                            {"isError", isError}
                        }}
                    };
                    std::string respStr = resp.dump() + "\n";
                    ssize_t w = ::write(fd, respStr.data(), respStr.size());
                    (void)w;
                }
            }
        });

        nlohmann::json reg = {
            {"jsonrpc", "2.0"},
            {"id", regId},
            {"method", "gateway/register"},
            {"params", {
                {"subsystem", "octibot"},
                {"display_name", "OCTI Robot (" + host.shortName + ")"},
                {"short_name", host.shortName},
                {"web_port", 18880 + regId},
                {"priority", 35},
                {"tools", {
                    {{"name", "octibot_get_status"}, {"description", "status"}, {"inputSchema", {{"type", "object"}}}},
                    {{"name", "octibot_get_lobby"}, {"description", "lobby"}, {"inputSchema", {{"type", "object"}}}},
                    {{"name", "octibot_analyze_position"}, {"description", "analyze"}, {"inputSchema", {{"type", "object"}}}}
                }}
            }}
        };
        std::string regStr = reg.dump() + "\n";
        assert(::write(fd, regStr.data(), regStr.size()) == (ssize_t)regStr.size());
    };

    MockOctiHost marlin{"marlin", "octibot-helper", {"octibot-helper", "octibot-cc-ab1", "octibot-cc-resnet1"}};
    MockOctiHost n1Pro{"n1-655-pro", "octibot-cc-resnet3", {"octibot-cc-resnet3", "octibot-cc-xfm3"}};
    MockOctiHost n1Devkit{"n1-655-devkit", "octibot-cc-resnet4", {"octibot-cc-resnet4", "octibot-cc-xfm4"}};

    // Register marlin first, then n1Pro, then n1Devkit so n1Devkit has highest clientId
    startMockHost(marlin, 1);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    startMockHost(n1Pro, 2);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    startMockHost(n1Devkit, 3);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));

    auto parseMcpText = [](const nlohmann::json& res) -> nlohmann::json {
        assert(res.is_object() && res.contains("content") && res["content"].is_array() && !res["content"].empty());
        return nlohmann::json::parse(res["content"][0]["text"].get<std::string>());
    };

    // 5a. Default / omitted bot_handle must prefer octibot-helper (marlin), never hijacked by newer N1-655 clients
    {
        nlohmann::json res;
        std::string err;
        assert(gateway.callTool("octibot_get_status", nlohmann::json::object(), res, err, 3000));
        auto payload = parseMcpText(res);
        assert(payload.value("host", "") == "marlin");
        assert(payload.value("handle", "") == "octibot-helper");
        assert(n1Pro.callCount.load() == 0);
        assert(n1Devkit.callCount.load() == 0);
        std::cout << "  [PASS] 5a. Omitted bot_handle deterministically routes to octibot-helper." << std::endl;
    }

    // 5b. Targeted bot_handle matching shortName (exact & suffix) routes directly on first attempt
    {
        nlohmann::json res;
        std::string err;
        int marlinBefore = marlin.callCount.load();
        assert(gateway.callTool("octibot_get_status", {{"bot_handle", "@octibot-cc-resnet3"}}, res, err, 3000));
        auto payload = parseMcpText(res);
        assert(payload.value("ok", false) == true);
        assert(payload.value("host", "") == "n1-655-pro");
        assert(payload.value("handle", "") == "octibot-cc-resnet3");
        assert(marlin.callCount.load() == marlinBefore);

        res.clear();
        assert(gateway.callTool("octibot_analyze_position", {{"bot_handle", "resnet4"}}, res, err, 3000));
        payload = parseMcpText(res);
        assert(payload.value("ok", false) == true);
        assert(payload.value("host", "") == "n1-655-devkit");
        assert(payload.value("handle", "") == "octibot-cc-resnet4");
        assert(marlin.callCount.load() == marlinBefore);
        std::cout << "  [PASS] 5b. Targeted bot_handle (exact & suffix) reorders candidates and hits matching host first." << std::endl;
    }

    // 5c. Secondary in-process bot (octibot-cc-xfm3 / xfm4) continues past "is not active in this process"
    {
        nlohmann::json res;
        std::string err;
        assert(gateway.callTool("octibot_get_status", {{"bot_handle", "octibot-cc-xfm3"}}, res, err, 3000));
        auto payload = parseMcpText(res);
        assert(payload.value("ok", false) == true);
        assert(payload.value("host", "") == "n1-655-pro");
        assert(payload.value("handle", "") == "octibot-cc-xfm3");

        res.clear();
        assert(gateway.callTool("octibot_analyze_position", {{"bot_handle", "@xfm4"}}, res, err, 3000));
        payload = parseMcpText(res);
        assert(payload.value("ok", false) == true);
        assert(payload.value("host", "") == "n1-655-devkit");
        assert(payload.value("handle", "") == "octibot-cc-xfm4");
        std::cout << "  [PASS] 5c. Secondary in-process bot falls through 'not active in this process' to owning host." << std::endl;
    }

    // 5d. Fleet-wide status (bot_handle="all" and "*") merges and deduplicates all hosts
    {
        nlohmann::json res;
        std::string err;
        assert(gateway.callTool("octibot_get_status", {{"bot_handle", "all"}}, res, err, 3000));
        auto payload = parseMcpText(res);
        assert(payload.value("ok", false) == true);
        assert(payload.contains("in_process_bots") && payload["in_process_bots"].is_array());
        assert(payload["in_process_bots"].size() == 7);
        assert(payload.contains("bots") && payload["bots"].is_array());
        assert(payload["bots"].size() == 7);
        std::cout << "  [PASS] 5d. Fleet-wide octibot_get_status(bot_handle='all') merged 7 bots across 3 hosts." << std::endl;
    }

    for (auto* h : {&marlin, &n1Pro, &n1Devkit}) {
        h->running.store(false);
        ::close(h->fd);
        if (h->worker.joinable()) h->worker.join();
    }
    gateway.stop();
}

int main() {
    std::cout << "========================================" << std::endl;
    std::cout << "Running aimon TcpGateway Timeout Tests" << std::endl;
    std::cout << "========================================" << std::endl;

    testTimeoutCalculation();
    testTcpGatewayTimeoutExecution();
    testMonitorDeduplicationUnregisterAndTtl();
    testCapabilityRankedMultiClientRouting();
    testOctibotMultiHostRouting();

    std::cout << "\nALL VERIFICATION TESTS PASSED SUCCESSFULLY." << std::endl;
    return 0;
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
