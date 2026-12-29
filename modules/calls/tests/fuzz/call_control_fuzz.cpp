// A message of a call's control from anyone who may send this device one: its detail as CallControlCodec reads it for its
// type, through common::TryParseObject. An input is the type as the wire says it, a line break and the detail; the type
// "note" is an answer that came on the call's direct path (DecodeLegAccept). What is read is written and read again as the
// same.

#include "calls/CallControlCodec.h"
#include "live/testing/FuzzChecks.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

using namespace pp::calls;
using Codec = CallControlCodec;

namespace {

template <typename Detail>
void Check(const std::string& json, pp::Roe<Detail> (*read)(const std::string&),
           pp::Roe<std::string> (*write)(const Detail&)) {
  pp::live::live_testing::CheckReadsBack(json, read, write, [write](const Detail& found, const Detail& again) {
    return write(found).value() == write(again).value();
  });
}

void CheckDetail(const CallControlType type, const std::string& json) {
  switch (type) {
    case CallControlType::CallInvite:
      return Check(json, &Codec::DecodeInvite, &Codec::EncodeInvite);
    case CallControlType::CallAccept:
      return Check(json, &Codec::DecodeAccept, &Codec::EncodeAccept);
    case CallControlType::CallDecline:
      return Check(json, &Codec::DecodeDecline, &Codec::EncodeDecline);
    case CallControlType::CallLeave:
      return Check(json, &Codec::DecodeLeave, &Codec::EncodeLeave);
    case CallControlType::CallRoster:
      return Check(json, &Codec::DecodeRoster, &Codec::EncodeRoster);
    case CallControlType::CallMediaKey:
      return Check(json, &Codec::DecodeMediaKey, &Codec::EncodeMediaKey);
    case CallControlType::CallEnded:
      return Check(json, &Codec::DecodeEnded, &Codec::EncodeEnded);
    case CallControlType::CallSummary:
      return Check(json, &Codec::DecodeSummary, &Codec::EncodeSummary);
    case CallControlType::CallSfuAttach:
      return Check(json, &Codec::DecodeSfuAttach, &Codec::EncodeSfuAttach);
    case CallControlType::CallSfuAttachFailed:
      return Check(json, &Codec::DecodeSfuAttachFailed, &Codec::EncodeSfuAttachFailed);
    case CallControlType::CallHopRefuse:
      return Check(json, &Codec::DecodeHopRefuse, &Codec::EncodeHopRefuse);
    case CallControlType::CallVideoRefresh:
      return Check(json, &Codec::DecodeVideoRefresh, &Codec::EncodeVideoRefresh);
    case CallControlType::CallCircuitR1:
      return Check(json, &Codec::DecodeCircuitR1, &Codec::EncodeCircuitR1);
    case CallControlType::CallPunchOffer:
    case CallControlType::CallPunchAnswer:
      return Check(json, &Codec::DecodePunch, &Codec::EncodePunch);
    case CallControlType::CallCapsUpdate:
      return Check(json, &Codec::DecodeCapsUpdate, &Codec::EncodeCapsUpdate);
    case CallControlType::CallJoinRequest:
      return Check(json, &Codec::DecodeJoinRequest, &Codec::EncodeJoinRequest);
    case CallControlType::CallAnsweredElsewhere:
      return pp::live::live_testing::CheckReadsBack(
          json, &Codec::DecodeAnsweredElsewhere, [](const std::pair<std::string, bool>& answered) {
            return Codec::EncodeAnsweredElsewhere(answered.first, answered.second);
          });
    case CallControlType::CallConnectGiveUp:
      return Check(json, &Codec::DecodeConnectGiveUp, &Codec::EncodeConnectGiveUp);
    case CallControlType::CallRemove:
      return Check(json, &Codec::DecodeRemove, &Codec::EncodeRemove);
    case CallControlType::CallGroupRelay:
      return Check(json, &Codec::DecodeGroupRelay, &Codec::EncodeGroupRelay);
  }
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  const std::string input(reinterpret_cast<const char*>(data), size);
  const size_t end = input.find('\n');
  const std::string kind = input.substr(0, end);
  const std::string detail = end == std::string::npos ? std::string() : input.substr(end + 1);
  if (kind == "note") {
    const auto accept = Codec::DecodeLegAccept(std::vector<uint8_t>(detail.begin(), detail.end()));
    if (accept && Codec::DecodeLegAccept(Codec::EncodeLegAccept(*accept)) != accept) {
      std::abort();
    }
    return 0;
  }
  if (const auto type = CallControlTypeFromWire(kind)) {
    CheckDetail(*type, detail);
  }
  return 0;
}
