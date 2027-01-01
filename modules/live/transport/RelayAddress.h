#pragma once

#include "amp/link/AdpMultiaddr.h"
#include "mesh/host/MeshPorts.h"

#include <string>
#include "live/types/Names.h"

namespace pp::live {

/**
 * `multiaddr` says where the relay `peer_id` is: it is a whole address as the dial registry reads one (a host, a UDP
 * port, ADP's wire and a PeerId, nothing else) and names that relay.
 */
inline bool IsAddressOfRelay(const std::string& multiaddr, const std::string& peer_id) {
  return mesh::PeerIdFromAdpMultiaddr(multiaddr) == peer_id;
}

/** `multiaddr` is a whole address with an IP as its host, by what it parses to. */
inline bool IsIpAddress(const std::string& multiaddr) {
  const auto parsed = amp::ParseAdpMultiaddr(multiaddr);
  return parsed && !parsed->IsHostname();
}

} // namespace pp::live
