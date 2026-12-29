// A message on a session's data channel, opened (LiveDataPlane): DecodeLiveDataPayload, its lifetime and its bytes. What is
// read is written again as the same bytes.

#include "live/LiveDataTrack.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>

using namespace pp::live;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  const std::span<const uint8_t> input(data, size);
  if (const auto payload = DecodeLiveDataPayload(input)) {
    if (payload->message.size() > kLiveDataMaxMessageBytes ||
        !std::ranges::equal(EncodeLiveDataPayload(payload->lifetime_ms, payload->message), input)) {
      std::abort();
    }
  }
  return 0;
}
