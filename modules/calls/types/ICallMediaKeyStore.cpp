#include "calls/types/ICallMediaKeyStore.h"

#include "core/crypto/CryptoConstants.h"
#include "core/crypto/CryptoUtil.h"

#include <sodium.h>
#include "calls/types/Names.h"

namespace pp::calls {

// A call media key's logic: calls', over any store.

Roe<void> ICallMediaKeyStore::KeepOnly(const std::vector<std::string>& /*call_ids*/) {
  return {};
}

Roe<ByteVector> ICallMediaKeyStore::GenerateEpochKey() const {
  EnsureSodiumInit();
  ByteVector key(32);
  randombytes_buf(key.data(), key.size());
  return key;
}

} // namespace pp::calls
