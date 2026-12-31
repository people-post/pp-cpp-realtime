#pragma once

#include "live/hub/LiveRelayCaps.h"

#include <string>
#include <string_view>
#include <vector>
#include "calls/types/Names.h"

namespace pp::calls {

/**
 * Fill call-control listen fields from local Amp advertise (invite/accept).
 * mDNS is optional — non-empty local_mas alone must dial the peer (V038 D3).
 */
inline void FillCallListenFields(const std::vector<std::string>& local_mas, std::string& libp2p_peer_id,
                                 std::vector<std::string>& listen_multiaddrs) {
  listen_multiaddrs = local_mas;
  if (libp2p_peer_id.empty()) {
    const auto ids = PeerIdsFromListenMultiaddrs(local_mas);
    if (!ids.empty()) {
      libp2p_peer_id = ids.front();
    }
  }
}

/**
 * `multiaddrs` as `peer_id` may give them: its own (`…/p2p/<peer_id>`) and those that name no PeerId. One that names
 * another device anywhere in it, in any of its `/p2p/` components, is left out: a peer speaks for its own addresses
 * only, and a way through another device is not one.
 */
inline std::vector<std::string> AddressesOfDevice(std::vector<std::string> multiaddrs, const std::string& peer_id) {
  constexpr std::string_view kNames = "/p2p/";
  std::erase_if(multiaddrs, [&](const std::string& multiaddr) {
    const std::string_view text = multiaddr;
    for (size_t at = text.find(kNames); at != std::string_view::npos; at = text.find(kNames, at + 1)) {
      const std::string_view rest = text.substr(at + kNames.size());
      if (rest.substr(0, rest.find('/')) != peer_id) {
        return true;
      }
    }
    return false;
  });
  return multiaddrs;
}

/**
 * True when invite/accept listen MAs are enough to attempt dial without mDNS peerstore.
 * Empty → caller must rely on other discovery (mDNS / punch / circuit).
 */
inline bool InviteListenAddrsSufficientForDirectDial(const std::vector<std::string>& listen_multiaddrs) {
  return !listen_multiaddrs.empty() && !PeerIdsFromListenMultiaddrs(listen_multiaddrs).empty();
}

} // namespace pp::calls
