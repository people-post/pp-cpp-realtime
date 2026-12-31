#include "live/hub/LiveHopPlan.h"

#include "amp/link/AdpMultiaddr.h"
#include "mesh/types/MeshHopDial.h"

#include <algorithm>
#include <cctype>
#include <iterator>
#include "live/types/Names.h"

namespace pp::live {

std::vector<mesh::MeshHopCandidate> DurableRelaysFirst(std::vector<mesh::MeshHopCandidate> hops) {
  std::stable_partition(hops.begin(), hops.end(), IsDurableRelay);
  return hops;
}

bool IsDurableRelay(const mesh::MeshHopCandidate& hop) {
  return hop.affinity == mesh::MeshHopAffinity::OrgSeed || hop.affinity == mesh::MeshHopAffinity::DirectoryNode ||
         hop.affinity == mesh::MeshHopAffinity::DhtDiscovered;
}

std::vector<mesh::MeshHopCandidate> PlaceOwnNodes(std::vector<mesh::MeshHopCandidate> ranked,
                                                  std::vector<mesh::MeshHopCandidate> own, const bool one_lan,
                                                  const std::string& local_peer_id) {
  const auto listed = [](const std::vector<mesh::MeshHopCandidate>& hops, const std::string& peer_id) {
    return std::find_if(hops.begin(), hops.end(),
                        [&](const mesh::MeshHopCandidate& hop) { return hop.peer_id == peer_id; });
  };
  if (!one_lan) {
    std::erase_if(own, [&](const mesh::MeshHopCandidate& node) {
      const auto it = listed(ranked, node.peer_id);
      return it != ranked.end() && IsDurableRelay(*it);
    });
  }
  std::erase_if(ranked, [&](const mesh::MeshHopCandidate& hop) { return listed(own, hop.peer_id) != own.end(); });
  auto at = ranked.begin();
  if (at != ranked.end() && !local_peer_id.empty() && at->peer_id == local_peer_id) {
    ++at; // this device's own hosting, where the scope put it first
  }
  if (!one_lan) {
    const auto last_durable = std::find_if(ranked.rbegin(), ranked.rend(), IsDurableRelay);
    at = std::max(at, last_durable.base());
  }
  ranked.insert(at, std::make_move_iterator(own.begin()), std::make_move_iterator(own.end()));
  return ranked;
}

namespace {

bool AnySameSubnet24(const std::vector<std::string>& local_mas, const std::string& remote_ma) {
  for (const std::string& local : local_mas) {
    if (!local.empty() && mesh::IsSameIpv4Subnet24(local, remote_ma)) {
      return true;
    }
  }
  return false;
}

bool AnyPrivateLocal(const std::vector<std::string>& local_mas) {
  for (const std::string& local : local_mas) {
    if (mesh::MultiaddrHasPrivateIpv4Host(local)) {
      return true;
    }
  }
  return false;
}

bool PeerSharesLink(const std::vector<std::string>& local_mas, const std::vector<std::string>& remote_mas) {
  if (remote_mas.empty()) {
    return false;
  }
  for (const std::string& remote : remote_mas) {
    if (remote.empty()) {
      continue;
    }
    if (AnySameSubnet24(local_mas, remote)) {
      return true;
    }
  }
  return false;
}

bool PeerIsPrivateSite(const std::vector<std::string>& remote_mas) {
  if (remote_mas.empty()) {
    return false;
  }
  bool saw = false;
  for (const std::string& remote : remote_mas) {
    if (remote.empty()) {
      continue;
    }
    saw = true;
    if (!mesh::MultiaddrHasPrivateIpv4Host(remote)) {
      return false;
    }
  }
  return saw;
}

bool HopHasPublicMa(const mesh::MeshHopCandidate& hop) {
  return mesh::MultiaddrHasPublicDialHost(hop.multiaddr);
}

} // namespace

bool KnownOnAnotherNetwork(const std::vector<std::string>& local_mas, const std::vector<std::string>& remote_mas) {
  const bool known =
      std::any_of(remote_mas.begin(), remote_mas.end(), [](const std::string& ma) { return !ma.empty(); });
  return known && !PeerSharesLink(local_mas, remote_mas);
}

LiveHopScope InferHopScope(const std::vector<std::string>& local_mas,
                           const std::unordered_map<std::string, std::vector<std::string>>& remote_mas_by_peer) {
  if (remote_mas_by_peer.empty()) {
    return LiveHopScope::Wide;
  }

  bool all_link = true;
  bool all_site = true;
  for (const auto& [peer, mas] : remote_mas_by_peer) {
    (void)peer;
    if (mas.empty()) {
      return LiveHopScope::Wide;
    }
    if (!PeerSharesLink(local_mas, mas)) {
      all_link = false;
    }
    if (!PeerIsPrivateSite(mas)) {
      all_site = false;
    }
  }

  if (all_link && !local_mas.empty()) {
    return LiveHopScope::Link;
  }
  if (all_site && AnyPrivateLocal(local_mas)) {
    return LiveHopScope::Site;
  }
  return LiveHopScope::Wide;
}

bool LocalAdvertiseHasPublicIpv4(const std::vector<std::string>& local_mas) {
  for (const std::string& ma : local_mas) {
    if (mesh::MultiaddrHasPublicDialHost(ma)) {
      return true;
    }
  }
  return false;
}

bool PreferLocalAllowedForScope(LiveHopScope scope, bool prefer_local_as_hop, const std::string& local_advertise_ma,
                                bool lan_reachability_confirmed) {
  if (!prefer_local_as_hop || local_advertise_ma.empty()) {
    return false;
  }
  if (scope == LiveHopScope::Site) {
    // Different private subnets cannot dial PreferLocal RFC1918 MA.
    return false;
  }
  if (scope == LiveHopScope::Link) {
    if (mesh::MultiaddrHasPrivateIpv4Host(local_advertise_ma)) {
      // Coincidental same-/24 on different LANs is common — require positive LAN evidence.
      return lan_reachability_confirmed;
    }
    // Non-private Link advertise (public /ip4 or global /ip6) may PreferLocal without LAN proof.
    return mesh::MultiaddrHasPublicDialHost(local_advertise_ma);
  }
  // Wide: PreferLocal only when advertise MA is publicly dialable.
  return mesh::MultiaddrHasPublicDialHost(local_advertise_ma);
}

bool IsPrivateHopMa(const std::string& hop_multiaddr) {
  return !hop_multiaddr.empty() && mesh::MultiaddrHasPrivateIpv4Host(hop_multiaddr);
}

/** An IPv4 address carried in IPv6 (::ffff:a.b.c.d): in the last four bytes. */
static bool CarriesIp4(const adp::IpEndpoint& endpoint) {
  const auto& addr = endpoint.addr;
  return endpoint.family == adp::IpEndpoint::Family::V6 &&
         std::all_of(addr.begin(), addr.begin() + 10, [](const uint8_t b) { return b == 0; }) && addr[10] == 0xff &&
         addr[11] == 0xff;
}

bool IsOwnComputerHopMa(const std::string& hop_multiaddr) {
  const auto parsed = amp::ParseAdpMultiaddr(hop_multiaddr); // as the dial reads it, however it is written
  if (!parsed) {
    return false;
  }
  if (parsed->IsHostname()) {
    std::string name = parsed->hostname;
    std::transform(name.begin(), name.end(), name.begin(),
                   [](const unsigned char c) { return static_cast<char>(std::tolower(c)); });
    // A last label that begins with a digit is no name's: a resolver reads it as a number, one of ours too.
    const char last = name[name.rfind('.') + 1]; // without a dot: its first (npos + 1 is 0)
    return name == "localhost" || name.ends_with(".localhost") || (last >= '0' && last <= '9');
  }
  const auto& addr = parsed->endpoint.addr;
  const auto in_ip4 = [&](const size_t at) { return addr[at] == 127 || addr[at] == 0; };
  if (parsed->endpoint.family == adp::IpEndpoint::Family::V4) {
    return in_ip4(0);
  }
  if (CarriesIp4(parsed->endpoint)) {
    return in_ip4(12);
  }
  return std::all_of(addr.begin(), addr.end() - 1, [](const uint8_t b) { return b == 0; }) && addr.back() <= 1;
}

bool IsPrivateIp4InIp6HopMa(const std::string& hop_multiaddr) {
  const auto parsed = amp::ParseAdpMultiaddr(hop_multiaddr);
  if (!parsed || !CarriesIp4(parsed->endpoint)) {
    return false;
  }
  const auto& addr = parsed->endpoint.addr;
  return mesh::MultiaddrHasPrivateIpv4Host("/ip4/" + std::to_string(addr[12]) + "." + std::to_string(addr[13]) + "." +
                                           std::to_string(addr[14]) + "." + std::to_string(addr[15]) + "/");
}

bool GuestMayDialPrivateHopMa(const std::string& hop_multiaddr, const std::vector<std::string>& local_mas) {
  if (hop_multiaddr.empty() || !mesh::MultiaddrHasPrivateIpv4Host(hop_multiaddr)) {
    return true;
  }
  // WAN / publicly advertised node must not dial PreferLocal LAN hop.
  if (LocalAdvertiseHasPublicIpv4(local_mas)) {
    return false;
  }
  if (!AnyPrivateLocal(local_mas)) {
    return false;
  }
  return AnySameSubnet24(local_mas, hop_multiaddr);
}

std::vector<mesh::MeshHopCandidate> SelectMediaHop(std::vector<mesh::MeshHopCandidate> ranked, LiveHopScope scope,
                                                   const std::string& local_peer_id, bool prefer_local_as_hop,
                                                   const std::string& local_advertise_ma,
                                                   bool lan_reachability_confirmed) {
  if (PreferLocalAllowedForScope(scope, prefer_local_as_hop, local_advertise_ma, lan_reachability_confirmed)) {
    return mesh::PreferLocalMediaHop(std::move(ranked), local_peer_id, local_advertise_ma);
  }

  // Site / Wide / unconfirmed Link: promote dialable org/directory public MAs first.
  std::vector<mesh::MeshHopCandidate> public_org;
  std::vector<mesh::MeshHopCandidate> rest;
  public_org.reserve(ranked.size());
  rest.reserve(ranked.size());
  for (mesh::MeshHopCandidate& hop : ranked) {
    if (!local_peer_id.empty() && hop.peer_id == local_peer_id) {
      if (mesh::MultiaddrHasPrivateIpv4Host(hop.multiaddr) || hop.multiaddr.empty()) {
        continue;
      }
    }
    if (IsDurableRelay(hop) && hop.dialable && HopHasPublicMa(hop)) {
      public_org.push_back(std::move(hop));
    } else {
      rest.push_back(std::move(hop));
    }
  }
  public_org.insert(public_org.end(), std::make_move_iterator(rest.begin()), std::make_move_iterator(rest.end()));
  return public_org;
}

namespace {

bool Listed(const std::vector<std::string>& hops, const std::string& hop) {
  return std::find(hops.begin(), hops.end(), hop) != hops.end();
}

bool RefusedPlan(const LiveHopReport& report) {
  return report.planned_hop_ok.has_value() && !*report.planned_hop_ok;
}

} // namespace

bool NobodyReportedUnreachable(const std::string& hop, const std::map<std::string, LiveHopReport>& reports) {
  return std::none_of(reports.begin(), reports.end(),
                      [&hop](const auto& entry) { return Listed(entry.second.unreachable_hops, hop); });
}

bool ReachedByWhoRefusedThePlan(const std::string& hop, const std::map<std::string, LiveHopReport>& reports) {
  return std::all_of(reports.begin(), reports.end(), [&hop](const auto& entry) {
    return !RefusedPlan(entry.second) || Listed(entry.second.reachable_hops, hop);
  });
}

GroupHopJoinDecision DecideGroupHopAtJoin(const GroupHopJoinInput& in) {
  GroupHopJoinDecision out;
  out.hop = in.planned_hop;
  if (in.planned_hop.empty()) {
    return out;
  }
  const bool planned_refused =
      std::any_of(in.reports.begin(), in.reports.end(), [](const auto& entry) { return RefusedPlan(entry.second); });
  if (!planned_refused) {
    return out;
  }
  // The best that who refused the plan has not said it reached: by how many others did, then the ranking.
  std::string unknown;
  size_t unknown_reached_by = 0;
  for (const std::string& hop : in.ranked_hops) {
    if (hop.empty() || hop == in.planned_hop || !NobodyReportedUnreachable(hop, in.reports)) {
      continue;
    }
    if (ReachedByWhoRefusedThePlan(hop, in.reports)) {
      out.action = GroupHopAtJoin::UseAlternative;
      out.hop = hop;
      return out;
    }
    const auto reached_by =
        static_cast<size_t>(std::count_if(in.reports.begin(), in.reports.end(), [&hop](const auto& entry) {
          return Listed(entry.second.reachable_hops, hop);
        }));
    if (in.planned_is_own_node && reached_by == 0 && !in.durable_hops.contains(hop)) {
      continue;
    }
    if (unknown.empty() || reached_by > unknown_reached_by) {
      unknown = hop;
      unknown_reached_by = reached_by;
    }
  }
  if (!unknown.empty()) {
    out.action = GroupHopAtJoin::UseAlternative;
    out.hop = unknown;
    return out;
  }
  const auto joiner = in.reports.find(in.joiner);
  if (in.planned_is_own_node && (joiner == in.reports.end() || !RefusedPlan(joiner->second))) {
    return out;
  }
  out.action = GroupHopAtJoin::RefuseJoiner;
  return out;
}

std::vector<mesh::MeshHopCandidate> PreferNamedHopFirst(std::vector<mesh::MeshHopCandidate> ranked,
                                                        const std::string& hop_peer_id) {
  if (hop_peer_id.empty()) {
    return ranked;
  }
  const auto it = std::find_if(ranked.begin(), ranked.end(),
                               [&](const mesh::MeshHopCandidate& c) { return c.peer_id == hop_peer_id; });
  if (it != ranked.end()) {
    std::rotate(ranked.begin(), it, std::next(it));
  }
  return ranked;
}

std::vector<mesh::MeshHopCandidate> PlannedHopFirst(std::vector<mesh::MeshHopCandidate> ranked,
                                                    const LivePlannedHop& planned) {
  if (planned.peer_id.empty()) {
    return ranked;
  }
  const bool listed = std::any_of(ranked.begin(), ranked.end(),
                                  [&](const mesh::MeshHopCandidate& c) { return c.peer_id == planned.peer_id; });
  if (!listed && !planned.multiaddr.empty()) {
    mesh::MeshHopCandidate hop;
    hop.peer_id = planned.peer_id;
    hop.multiaddr = planned.multiaddr;
    hop.dialable = true;
    ranked.insert(ranked.begin(), std::move(hop));
  }
  return PreferNamedHopFirst(std::move(ranked), planned.peer_id);
}

LiveHopReport BuildHopReport(const std::map<std::string, std::optional<bool>>& probes, const std::string& planned_hop) {
  LiveHopReport report;
  for (const auto& [hop, ok] : probes) {
    if (ok) {
      (*ok ? report.reachable_hops : report.unreachable_hops).push_back(hop);
    }
    if (hop == planned_hop) {
      report.planned_hop_ok = ok;
    }
  }
  return report;
}

} // namespace pp::live
