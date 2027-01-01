#pragma once

#include "live/hub/LiveHopPlan.h"
#include "core/people/IContactBook.h"
#include "mesh/types/MeshHopTypes.h"
#include "live/hub/LiveHopRelayDeps.h"

#include <optional>
#include <set>
#include <string>
#include <vector>
#include "live/types/Names.h"

namespace pp::live {

/**
 * The media hops this device could use, ranked (contacts ∪ directory ∪ DHT ∪ seeds, escalating, V030
 * media_relay ads, dialable), and what the ranking needs about the call's peers: the hop scope their
 * listen addrs imply (V035) and whether one is LAN-confirmed. Reads the topology's relay deps
 * (non-owning; rebound on SetMediaRelayDeps). Calls owner.
 *
 * A contact's row says who may be a relay and where it ranks, never where it is: that is the address the dial registry
 * holds for its PeerId at the ranking, else the one of the directory, DHT or seed entry that names it, else none.
 */
class LiveHopRanking {
public:
  explicit LiveHopRanking(const IContactBook& contacts) : contacts_(contacts) {}

  void SetMediaRelayDeps(const LiveHopRelayDeps* deps) { deps_ = deps; }

  /** Without the person's own nodes (V071): a member that does not own the session neither asks nor names those. */
  std::vector<mesh::MeshHopCandidate> Ranked() const;
  /**
   * What a session's owner may use, in the order a session of this scope asks them (SelectMediaHop, V035), this device
   * first when it may be; the person's own nodes in their place (PlaceOwnNodes, V071). `peers`: the session's others.
   */
  std::vector<mesh::MeshHopCandidate> RankedFor(LiveHopScope scope, bool prefer_local_as_hop,
                                                const std::string& local_advertise_ma, bool lan_confirmed,
                                                const std::vector<std::string>& peers = {}) const;
  /** `peer_id` is in the list of the nodes the person owns or is registered at (V071). */
  bool IsOwnNode(const std::string& peer_id) const;
  /** A hop we could move to now (or we host one). */
  bool HasCandidates() const;
  /** The ranked hops this device can dial now, best first, by peer id: linked, or at an address of its own for them. */
  std::vector<std::string> DialableHopIds() const;
  bool IsDialable(const mesh::MeshHopCandidate& hop) const;
  /** The durable relays (seed, directory, DHT) it ranks now. */
  std::set<std::string> DurableHopIds() const;
  /** `hop_peer_id` is linked, or this device has an address of its own for it. */
  bool CanReach(const std::string& hop_peer_id) const;
  /** `peer_id` is on this device's LAN (V035: seen there, not only by its address). */
  bool OnOurLan(const std::string& peer_id) const;
  /**
   * Where a guest dials a relay named to it at `named_ma` (V035): there, unless it is a private address nothing
   * confirms is on our LAN; then where the person set that relay on this device, or where their own records have it when
   * it is a node of theirs (V071), if that is in our own subnet. nullopt:
   * nowhere. Named without an address, the one this device knows (HopMultiaddr) is under the same rule; empty: it knows
   * none, and the relay is reached by its PeerId, as the mesh can.
   */
  std::optional<std::string> GuestHopMa(const std::string& hop_peer_id, const std::string& named_ma) const;
  /**
   * This device itself has `multiaddr` for `hop_peer_id`, in any spelling: the dial book, a listing, a seed, a relay the
   * person set or a record of a node of theirs says so. Else it is the word of whoever stated it.
   */
  bool HoldsAddress(const std::string& hop_peer_id, const std::string& multiaddr) const;
  /**
   * The address the dial registry holds for `peer_id` as its own, never one booked behind on another's word; empty:
   * none. Live's one read of it for an address of ours.
   */
  std::string HeldAddress(const std::string& peer_id) const;
  /** A dialable multiaddr for `hop_peer_id` (ranked candidates, then the dial registry); empty if none. */
  std::string HopMultiaddr(const std::string& hop_peer_id) const;

  /** Our advertised listen addrs (live, else configured, else the listen addr). */
  std::vector<std::string> LocalAdvertiseMas() const;
  /** The first of them, with `/p2p/<local_peer_id>` when it lacks one. */
  std::string LocalAdvertiseMa(const std::string& local_peer_id) const;
  /** The relays for a group with `peers`, in the order its owner uses (V035, V054, V071), and what the order went by. */
  struct GroupOrder {
    LiveHopScope scope = LiveHopScope::Wide;
    bool lan_confirmed = false;
    bool prefer_local = false;
    std::vector<mesh::MeshHopCandidate> hops;
  };
  GroupOrder OrderForGroup(const std::vector<std::string>& peers) const;
  /** The hop scope these remotes' listen addrs imply (unknown → Wide). */
  LiveHopScope ScopeForPeers(const std::vector<std::string>& remote_identities) const;
  /** One of these remotes (or a PeerId in its listen addrs) is LAN-confirmed. */
  bool LanConfirmedForPeers(const std::vector<std::string>& remote_identities) const;
  /** Our mesh PeerId from the relay client; empty without one. */
  std::string LocalPeerId() const;

private:
  /** The ranked hops before what was missed goes last. */
  std::vector<mesh::MeshHopCandidate> RankedByKind() const;
  std::vector<LiveOwnNode> OwnNodes() const;
  /** Under `trusted_relays_only`: the person's own, or one whose proved owner is a Friendly contact (V071). */
  bool TrustsOwnNode(const LiveOwnNode& node) const;
  /** Where this device dials a node of the person's: public, or private on a LAN that a link confirms; else empty. */
  std::string OwnNodeMa(const LiveOwnNode& node) const;
  /** The person's nodes a session's owner may use with `peers`, at most kMaxOwnNodesTried, owned ones first. */
  std::vector<mesh::MeshHopCandidate> OwnCandidates(const std::vector<std::string>& peers) const;
  /** What did not answer lately after the rest, what the mesh holds down after that; the order otherwise kept. */
  std::vector<mesh::MeshHopCandidate> MissedLast(std::vector<mesh::MeshHopCandidate> ranked) const;
  void FillDialInfo(std::vector<mesh::MeshHopCandidate>& ranked, bool published_ma_is_dialable) const;

  const IContactBook& contacts_;
  const LiveHopRelayDeps* deps_ = nullptr;
};

} // namespace pp::live
