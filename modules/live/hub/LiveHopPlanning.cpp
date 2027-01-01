#include "live/hub/LiveHopPlanning.h"

#include "live/transport/RelayAddress.h"

#include "mesh/types/MeshHopDial.h"

#include <algorithm>
#include <iterator>
#include <optional>
#include <type_traits>
#include <utility>
#include <variant>
#include "live/types/Names.h"
#include "common/LogText.h"

namespace pp::live {

namespace {

/** One ringing / group call at a time in practice: keep the per-call maps bounded. */
constexpr size_t kMaxTrackedCalls = 4;
/** Ranked hops asked besides the planned one: by an invitee, and by the initiator beside its own nodes. */
constexpr size_t kOtherProbedHops = 2;
/** Hops one member may fail on in a call (it names them): past this, every hop counts as failed. */
constexpr size_t kMaxFailedHops = 16;

std::vector<std::string> RemotesOf(const std::vector<std::string>& invitees, const std::string& local_identity) {
  std::vector<std::string> remotes;
  std::copy_if(invitees.begin(), invitees.end(), std::back_inserter(remotes),
               [&](const std::string& identity) { return !identity.empty() && identity != local_identity; });
  return remotes;
}

} // namespace

LiveHopPlanning::LiveHopPlanning(PlannedHopOf planned_hop, const LiveHopRanking& ranking)
    : planned_hop_(std::move(planned_hop)), ranking_(ranking) {
  redirectLogger("LiveHopPlanning");
}

void LiveHopPlanning::Handle(LiveHopPlanningEvent& event) {
  std::visit(
      [this](auto& e) {
        using E = std::decay_t<decltype(e)>;
        if constexpr (std::is_same_v<E, live_hop_planning_event::ProbeAnswered>) {
          OnProbeAnswered(e);
        } else if constexpr (std::is_same_v<E, LiveHopQuestionEvent>) {
          questions_.Handle(e);
        } else {
          static_assert(!sizeof(E), "handle every LiveHopPlanningEvent");
        }
      },
      event);
}

void LiveHopPlanning::OnProbeAnswered(const live_hop_planning_event::ProbeAnswered& answer) {
  const auto round = probe_round_.find(answer.call_id);
  auto probes = probes_.find(answer.call_id);
  if (round == probe_round_.end() || round->second != answer.round || probes == probes_.end()) {
    return; // a probe round since replaced (or dropped)
  }
  probes->second[answer.hop_peer_id] = answer.ok;
  log().info << "hop probe call_id=" << pp::logging::LogId(answer.call_id)
             << " hop=" << pp::logging::LogId(answer.hop_peer_id) << " ok=" << (answer.ok ? 1 : 0)
             << (answer.ok ? "" : " err=" + answer.error);
}

void LiveHopPlanning::SetOutbox(OwnerOutbox<LiveHopPlanningEvent> outbox) {
  outbox_ = std::move(outbox);
  questions_.SetOutbox(outbox_.For<LiveHopQuestionEvent>(
      [](LiveHopQuestionEvent event) { return LiveHopPlanningEvent{std::move(event)}; }));
}

std::optional<LivePlannedHop> LiveHopPlanning::Plan(const std::vector<std::string>& invitees,
                                                    const std::string& local_identity) const {
  if (!deps_ || !deps_->relay) {
    return std::nullopt;
  }
  const std::vector<std::string> remotes = RemotesOf(invitees, local_identity);
  const LiveHopRanking::GroupOrder order = ranking_.OrderForGroup(remotes);
  for (const mesh::MeshHopCandidate& hop : order.hops) {
    if (!hop.peer_id.empty()) {
      LivePlannedHop planned{hop.peer_id, hop.multiaddr.empty() ? ranking_.HopMultiaddr(hop.peer_id) : hop.multiaddr};
      log().info << "planned hop=" << pp::logging::LogId(planned.peer_id) << " scope=" << static_cast<int>(order.scope)
                 << " invitees=" << remotes.size();
      return planned;
    }
  }
  return std::nullopt;
}

void LiveHopPlanning::AskWhileRinging(const std::string& call_id, const std::vector<std::string>& invitees,
                                      const std::string& local_identity) {
  const std::optional<LivePlannedHop> planned = planned_hop_ ? planned_hop_(call_id) : std::nullopt;
  if (!planned) {
    return;
  }
  const std::string self = ranking_.LocalPeerId();
  std::vector<LivePlannedHop> asked;
  if (planned->peer_id != self) { // its own hosting it need not ask
    asked.push_back(*planned);
  }
  size_t own = ranking_.IsOwnNode(planned->peer_id) ? 1 : 0;
  size_t others = 0;
  for (const mesh::MeshHopCandidate& hop : ranking_.OrderForGroup(RemotesOf(invitees, local_identity)).hops) {
    if (hop.peer_id.empty() || hop.peer_id == planned->peer_id || hop.peer_id == self) {
      continue;
    }
    if (ranking_.IsOwnNode(hop.peer_id) && own < kMaxOwnNodesTried) {
      ++own;
    } else if (hop.dialable && others < kOtherProbedHops) {
      ++others;
    } else {
      continue;
    }
    asked.push_back({hop.peer_id, hop.multiaddr});
  }
  questions_.Ask(call_id, asked);
}

void LiveHopPlanning::ProbeInvite(const std::string& call_id, const std::string& inviter, const bool inside_audience) {
  const std::optional<LivePlannedHop> plan = planned_hop_ ? planned_hop_(call_id) : std::nullopt;
  if (!plan || !deps_ || !deps_->relay) {
    return;
  }
  const LivePlannedHop planned = *plan;
  if (probes_.size() > kMaxTrackedCalls) {
    probes_.clear();
    probe_planned_hop_.clear();
    probe_round_.clear();
    not_asked_.clear();
  }
  probes_[call_id].clear();
  ++probe_round_[call_id]; // answers to an earlier round are stale
  probe_planned_hop_[call_id] = planned.peer_id;
  not_asked_.erase(call_id);
  const std::optional<std::string> dial_ma =
      inside_audience ? ranking_.GuestHopMa(planned.peer_id, planned.multiaddr) : std::nullopt;
  if (dial_ma) {
    QuoteProbe(call_id, planned.peer_id, *dial_ma,
               ranking_.HoldsAddress(planned.peer_id, *dial_ma) ? std::string() : inviter);
  } else {
    probes_[call_id][planned.peer_id] = std::nullopt;
    not_asked_[call_id] = planned;
  }
  const std::string local_peer_id = ranking_.LocalPeerId();
  size_t others = 0;
  for (const mesh::MeshHopCandidate& hop : ranking_.Ranked()) {
    if (others >= kOtherProbedHops) {
      break;
    }
    const bool is_planned = hop.peer_id == planned.peer_id;
    if (hop.peer_id.empty() || hop.peer_id == local_peer_id || !hop.dialable || (is_planned && inside_audience)) {
      continue;
    }
    if (is_planned) {
      not_asked_.erase(call_id);
    }
    QuoteProbe(call_id, hop.peer_id, hop.multiaddr);
    ++others;
  }
}

std::shared_ptr<void> LiveHopPlanning::TakeStatedPlace(const std::string& inviter) {
  std::erase_if(stated_, [](auto& of) {
    std::erase_if(of.second, [](const std::weak_ptr<void>& place) { return place.expired(); });
    return of.second.empty();
  });
  std::vector<std::weak_ptr<void>>& places = stated_[inviter];
  if (places.size() >= kStatedAddressesPerInviter) {
    return nullptr;
  }
  auto place = std::make_shared<char>();
  places.push_back(place);
  return place;
}

void LiveHopPlanning::QuoteProbe(const std::string& call_id, const std::string& hop_peer_id, std::string hop_multiaddr,
                                 const std::string& stated_by) {
  const bool stated = !stated_by.empty() && !hop_multiaddr.empty();
  const bool booked = stated && IsIpAddress(hop_multiaddr);
  const std::shared_ptr<void> place = booked ? TakeStatedPlace(stated_by) : nullptr;
  if (booked && !place) {
    hop_multiaddr.clear();
  }
  probes_[call_id][hop_peer_id] = std::nullopt;
  // Edge: the quote answers on a worker / I/O — it only reports.
  auto done = [outbox = outbox_, call_id, round = probe_round_[call_id], hop_peer_id,
               place](mesh::MediaRelayRoe<mesh::MediaRelayQuote> quote) {
    const bool ok = quote && quote->ok;
    outbox.Emit(live_hop_planning_event::ProbeAnswered{
        call_id, round, hop_peer_id, ok, ok ? std::string() : (quote ? quote->error : quote.error().message)});
  };
  QuoteHopForGroup(*deps_, call_id, {hop_peer_id, std::move(hop_multiaddr)}, std::move(done), stated);
}

LiveHopReport LiveHopPlanning::ReportForAccept(const std::string& call_id) const {
  auto probes = probes_.find(call_id);
  auto planned = probe_planned_hop_.find(call_id);
  if (probes == probes_.end() || planned == probe_planned_hop_.end()) {
    return {};
  }
  auto hops = probes->second;
  if (const auto hop = not_asked_.find(call_id);
      hop != not_asked_.end() && !ranking_.GuestHopMa(hop->second.peer_id, hop->second.multiaddr)) {
    hops[hop->second.peer_id] = false;
  }
  return BuildHopReport(hops, planned->second);
}

void LiveHopPlanning::NoteAcceptReport(const std::string& call_id, const std::string& identity,
                                       const LiveHopReport& report) {
  if (call_id.empty() || identity.empty()) {
    return;
  }
  if (accept_reports_.size() > kMaxTrackedCalls && accept_reports_.count(call_id) == 0) {
    accept_reports_.clear();
  }
  accept_reports_[call_id][identity] = report;
}

void LiveHopPlanning::NoteNewStay(const std::string& call_id, const std::string& identity) {
  if (auto failures = attach_failures_.find(call_id); failures != attach_failures_.end()) {
    failures->second.erase(identity);
  }
}

void LiveHopPlanning::NoteAttachFailed(const std::string& call_id, const std::string& identity,
                                       const std::string& hop) {
  if (call_id.empty() || identity.empty() || hop.empty()) {
    return;
  }
  if (attach_failures_.size() > kMaxTrackedCalls && attach_failures_.count(call_id) == 0) {
    attach_failures_.clear();
  }
  if (auto& hops = attach_failures_[call_id][identity]; hops.size() < kMaxFailedHops) {
    hops.insert(hop);
  }
}

void LiveHopPlanning::NoteMissedByUs(const std::string& call_id, const std::string& hop) {
  if (call_id.empty() || hop.empty()) {
    return;
  }
  if (missed_by_us_.size() > kMaxTrackedCalls && missed_by_us_.count(call_id) == 0) {
    missed_by_us_.clear();
  }
  if (auto& hops = missed_by_us_[call_id]; hops.size() < kMaxFailedHops) {
    hops.insert(hop);
  }
}

LiveHopPlanning::JoinOutcome LiveHopPlanning::ResolveAtJoin(const std::string& call_id,
                                                            const std::string& joiner_identity,
                                                            const std::vector<std::string>& joined_remotes) {
  if (resolved_.count(call_id) != 0) {
    return {}; // one resolution (and at most one adjustment) per call
  }
  const std::optional<LivePlannedHop> plan = planned_hop_ ? planned_hop_(call_id) : std::nullopt;
  if (!plan) {
    return {};
  }
  if (resolved_.size() > kMaxTrackedCalls) {
    resolved_.clear();
  }
  GroupHopJoinInput in;
  in.planned_hop = plan->peer_id;
  // Only what this device can dial: a pick skips the others, and could end on the hop someone refused. In the pick's
  // order, so what did not answer us is last.
  const std::string self = ranking_.LocalPeerId();
  for (const mesh::MeshHopCandidate& hop : ranking_.OrderForGroup(joined_remotes).hops) {
    if (!hop.peer_id.empty() && hop.peer_id != self && ranking_.IsDialable(hop)) {
      in.ranked_hops.push_back(hop.peer_id);
    }
  }
  std::stable_partition(in.ranked_hops.begin(), in.ranked_hops.end(),
                        [&](const std::string& hop) { return questions_.Of(call_id, hop) != LiveHopAnswer::Failed; });
  in.planned_is_own_node = ranking_.IsOwnNode(plan->peer_id);
  if (in.planned_is_own_node) {
    in.durable_hops = ranking_.DurableHopIds();
  }
  in.joiner = joiner_identity;
  if (auto reports = accept_reports_.find(call_id); reports != accept_reports_.end()) {
    for (const std::string& identity : joined_remotes) {
      if (auto it = reports->second.find(identity); it != reports->second.end()) {
        in.reports[identity] = it->second;
      }
    }
  }
  const GroupHopJoinDecision decision = DecideGroupHopAtJoin(in);
  if (decision.action != GroupHopAtJoin::RefuseJoiner) {
    // The group's hop is settled; later joins go through the attach-failure repick instead.
    resolved_.insert(call_id);
  }
  switch (decision.action) {
    case GroupHopAtJoin::UsePlanned:
      return {};
    case GroupHopAtJoin::UseAlternative: {
      // The one adjustment replaces the plan (not a re-pick): SoftMigrate ranks the planned hop first.
      log().info << "group hop adjustment call_id=" << pp::logging::LogId(call_id) << " planned=" << in.planned_hop
                 << " → " << decision.hop << " (a participant cannot use the planned hop: unreachable or full)";
      return JoinOutcome{JoinOutcome::Action::Proceed,
                         LivePlannedHop{decision.hop, ranking_.HopMultiaddr(decision.hop)}};
    }
    case GroupHopAtJoin::RefuseJoiner: {
      log().warning << "group hop: no hop every participant reaches — refuse joiner="
                    << pp::logging::LogId(joiner_identity) << " call_id=" << pp::logging::LogId(call_id)
                    << " planned=" << in.planned_hop << " ranked=" << in.ranked_hops.size()
                    << " reports=" << in.reports.size();
      return JoinOutcome{JoinOutcome::Action::RefuseJoiner, std::nullopt, in.planned_is_own_node};
    }
  }
  return {};
}

std::vector<std::string> LiveHopPlanning::UsableForMove(const std::string& call_id, const std::string& guest,
                                                        const std::vector<std::string>& others,
                                                        const std::vector<std::string>& hops,
                                                        const std::function<bool(const std::string& hop)>& group_is_on,
                                                        const std::string& failed_hop) const {
  const auto reports = accept_reports_.find(call_id);
  const auto failures = attach_failures_.find(call_id);
  const auto failed_on = [&](const std::string& identity, const std::string& hop) {
    if (failures == attach_failures_.end()) {
      return false;
    }
    const auto theirs = failures->second.find(identity);
    return theirs != failures->second.end() &&
           (theirs->second.contains(hop) || theirs->second.size() >= kMaxFailedHops);
  };
  const auto ruled_out = [&](const std::string& identity, const std::string& hop) {
    if (failed_on(identity, hop)) {
      return true;
    }
    if (reports == accept_reports_.end()) {
      return false;
    }
    const auto theirs = reports->second.find(identity);
    return theirs != reports->second.end() && !NobodyReportedUnreachable(hop, {*theirs});
  };
  const auto missed = missed_by_us_.find(call_id);
  const auto out_of_ours = [&](const std::string& hop) {
    if (deps_ && deps_->reach_held_down && deps_->reach_held_down(hop)) {
      return true;
    }
    return missed != missed_by_us_.end() && (missed->second.contains(hop) || missed->second.size() >= kMaxFailedHops);
  };
  const bool off_own_node = ranking_.IsOwnNode(failed_hop);
  const std::set<std::string> durable = off_own_node ? ranking_.DurableHopIds() : std::set<std::string>{};
  const auto somebody_reached = [&](const std::string& hop) {
    const auto reached = [&](const std::string& identity) {
      if (reports == accept_reports_.end()) {
        return false;
      }
      const auto theirs = reports->second.find(identity);
      return theirs != reports->second.end() &&
             std::ranges::find(theirs->second.reachable_hops, hop) != theirs->second.reachable_hops.end();
    };
    return reached(guest) || std::any_of(others.begin(), others.end(), reached);
  };
  std::vector<std::string> out;
  for (const std::string& hop : hops) {
    const bool usable =
        !failed_on(guest, hop) &&
        (group_is_on(hop) || (!out_of_ours(hop) && (!off_own_node || durable.contains(hop) || somebody_reached(hop)) &&
                              std::none_of(others.begin(), others.end(),
                                           [&](const std::string& identity) { return ruled_out(identity, hop); })));
    if (usable) {
      out.push_back(hop);
    } else {
      log().info << "hop hint: " << pp::logging::LogId(hop)
                 << " skipped — out of a member's reach call_id=" << pp::logging::LogId(call_id);
    }
  }
  return out;
}

} // namespace pp::live
