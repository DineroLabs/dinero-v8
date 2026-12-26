#pragma once

#include <cstdint>

namespace dinero::daemon {

// Per-peer receive limit for `headers` messages.
//
// The limit is there to stop a flood of messages nobody asked for. A reply to
// a getheaders we sent is not part of such a flood: during the first download
// a nearby peer answers more than `max_per_second` requests a second, and
// counting those replies dropped two of them and handed the download to a
// slower peer (2026-12-26). One message per request sent is therefore let
// through uncounted; everything else is counted as before.
struct HeadersReceiveState {
    int64_t window_start{0};   // ms, start of the current one-second window
    uint32_t counted{0};       // messages counted in that window
    uint32_t replies_owed{0};  // getheaders sent whose reply has not arrived
};

// A peer that never answers must not save up free messages.
inline constexpr uint32_t kMaxHeaderRepliesOwed = 4;

inline void noteHeadersRequested(HeadersReceiveState& state) {
    if (state.replies_owed < kMaxHeaderRepliesOwed) ++state.replies_owed;
}

// True if the message may be processed, false if it must be dropped.
inline bool admitHeadersMessage(int64_t now_ms, uint32_t max_per_second,
                                HeadersReceiveState& state) {
    if (state.replies_owed > 0) {
        --state.replies_owed;
        return true;
    }
    if (now_ms - state.window_start > 1000) {
        state.window_start = now_ms;
        state.counted = 0;
    }
    return ++state.counted <= max_per_second;
}

}  // namespace dinero::daemon
