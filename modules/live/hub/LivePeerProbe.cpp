#include "live/hub/LivePeerProbe.h"

#include "live/hub/LiveMeshValues.h"

#include <utility>
#include "live/types/Names.h"

namespace pp::live {

LivePeerProbe::LivePeerProbe(const LivePairReachDeps& deps) : dial_(deps.dial), reach_(MeshReachPorts(deps)) {}

void LivePeerProbe::Probe(const std::string& peer_key, const bool relay_only, std::function<void(bool)> done) {
  if (relay_only && dial_ && dial_->IsConnected(peer_key)) {
    done(true); // a link that is up answers, a direct one too: it tells the peer nothing new
    return;
  }
  mesh::PeerReachRequest request;
  request.keys = {peer_key};
  request.mode = mesh::PeerReachMode::Reach;
  request.exclude_direct = relay_only; // then the circuit is all there is: no dial, no punch
  request.race_circuit = true; // the circuit beside the dial from the start: the answer comes within a short budget
  (void)reach_.Ensure(std::move(request), [done = std::move(done)](mesh::PeerReachCoordinator::ReachRoe reached) {
    done(static_cast<bool>(reached));
  });
}

} // namespace pp::live
