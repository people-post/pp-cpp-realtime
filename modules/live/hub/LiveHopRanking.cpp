#include "live/hub/LiveHopRanking.h"
#include "core/people/ContactPeerSets.h"
#include "live/hub/LiveHopPlan.h"
#include "live/hub/LiveMediaHopRank.h"
#include "mesh/host/MeshPorts.h"
#include "mesh/reach/relays/CircuitHopList.h"
#include "mesh/reach/relays/RelaySetRules.h"
#include "mesh/types/MeshHopDial.h"

#include "live/hub/LiveRelayCaps.h"
#include "live/transport/RelayAddress.h"

#include "amp/link/AdpMultiaddr.h"

#include <algorithm>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include "live/types/Names.h"

namespace pp::live {
namespace {

/** Where the first listing that names `peer_id` with an address has it. */
std::vector<std::string> ListedAddresses(const std::string& peer_id,
                                         const std::vector<mesh::MeshDirectoryNode>& directory_nodes,
                                         const std::vector<mesh::MeshDirectoryNode>& dht_nodes,
                                         const std::vector<std::string>& seeds) {
  for (const auto* nodes : {&directory_nodes, &dht_nodes}) {
    for (const mesh::MeshDirectoryNode& node : *nodes) {
      if (node.peer_id == peer_id && !node.multiaddrs.empty()) {
        return node.multiaddrs;
      }
    }
  }
  for (const std::string& seed : seeds) {
    if (mesh::PeerIdFromAdpMultiaddr(seed) == peer_id) {
      return {seed};
    }
  }
  return {};
}

/** One address, however it is written; a hostname is itself alone. */
bool SameAddress(const std::string& a, const std::string& b) {
  const auto pa = amp::ParseAdpMultiaddr(a);
  const auto pb = amp::ParseAdpMultiaddr(b);
  return pa && pb && pa->peer_id == pb->peer_id && pa->hostname == pb->hostname && pa->host_family == pb->host_family &&
         pa->endpoint == pb->endpoint;
}

} // namespace

std::string LiveHopRanking::HeldAddress(const std::string& peer_id) const {
  return deps_ && deps_->dial ? deps_->dial->HeldMultiaddr(peer_id).value_or(std::string{}) : std::string{};
}

void LiveHopRanking::FillDialInfo(std::vector<mesh::MeshHopCandidate>& ranked,
                                  const bool published_ma_is_dialable) const {
  if (!deps_->dial) {
    return;
  }
  for (mesh::MeshHopCandidate& hop : ranked) {
    if (hop.multiaddr.empty()) {
      hop.multiaddr = HeldAddress(hop.peer_id);
    }
    hop.dialable = deps_->dial->IsDialableByOwnAddress(hop.peer_id);
    if (published_ma_is_dialable) {
      hop.dialable = hop.dialable || !hop.multiaddr.empty();
    } else if (!hop.dialable && !hop.multiaddr.empty() &&
               (hop.affinity == mesh::MeshHopAffinity::OrgSeed ||
                hop.affinity == mesh::MeshHopAffinity::DirectoryNode ||
                hop.affinity == mesh::MeshHopAffinity::DhtDiscovered)) {
      // Directory / bootstrap seeds with a published MA are SoftMigrate candidates even before
      // Amp address-book learn (cross-net PreferLocal fallback).
      hop.dialable = true;
    }
  }
}

std::vector<mesh::MeshHopCandidate> LiveHopRanking::Ranked() const {
  return MissedLast(RankedByKind());
}

std::vector<mesh::MeshHopCandidate> LiveHopRanking::RankedByKind() const {
  if (!deps_) {
    return {};
  }
  std::vector<Contact> contacts;
  if (auto listed = contacts_.List()) {
    contacts = std::move(*listed);
  }
  const std::vector<mesh::MeshDirectoryNode> directory_nodes =
      deps_->list_directory_nodes ? deps_->list_directory_nodes() : std::vector<mesh::MeshDirectoryNode>{};
  const std::vector<mesh::MeshDirectoryNode> dht_nodes =
      deps_->list_dht_nodes ? deps_->list_dht_nodes() : std::vector<mesh::MeshDirectoryNode>{};
  // The directory's nodes come in above as themselves: only the configured seeds rank as org seeds.
  std::vector<std::string> org_seeds;
  std::vector<std::string> trusted_seeds;
  if (deps_->effective_seeds) {
    for (const mesh::MeshSeed& seed : deps_->effective_seeds()) {
      if (seed.origin == mesh::MeshSeedOrigin::Configured) {
        org_seeds.push_back(seed.multiaddr);
      }
      if (seed.trusted_relay) {
        trusted_seeds.push_back(seed.multiaddr);
      }
    }
  }
  const std::unordered_set<std::string> friendly =
      deps_->friendly_devices ? deps_->friendly_devices() : std::unordered_set<std::string>{};
  const bool include_seeds = !deps_->seed_dial_ok || deps_->seed_dial_ok();
  // A contact's row says who may be a relay and where it ranks, never where it is: the dial registry says that, or the
  // listing that names the relay. Before the ranking, which reads the addresses.
  mesh::ContactHopRows contact_rows = ContactHopRows(contacts);
  for (mesh::ContactHopRow& row : contact_rows) {
    if (std::string held = HeldAddress(row.first); !held.empty()) {
      row.second = {std::move(held)};
    } else {
      row.second = ListedAddresses(row.first, directory_nodes, dht_nodes,
                                   include_seeds ? org_seeds : std::vector<std::string>{});
    }
  }
  auto merged = mesh::BuildCircuitHopList(contact_rows, directory_nodes, dht_nodes, org_seeds, deps_->prefer_contacts,
                                          include_seeds);
  if (deps_->reach_held_down) {
    for (mesh::MeshHopCandidate& hop : merged) {
      hop.recently_failed = deps_->reach_held_down(hop.peer_id); // ranking drops it
    }
  }
  if (deps_->hop_load) {
    for (mesh::MeshHopCandidate& hop : merged) {
      hop.residual_capacity = ResidualCapacityForLoad(deps_->hop_load(hop.peer_id)); // full / draining: dropped
    }
  }
  auto ranked = RankMediaHopsEscalating(std::move(merged), deps_->prefer_contacts, deps_->LocalListen());
  if (const std::string self = LocalPeerId(); !self.empty()) {
    ranked = ExcludeSelfHop(std::move(ranked), self);
  }
  FillDialInfo(ranked, false);
  // V030: contacts need media_relay ads; org seeds always eligible; PreferLocal added later.
  ranked = FilterHopsByMediaRelayAds(std::move(ranked), deps_->peer_has_media_relay);
  if (deps_->list_media_relay_peers) {
    ranked = MergeAdvertisedMediaRelayHops(std::move(ranked), deps_->list_media_relay_peers(),
                                           [this](const std::string& peer_id) { return HeldAddress(peer_id); });
    FillDialInfo(ranked, true);
  }
  if (deps_->hop_load) {
    // The merge above adds every hop that advertises media_relay: one that said full or draining takes no new call.
    std::erase_if(ranked, [this](const mesh::MeshHopCandidate& hop) {
      return mesh::ServiceLoadRefusesNew(deps_->hop_load(hop.peer_id));
    });
  }
  if (deps_->trusted_relays_only) { // privacy: a relay sees both ends' addresses
    std::unordered_set<std::string> trusted = mesh::TrustedRelayPeerIds(friendly, trusted_seeds);
    for (const LiveOwnNode& node : OwnNodes()) {
      if (TrustsOwnNode(node)) {
        trusted.insert(node.peer_id);
      }
    }
    ranked = mesh::KeepTrustedRelays(std::move(ranked), trusted);
  }
  // Only group calls take a media hop: durable relays first, whatever prefer_contacts says.
  ranked = DurableRelaysFirst(std::move(ranked));
  // What this profile distrusts, a second relay of one operator, and old nodes are tried after the rest.
  const std::shared_ptr<mesh::MeshNodeReputation> reputation =
      deps_->node_reputation ? deps_->node_reputation() : nullptr;
  const mesh::RelaySetContext context =
      mesh::MakeRelaySetContext(friendly, directory_nodes, org_seeds, deps_->preferred_min_node_version,
                                reputation.get(), mesh::MeshNodeReputation::NowMs());
  return mesh::ApplyRelaySetRules(std::move(ranked), context);
}

std::vector<LiveOwnNode> LiveHopRanking::OwnNodes() const {
  return deps_ && deps_->own_nodes ? deps_->own_nodes() : std::vector<LiveOwnNode>{};
}

bool LiveHopRanking::IsOwnNode(const std::string& peer_id) const {
  const std::vector<LiveOwnNode> nodes = OwnNodes();
  return !peer_id.empty() &&
         std::any_of(nodes.begin(), nodes.end(), [&](const LiveOwnNode& node) { return node.peer_id == peer_id; });
}

bool LiveHopRanking::TrustsOwnNode(const LiveOwnNode& node) const {
  if (node.owned) {
    return true;
  }
  if (node.owner_account.empty()) {
    return false;
  }
  const auto owner = contacts_.FindByIdentity(node.owner_account);
  return owner && *owner && (*owner)->trust == TrustLevel::Friendly;
}

/**
 * `ma` serves people on any network. Neither a private one nor one of the node's own computer alone (a loopback one, say)
 * does; a name does, as far as this device knows.
 */
static bool ServesAnyNetwork(const std::string& ma) {
  const bool ip = ma.starts_with("/ip4/") || ma.starts_with("/ip6/");
  return !IsOwnComputerHopMa(ma) && !IsPrivateIp4InIp6HopMa(ma) &&
         (ip ? mesh::MultiaddrHasPublicDialHost(ma) : !ma.empty());
}

/**
 * Of the addresses this device's own records give `peer_id`, the first private one in our own subnet; "" without one.
 * It needs no link first: the word is this person's, not a call message's (V035, V071 § 3).
 */
static std::string RecordedMaInOurSubnet(const std::vector<std::string>& recorded, const std::string& peer_id,
                                         const std::vector<std::string>& local_mas) {
  const auto it = std::find_if(recorded.begin(), recorded.end(), [&](const std::string& ma) {
    return IsPrivateHopMa(ma) && mesh::PeerIdFromAdpMultiaddr(ma) == peer_id && GuestMayDialPrivateHopMa(ma, local_mas);
  });
  return it != recorded.end() ? *it : std::string{};
}

std::string LiveHopRanking::OwnNodeMa(const LiveOwnNode& node) const {
  for (const std::string& ma : node.multiaddrs) {
    if (ServesAnyNetwork(ma) && mesh::PeerIdFromAdpMultiaddr(ma) == node.peer_id) {
      return ma;
    }
  }
  return RecordedMaInOurSubnet(node.multiaddrs, node.peer_id, LocalAdvertiseMas());
}

std::vector<mesh::MeshHopCandidate> LiveHopRanking::OwnCandidates(const std::vector<std::string>& peers) const {
  std::vector<LiveOwnNode> nodes = OwnNodes();
  if (nodes.empty()) {
    return {};
  }
  std::stable_partition(nodes.begin(), nodes.end(), [](const LiveOwnNode& node) { return node.owned; });
  const std::vector<std::string> local_mas = LocalAdvertiseMas();
  bool someone_elsewhere = false;
  if (deps_->resolve_remote_listen_by_peer) {
    const auto known = deps_->resolve_remote_listen_by_peer();
    someone_elsewhere = std::any_of(peers.begin(), peers.end(), [&](const std::string& identity) {
      const auto it = known.find(identity);
      return it != known.end() && KnownOnAnotherNetwork(local_mas, it->second);
    });
  }
  const std::string self = LocalPeerId();
  std::vector<mesh::MeshHopCandidate> out;
  std::unordered_set<std::string> seen;
  for (const LiveOwnNode& node : nodes) {
    if (out.size() >= kMaxOwnNodesTried) {
      break;
    }
    if (node.peer_id.empty() || node.peer_id == self || !seen.insert(node.peer_id).second ||
        (deps_->trusted_relays_only && !TrustsOwnNode(node)) ||
        (deps_->hop_load && mesh::ServiceLoadRefusesNew(deps_->hop_load(node.peer_id)))) {
      continue;
    }
    mesh::MeshHopCandidate hop;
    hop.peer_id = node.peer_id;
    hop.affinity = mesh::MeshHopAffinity::Contact;
    hop.multiaddr = OwnNodeMa(node);
    // A node with private addresses alone serves the network it is on: only when we are there too (its address is in
    // our own subnet, or we have a link to it), and nobody is known to be elsewhere (unknown is not another network).
    // One whose every address is its own computer's serves nobody.
    if (!node.multiaddrs.empty() && std::none_of(node.multiaddrs.begin(), node.multiaddrs.end(), ServesAnyNetwork) &&
        (std::none_of(node.multiaddrs.begin(), node.multiaddrs.end(), IsPrivateHopMa) ||
         (hop.multiaddr.empty() && !OnOurLan(node.peer_id)) || someone_elsewhere)) {
      continue;
    }
    // Without an address it is reached by its PeerId, as the mesh can.
    hop.dialable = !hop.multiaddr.empty() || (deps_->dial && deps_->dial->IsDialableByOwnAddress(node.peer_id)) ||
                   deps_->circuit_reach != nullptr;
    out.push_back(std::move(hop));
  }
  return out;
}

std::vector<mesh::MeshHopCandidate> LiveHopRanking::RankedFor(const LiveHopScope scope, const bool prefer_local_as_hop,
                                                              const std::string& local_advertise_ma,
                                                              const bool lan_confirmed,
                                                              const std::vector<std::string>& peers) const {
  // The scope puts the public relays first, those this device lately missed too.
  const std::string self = LocalPeerId();
  auto ranked = SelectMediaHop(RankedByKind(), scope, self, prefer_local_as_hop, local_advertise_ma, lan_confirmed);
  const bool one_lan = scope == LiveHopScope::Link && lan_confirmed;
  return MissedLast(PlaceOwnNodes(std::move(ranked), OwnCandidates(peers), one_lan, self));
}

LiveHopRanking::GroupOrder LiveHopRanking::OrderForGroup(const std::vector<std::string>& peers) const {
  GroupOrder order;
  const std::string self = LocalPeerId();
  order.scope = ScopeForPeers(peers);
  order.lan_confirmed = LanConfirmedForPeers(peers);
  order.prefer_local = deps_ && deps_->MayHostHop() && deps_->relay && deps_->relay->IsStarted() && !self.empty();
  order.hops = RankedFor(order.scope, order.prefer_local, LocalAdvertiseMa(self), order.lan_confirmed, peers);
  return order;
}

std::vector<mesh::MeshHopCandidate> LiveHopRanking::MissedLast(std::vector<mesh::MeshHopCandidate> ranked) const {
  if (!deps_) {
    return ranked;
  }
  // Each costs a walk its whole quote timeout, so it is tried after the rest. Not dropped: it may be back, and it may be
  // the only one there is.
  auto held_down = ranked.end(); // the first of them
  if (deps_->reach_held_down) {
    held_down = std::stable_partition(ranked.begin(), ranked.end(), [this](const mesh::MeshHopCandidate& hop) {
      return !deps_->reach_held_down(hop.peer_id);
    });
  }
  if (deps_->reach_unanswered) {
    // Without a way out the mesh holds nobody down for silence, and a relay out there costs the same.
    std::stable_partition(ranked.begin(), held_down,
                          [this](const mesh::MeshHopCandidate& hop) { return !deps_->reach_unanswered(hop.peer_id); });
  }
  return ranked;
}

bool LiveHopRanking::HasCandidates() const {
  if (!deps_ || !deps_->relay || !deps_->dial) {
    return false;
  }
  if (deps_->MayHostHop() && deps_->relay->IsStarted()) {
    return true;
  }
  const auto usable = [](const std::vector<mesh::MeshHopCandidate>& hops) {
    return std::any_of(hops.begin(), hops.end(), [](const mesh::MeshHopCandidate& hop) { return hop.dialable; });
  };
  return usable(Ranked()) || usable(OwnCandidates({}));
}

std::vector<std::string> LiveHopRanking::DialableHopIds() const {
  std::vector<std::string> out;
  for (const mesh::MeshHopCandidate& hop : Ranked()) {
    if (!hop.peer_id.empty() && IsDialable(hop)) {
      out.push_back(hop.peer_id);
    }
  }
  return out;
}

std::set<std::string> LiveHopRanking::DurableHopIds() const {
  std::set<std::string> out;
  for (const mesh::MeshHopCandidate& hop : Ranked()) {
    if (IsDurableRelay(hop)) {
      out.insert(hop.peer_id);
    }
  }
  return out;
}

bool LiveHopRanking::IsDialable(const mesh::MeshHopCandidate& hop) const {
  return hop.dialable || (deps_ && deps_->dial && deps_->dial->IsDialableByOwnAddress(hop.peer_id));
}

bool LiveHopRanking::CanReach(const std::string& hop_peer_id) const {
  return deps_ && deps_->dial && !hop_peer_id.empty() &&
         (deps_->dial->IsDialableByOwnAddress(hop_peer_id) || !HopMultiaddr(hop_peer_id).empty());
}

bool LiveHopRanking::OnOurLan(const std::string& peer_id) const {
  return deps_ && deps_->peer_lan_confirmed && deps_->peer_lan_confirmed(peer_id);
}

std::optional<std::string> LiveHopRanking::GuestHopMa(const std::string& hop_peer_id,
                                                      const std::string& named_ma) const {
  const std::string ma = named_ma.empty() ? HopMultiaddr(hop_peer_id) : named_ma;
  // Whoever says it, a loopback address is this computer's: dialed only when the person set the relay there (below).
  const bool our_computer = IsOwnComputerHopMa(ma);
  const bool never_taken = our_computer || IsPrivateIp4InIp6HopMa(ma);
  if (!IsPrivateHopMa(ma) && !never_taken) {
    return ma;
  }
  const std::vector<std::string> local_mas = LocalAdvertiseMas();
  if (!never_taken && OnOurLan(hop_peer_id) && GuestMayDialPrivateHopMa(ma, local_mas)) {
    return ma;
  }
  if (!deps_ || hop_peer_id.empty()) {
    return std::nullopt;
  }
  std::vector<std::string> held = deps_->own_relays ? deps_->own_relays() : std::vector<std::string>{};
  for (const LiveOwnNode& node : OwnNodes()) {
    if (node.peer_id == hop_peer_id) {
      held.insert(held.end(), node.multiaddrs.begin(), node.multiaddrs.end());
    }
  }
  std::string own = RecordedMaInOurSubnet(held, hop_peer_id, local_mas);
  if (own.empty() && our_computer) {
    const auto here = std::find_if(held.begin(), held.end(), [&](const std::string& set) {
      return IsOwnComputerHopMa(set) && mesh::PeerIdFromAdpMultiaddr(set) == hop_peer_id;
    });
    own = here != held.end() ? *here : std::string{};
  }
  return own.empty() ? std::nullopt : std::optional<std::string>(std::move(own));
}

bool LiveHopRanking::HoldsAddress(const std::string& hop_peer_id, const std::string& multiaddr) const {
  if (!deps_ || hop_peer_id.empty() || !IsAddressOfRelay(multiaddr, hop_peer_id)) {
    return false;
  }
  const auto is_it = [&](const std::string& held) { return SameAddress(held, multiaddr); };
  const auto lists_it = [&](const std::function<std::vector<mesh::MeshDirectoryNode>()>& list) {
    const std::vector<mesh::MeshDirectoryNode> nodes = list ? list() : std::vector<mesh::MeshDirectoryNode>{};
    return std::any_of(nodes.begin(), nodes.end(), [&](const mesh::MeshDirectoryNode& node) {
      return node.peer_id == hop_peer_id && std::any_of(node.multiaddrs.begin(), node.multiaddrs.end(), is_it);
    });
  };
  if (is_it(HeldAddress(hop_peer_id)) || lists_it(deps_->list_directory_nodes) || lists_it(deps_->list_dht_nodes)) {
    return true;
  }
  const std::vector<mesh::MeshSeed> seeds =
      deps_->effective_seeds ? deps_->effective_seeds() : std::vector<mesh::MeshSeed>{};
  const std::vector<std::string> set = deps_->own_relays ? deps_->own_relays() : std::vector<std::string>{};
  const std::vector<LiveOwnNode> nodes = OwnNodes();
  return std::any_of(seeds.begin(), seeds.end(), [&](const mesh::MeshSeed& seed) { return is_it(seed.multiaddr); }) ||
         std::any_of(set.begin(), set.end(), is_it) ||
         std::any_of(nodes.begin(), nodes.end(), [&](const LiveOwnNode& node) {
           return node.peer_id == hop_peer_id && std::any_of(node.multiaddrs.begin(), node.multiaddrs.end(), is_it);
         });
}

std::string LiveHopRanking::HopMultiaddr(const std::string& hop_peer_id) const {
  if (hop_peer_id.empty()) {
    return {};
  }
  for (const mesh::MeshHopCandidate& hop : Ranked()) {
    if (hop.peer_id == hop_peer_id && !hop.multiaddr.empty()) {
      return hop.multiaddr;
    }
  }
  for (const LiveOwnNode& node : OwnNodes()) {
    if (node.peer_id == hop_peer_id) {
      if (std::string ma = OwnNodeMa(node); !ma.empty()) {
        return ma;
      }
    }
  }
  return HeldAddress(hop_peer_id);
}

std::vector<std::string> LiveHopRanking::LocalAdvertiseMas() const {
  if (!deps_) {
    return {};
  }
  if (deps_->resolve_local_advertise) {
    auto live = deps_->resolve_local_advertise();
    if (!live.empty()) {
      return live;
    }
  }
  if (!deps_->local_advertise_multiaddrs.empty()) {
    return deps_->local_advertise_multiaddrs;
  }
  if (std::string listen = deps_->LocalListen(); !listen.empty()) {
    return {std::move(listen)};
  }
  return {};
}

std::string LiveHopRanking::LocalAdvertiseMa(const std::string& local_peer_id) const {
  const auto mas = LocalAdvertiseMas();
  if (mas.empty()) {
    return {};
  }
  std::string local_ma = mas.front();
  if (!local_peer_id.empty() && local_ma.find("/p2p/") == std::string::npos) {
    local_ma += "/p2p/" + local_peer_id;
  }
  return local_ma;
}

LiveHopScope LiveHopRanking::ScopeForPeers(const std::vector<std::string>& remote_identities) const {
  std::unordered_map<std::string, std::vector<std::string>> known;
  if (deps_ && deps_->resolve_remote_listen_by_peer) {
    known = deps_->resolve_remote_listen_by_peer();
  }
  // Missing entry → empty vector → Wide.
  std::unordered_map<std::string, std::vector<std::string>> remotes;
  for (const std::string& identity : remote_identities) {
    auto it = known.find(identity);
    remotes[identity] = it != known.end() ? it->second : std::vector<std::string>{};
  }
  return InferHopScope(LocalAdvertiseMas(), remotes);
}

bool LiveHopRanking::LanConfirmedForPeers(const std::vector<std::string>& remote_identities) const {
  if (!deps_ || !deps_->peer_lan_confirmed) {
    return false;
  }
  std::unordered_map<std::string, std::vector<std::string>> remotes;
  if (deps_->resolve_remote_listen_by_peer) {
    remotes = deps_->resolve_remote_listen_by_peer();
  }
  for (const std::string& identity : remote_identities) {
    if (deps_->peer_lan_confirmed(identity)) {
      return true;
    }
    auto it = remotes.find(identity);
    if (it == remotes.end()) {
      continue;
    }
    for (const std::string& ma : it->second) {
      const auto p2p = ma.rfind("/p2p/");
      if (p2p == std::string::npos) {
        continue;
      }
      std::string peer_id = ma.substr(p2p + 5);
      if (const auto slash = peer_id.find('/'); slash != std::string::npos) {
        peer_id.resize(slash);
      }
      if (!peer_id.empty() && deps_->peer_lan_confirmed(peer_id)) {
        return true;
      }
    }
  }
  return false;
}

std::string LiveHopRanking::LocalPeerId() const {
  if (deps_ && deps_->relay) {
    if (auto pid = deps_->relay->LocalPeerIdBase58()) {
      return *pid;
    }
  }
  return {};
}

} // namespace pp::live
