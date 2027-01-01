#pragma once

#include "amp/link/PeerId.h"

#include <string>
#include "live/types/Names.h"

namespace pp::live {

/** `multiaddr` is set and names no other peer than the relay `peer_id`: one that does says nothing of where it is. */
inline bool IsAddressOfRelay(const std::string& multiaddr, const std::string& peer_id) {
  const std::string named = amp::PeerIdFromMultiaddr(multiaddr);
  return !multiaddr.empty() && (named.empty() || named == peer_id);
}

} // namespace pp::live
