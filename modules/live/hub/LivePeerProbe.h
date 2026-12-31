#pragma once

#include "live/hub/LivePairReachDeps.h"
#include "mesh/reach/PeerReachCoordinator.h"

#include <functional>
#include <string>
#include "live/types/Names.h"

namespace pp::live {

/**
 * Asks whether a peer's device answers at all, beside any session's paths (calls: S5e 6d — is the group's owner gone,
 * or only its relay?). A probe dials and builds a circuit at once, so a peer only a relay reaches still answers within a
 * short budget; the budget is the caller's. It is its own reach: a pair's connect, upgrade or release never touches it.
 *
 * Owner only. `done` runs once, on the reach's lane or inline (the caller posts it home); a probe still out when this
 * goes runs no `done`.
 */
class LivePeerProbe {
public:
  explicit LivePeerProbe(const LivePairReachDeps& deps);

  /**
   * Is the device `peer_key` names reachable now? A link that is up, of any kind, answers yes at once. `relay_only`: it
   * may not learn our address, so with no link up it is asked over a relay, never by a dial or a punch.
   */
  void Probe(const std::string& peer_key, bool relay_only, std::function<void(bool reached)> done);

private:
  const mesh::IDialRegistry* dial_; // the reach's
  mesh::PeerReachCoordinator reach_;
};

} // namespace pp::live
