// What anyone in a session sends on its data channel for live's signals (LiveInBand::OnMessage), before a signature is
// checked: DecodeLiveSignal and DecodeLiveIdentityKey. The input is the message without its long constant-size end (the
// signature, the key), which is put on here. What is read is written again as the same bytes.

#include "live/LiveSignalCodec.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <vector>

using namespace pp::live;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  const std::span<const uint8_t> input(data, size);
  (void)IsLiveIdentityKeyMessage(input);
  (void)DecodeLiveSignal(input);
  (void)DecodeLiveIdentityKey(input);

  std::vector<uint8_t> message(input.begin(), input.end());
  message.resize(size + kLiveSignalSignatureBytes, 0x5A);
  if (const auto read = DecodeLiveSignal(message)) {
    const auto written = EncodeLiveSignalUnsigned(read->signal);
    if (!written || !std::ranges::equal(*written, input) || read->signature.size() != kLiveSignalSignatureBytes) {
      std::abort();
    }
  }
  message.resize(size + kLiveIdentityKeyBytes);
  if (const auto key = DecodeLiveIdentityKey(message)) {
    const auto written = EncodeLiveIdentityKey(*key);
    if (!written || *written != message) {
      std::abort();
    }
  }
  return 0;
}
