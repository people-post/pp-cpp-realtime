#pragma once

#include "core/crypto/CryptoTypes.h"

#include "common/Error.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>
#include "calls/types/Names.h"

namespace pp::calls {

/**
 * Where a device keeps its call media keys, one per call and media epoch (V011): the port is the slots; a fresh key is
 * calls', on top. The key travels to a peer inside the control-lane copy sealed for its device. The app's storage keeps
 * them (encrypted at rest); tests use an in-memory one.
 */
class ICallMediaKeyStore {
public:
  virtual ~ICallMediaKeyStore() = default;

  /** Persist plaintext key bytes for (call_id, epoch); returns the opaque media_key_id. */
  virtual Roe<std::string> PutEpochKey(const std::string& call_id, uint32_t media_epoch,
                                       const ByteVector& key_bytes) = 0;
  virtual Roe<std::optional<ByteVector>> LoadEpochKey(const std::string& call_id, uint32_t media_epoch) const = 0;

  /**
   * Removes the keys of every call but `call_ids`' (empty: of every call), in one step. Calls asks for it when a call
   * has ended. A store that does not say keeps them.
   */
  virtual Roe<void> KeepOnly(const std::vector<std::string>& call_ids);

  /** A fresh random epoch key. */
  Roe<ByteVector> GenerateEpochKey() const;
};

} // namespace pp::calls
