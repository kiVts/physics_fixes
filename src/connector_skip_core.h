#pragma once
// Connector pass skip ([client] skip_connector_pass, connector_log.cpp): the decision alone, for its test.
#include <cstdint>

namespace connector_skip {

inline bool decide(int mode, int is_host, uint64_t now_ms, uint64_t period_ms)
{
    if (mode <= 0 || is_host != 0) return false;
    if (mode == 1) return true;
    return period_ms && (now_ms / period_ms) % 2 == 0;
}

} // namespace connector_skip
