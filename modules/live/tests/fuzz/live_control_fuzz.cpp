// What the other end of a 1:1 call sends on its control channel (LivePairLegs' first message and OnControl):
// DecodeLiveControl — hello, its answer, bye, repair, note — through common::TryParseObject. Each message read is written
// and read again as the same, and a repair names what one may name.

#include "live/LiveControlCodec.h"
#include "live/testing/FuzzChecks.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>

using namespace pp::live;

namespace {

std::string Written(const LiveControl& control) {
  switch (control.type) {
    case LiveControlType::Hello:
      return EncodeLiveHello(control.session_id, control.media_epoch, control.sender_offerer);
    case LiveControlType::HelloAck:
      return EncodeLiveHelloAck(control.ok, control.error.c_str());
    case LiveControlType::Bye:
      return EncodeLiveBye();
    case LiveControlType::Repair:
      return EncodeLiveRepair(control.data_channel, control.seqs);
    case LiveControlType::Note:
      return EncodeLiveNote(control.sealed);
    case LiveControlType::Unknown:
      break;
  }
  return "{}";
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  const std::string json(reinterpret_cast<const char*>(data), size);
  if (const auto control = DecodeLiveControl(json)) {
    if (control->data_channel > 15 || control->seqs.size() > kLiveRepairMaxSeqs ||
        std::ranges::count(control->seqs, 0U) > 0) {
      std::abort();
    }
  }
  live_testing::CheckReadsBack(
      json, DecodeLiveControl, [](const LiveControl& read) -> pp::Roe<std::string> { return Written(read); },
      [](const LiveControl& read, const LiveControl& again) { return Written(read) == Written(again); });
  return 0;
}
