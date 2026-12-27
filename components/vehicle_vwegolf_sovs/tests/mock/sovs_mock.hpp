// sovs_mock.hpp: what the SOVS layer needs on top of upstream's mock_ovms.hpp
// (force-included right after it).
#pragma once

#include <string>
#include <vector>

// Events the layer signalled, in order (Car registers for them, see test_util.hpp).
extern std::vector<std::string> g_events;

// Locks are no-ops in the single-threaded host tests.
struct OvmsRecMutex {};
struct OvmsRecMutexLock { explicit OvmsRecMutexLock(OvmsRecMutex*) {} ~OvmsRecMutexLock() {} };
