// A time stamp that can be kept in a variable where 0 means "not set".
#pragma once
#include <cstdint>

namespace st {

// Until 3.1.40 this was written `millis() | 1`. On an even millisecond that is one millisecond in the FUTURE,
// and the very next `millis() - stamp` (unsigned) came out as four billion: "longer ago than any limit".
// So, half the time, a two-minute or three-minute wait was over the instant it began:
//   - "CoreScope unreachable" came up the moment the live feed blinked, not after two minutes without it
//     (and each time it came back, My Nodes asked for every saved node again);
//   - "tiles waited 3 min for memory" was printed, and a CoreScope connection closed, at the first shortage.
// This stamp is never in the future: it is `now`, or one millisecond in the past when now is 0.
inline uint32_t stamp(uint32_t now) { return now ? now : 0xFFFFFFFFu; }

}  // namespace st
