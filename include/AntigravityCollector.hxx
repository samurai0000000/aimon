/*
 * AntigravityCollector.hxx
 *
 * Copyright (C) 2026, Charles Chiou
 */

#ifndef AIMON_ANTIGRAVITY_COLLECTOR_HXX
#define AIMON_ANTIGRAVITY_COLLECTOR_HXX

#include <string>
#include <vector>
#include <map>
#include <cstdint>
#include "Models.hxx"
#include "ConfigManager.hxx"

namespace aimon {

class AntigravityCollector {
public:
    explicit AntigravityCollector(const AntigravityConfig& config);

    AntigravityStatus fetchStatus();

    bool discoverProcess(int& outPort, std::string& outCsrf);
    bool hasCandidateProcess() const;
    void syncTranscriptTelemetry();

private:
    std::vector<int> findCandidateListeningPorts(pid_t pid);
    bool probePort(int port, const std::string& csrfToken);
    bool triggerSidecarRegistration();

    AntigravityConfig _config;
    pid_t _cachedPid = 0;
    int _cachedPort = 0;
    std::string _cachedCsrf;
    bool _envEndpointDead = false;
    int64_t _lastSidecarTouchMs = 0;
    std::map<std::string, int64_t> _transcriptOffsets;
    time_t _lastTranscriptScan = 0;
};

} // namespace aimon

#endif // AIMON_ANTIGRAVITY_COLLECTOR_HXX

/*
 * Local variables:
 * mode: C++
 * c-file-style: "BSD"
 * c-basic-offset: 4
 * tab-width: 4
 * indent-tabs-mode: nil
 * End:
 */
