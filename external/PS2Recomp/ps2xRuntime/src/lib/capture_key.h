#pragma once
// DW5XL-DEBUG: captures started with a key. PS2X_GS_RECORD_FROM=key and/or PS2X_VIF1_CAPTURE_FROM=key make those
// recorders wait for F11 (runtime/hotkeys.h) instead of a tick number; the window then covers the next
// PS2X_CAPTURE_TICKS fields (default 10), unless their own *_TO variable says otherwise. One capture per run.
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace ps2x::capture_key
{
    inline bool requested(const char *fromVariable)
    {
        const char *value = std::getenv(fromVariable);
        return value && std::strcmp(value, "key") == 0;
    }
    inline bool anyRequested() { return requested("PS2X_GS_RECORD_FROM") || requested("PS2X_VIF1_CAPTURE_FROM"); }
    inline std::atomic<uint64_t> &startTick()
    {
        static std::atomic<uint64_t> tick{UINT64_MAX}; // UINT64_MAX: key not pressed yet
        return tick;
    }
    inline uint64_t length()
    {
        const char *value = std::getenv("PS2X_CAPTURE_TICKS");
        const uint64_t n = (value && *value) ? std::strtoull(value, nullptr, 0) : 10u;
        return n ? n : 10u;
    }
    // The key: the capture starts with the next field. false if it was already started.
    inline bool start(uint64_t currentTick)
    {
        uint64_t expected = UINT64_MAX;
        return startTick().compare_exchange_strong(expected, currentTick + 1u);
    }
} // namespace ps2x::capture_key
