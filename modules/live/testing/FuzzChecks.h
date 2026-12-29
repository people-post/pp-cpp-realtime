#pragma once

// What the fuzz targets share (docs/BUILD.md § Fuzz targets): the check that what a decoder reads is written and read
// again as the same.

#include "common/Error.h"
#include "live/types/Names.h"

#include <cstdlib>
#include <functional>
#include <optional>

namespace pp::live::live_testing {

/** The value a decoder found, whatever says so: a result or an optional; null when none. */
template <typename T>
const T* FoundIn(const std::optional<T>& found) {
  return found ? &*found : nullptr;
}
template <typename T>
const T* FoundIn(const Roe<T>& found) {
  return found ? &*found : nullptr;
}

/**
 * What `read` finds in `input`, `write` says as an input `read` finds the same in (`same`: ==). Ends the process when it
 * does not; `read` finding nothing is fine.
 */
template <typename Input, typename Read, typename Write, typename Same = std::equal_to<>>
void CheckReadsBack(const Input& input, const Read& read, const Write& write, const Same& same = {}) {
  const auto found = read(input);
  const auto* value = FoundIn(found);
  if (!value) {
    return;
  }
  const Roe<Input> written = write(*value);
  if (!written) {
    std::abort();
  }
  const auto found_again = read(*written);
  const auto* again = FoundIn(found_again);
  if (!again || !same(*value, *again)) {
    std::abort();
  }
}

} // namespace pp::live::live_testing
