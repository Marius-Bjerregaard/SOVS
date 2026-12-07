// sovs_mock.hpp: what the SOVS layer needs on top of upstream's mock_ovms.hpp
// (force-included right after it).
#pragma once

#include <string>
#include <vector>

struct OvmsEvents {
    std::vector<std::string> log;
    void SignalEvent(const std::string& event, void*) { log.push_back(event); }
};
extern OvmsEvents MyEvents;

// Locks are no-ops in the single-threaded host tests.
struct OvmsRecMutex {};
struct OvmsRecMutexLock { explicit OvmsRecMutexLock(OvmsRecMutex*) {} ~OvmsRecMutexLock() {} };
