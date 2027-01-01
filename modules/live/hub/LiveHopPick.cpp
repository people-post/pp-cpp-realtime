#include "live/hub/LiveHopPick.h"

#include "live/hub/LiveHopPlan.h"
#include "live/hub/LiveHopQuestions.h"
#include "live/hub/LiveHopRanking.h"
#include "live/hub/LiveHopRelayDeps.h"
#include "live/hub/LiveMeshValues.h"
#include "live/hub/LiveRelayPath.h"
#include "live/transport/RelayAddress.h"

#include "common/LogText.h"

#include <algorithm>
#include <memory>
#include <utility>
#include "live/types/Names.h"

namespace pp::live {

namespace {

/** An own node's quote and attach together: a relay's usual attach time. */
constexpr std::chrono::milliseconds kOwnNodeAttachTime{8000};

} // namespace

/** A ranked relay, and whether its turn is that of the person's own nodes. */
struct LiveHopPick::Candidate {
  mesh::MeshHopCandidate hop;
  bool own_node = false;
};

struct LiveHopPick::Walking {
  LiveHopAsk ask;
  std::string local_peer_id;
  LiveHopQuestions::QuoteGate gate;
  /** Still to try, in order. */
  std::vector<Candidate> left;
  Candidate trying;
  /** What `trying` has for its attach (0: the usual). */
  std::chrono::milliseconds within{0};
  bool own_turn_over = false;
  Hooks hooks;
  Result result;
  Done done;
};

LiveHopPick::LiveHopPick(const LiveHopRelayDeps& deps, const LiveHopRanking& ranking, LiveHopQuestions& questions,
                         LiveRelayPath& path)
    : deps_(deps), ranking_(ranking), questions_(questions), path_(path) {
  redirectLogger("LiveHopPick");
}

std::string LiveHopPick::LocalPeerId() const {
  if (deps_.relay) {
    if (auto pid = deps_.relay->LocalPeerIdBase58()) {
      return *pid;
    }
  }
  return {};
}

std::vector<LiveHopPick::Candidate> LiveHopPick::Rank(const LiveHopAsk& ask) const {
  LiveHopRanking::GroupOrder order = ranking_.OrderForGroup(ask.peer_identities);
  const std::string self = LocalPeerId();
  if (order.prefer_local && ranking_.LocalAdvertiseMa(self).empty()) {
    log().warning << "PreferLocal skipped: no advertise multiaddr for local hop";
  }
  std::vector<mesh::MeshHopCandidate> ranked = std::move(order.hops);
  log().info << "SoftMigrate PickHop scope=" << static_cast<int>(order.scope)
             << " lan_ok=" << (order.lan_confirmed ? 1 : 0) << " prefer_local=" << (order.prefer_local ? 1 : 0)
             << " first=" << pp::logging::LogId((ranked.empty() ? "" : ranked.front().peer_id))
             << " call_id=" << pp::logging::LogId(ask.session_id);
  if (!ask.prefer_hop.empty()) {
    ranked = PreferNamedHopFirst(std::move(ranked), ask.prefer_hop);
  } else if (ask.planned_hop && !ask.planned_hop->peer_id.empty()) {
    ranked = PlannedHopFirst(std::move(ranked), *ask.planned_hop);
    log().info << "SoftMigrate planned hop first=" << pp::logging::LogId(ask.planned_hop->peer_id)
               << " call_id=" << pp::logging::LogId(ask.session_id);
  }
  std::vector<Candidate> out;
  for (mesh::MeshHopCandidate& hop : ranked) {
    if (ask.avoid_hop.empty() || hop.peer_id != ask.avoid_hop) {
      const bool own_node = hop.peer_id != self && !IsDurableRelay(hop) && ranking_.IsOwnNode(hop.peer_id);
      out.push_back({std::move(hop), own_node});
    }
  }
  return out;
}

void LiveHopPick::Walk(const LiveHopAsk& ask, Hooks hooks, Done done) {
  auto walk = std::make_shared<Walking>();
  walk->ask = ask;
  walk->local_peer_id = LocalPeerId();
  walk->gate = MeshQuoteGate(path_.QuoteGate());
  walk->left = Rank(ask);
  walk->hooks = std::move(hooks);
  walk->done = std::move(done);
  if (walk->left.empty()) {
    End(*walk);
    return;
  }
  if (walk->hooks.walking) {
    walk->hooks.walking();
  }
  Try(walk);
}

void LiveHopPick::Handle(LiveHopPickEvent& event) {
  std::visit(
      [this](auto& e) {
        using E = std::decay_t<decltype(e)>;
        if constexpr (std::is_same_v<E, live_hop_pick_event::Continue>) {
          steps_.Run(e.id);
        } else {
          static_assert(!sizeof(E), "handle every LiveHopPickEvent");
        }
      },
      event);
}

bool LiveHopPick::TakeNext(Walking& walk) {
  const auto answer = [&](const Candidate& candidate) {
    return questions_.Of(walk.ask.session_id, candidate.hop.peer_id, walk.gate);
  };
  std::stable_partition(walk.left.begin(), walk.left.end(),
                        [&](const Candidate& candidate) { return answer(candidate) != LiveHopAnswer::Failed; });
  const Candidate& first = walk.left.front();
  if (first.own_node && !walk.own_turn_over && answer(first) != LiveHopAnswer::Failed) {
    return TakeOwnNode(walk);
  }
  if (answer(first) == LiveHopAnswer::Open) {
    return false;
  }
  walk.within = {};
  walk.trying = std::move(walk.left.front());
  walk.left.erase(walk.left.begin());
  return true;
}

bool LiveHopPick::TakeOwnNode(Walking& walk) {
  const std::string& session = walk.ask.session_id;
  const auto end = std::find_if_not(walk.left.begin(), walk.left.end(), [](const Candidate& c) { return c.own_node; });
  std::vector<LivePlannedHop> not_asked;
  for (auto it = walk.left.begin(); it != end; ++it) {
    if (questions_.Of(session, it->hop.peer_id) == LiveHopAnswer::NotAsked) {
      not_asked.push_back({it->hop.peer_id, it->hop.multiaddr});
    }
  }
  if (!not_asked.empty()) {
    questions_.Ask(session, not_asked);
  }
  const auto passed_over = [&](const Candidate& candidate) {
    const std::string& peer_id = candidate.hop.peer_id;
    const LiveHopAnswer answer = questions_.Of(session, peer_id, walk.gate);
    // One that answered well and whose link has gone since: a new way to it could take longer than the turn has.
    return answer == LiveHopAnswer::Failed ||
           (answer == LiveHopAnswer::Good && (!deps_.dial || !deps_.dial->IsDialable(peer_id)));
  };
  const auto first = std::find_if_not(walk.left.begin(), end, passed_over);
  const bool taken = first != end;
  if (taken) {
    if (questions_.Of(session, first->hop.peer_id) == LiveHopAnswer::Open) {
      return false;
    }
    walk.within = kOwnNodeAttachTime;
    walk.trying = std::move(*first);
    walk.left.erase(first);
  }
  // One attach is their turn: the others are tried after the rest.
  walk.own_turn_over = true;
  std::stable_partition(walk.left.begin(), walk.left.end(), [](const Candidate& c) { return !c.own_node; });
  return taken || TakeNext(walk);
}

void LiveHopPick::Try(const std::shared_ptr<Walking>& walk) {
  if (!path_.IsGenerationCurrent(walk->ask.expected_gen)) {
    log().info << "SoftMigrate abort mid-pick stale gen want=" << walk->ask.expected_gen
               << " have=" << path_.Generation();
    walk->result.stale = true;
    walk->done(std::move(walk->result));
    return;
  }
  if (walk->left.empty()) {
    End(*walk);
    return;
  }
  if (!TakeNext(*walk)) {
    log().info << "SoftMigrate waits for a relay's answer call_id=" << pp::logging::LogId(walk->ask.session_id);
    const uint64_t id = steps_.Store([this, walk]() { Try(walk); });
    questions_.WhenOneEnds(walk->ask.session_id,
                           [outbox = outbox_, id]() { outbox.Emit(live_hop_pick_event::Continue{id}); });
    return;
  }
  const mesh::MeshHopCandidate& hop = walk->trying.hop;
  const bool self_hop = !walk->local_peer_id.empty() && hop.peer_id == walk->local_peer_id;
  // Directory/org seeds publish MAs before Amp address-book learn — register then dial.
  if (!self_hop && deps_.dial && IsAddressOfRelay(hop.multiaddr, hop.peer_id) && !deps_.dial->IsDialable(hop.peer_id)) {
    (void)deps_.dial->RegisterEndpoint(hop.peer_id, hop.multiaddr);
  }
  // An own node's bounded try has no time for a new way to it (TakeOwnNode saw its link).
  if (!self_hop && walk->within.count() == 0 && deps_.circuit_reach && deps_.dial &&
      !deps_.dial->IsDialable(hop.peer_id)) {
    // Edge: the reach answers on another thread — it only reports; the pick goes on as the next event.
    const uint64_t id = steps_.Store([this, walk]() { Attach(walk); });
    deps_.circuit_reach->TryEnsureHopReachableAsync(
        hop.peer_id, [outbox = outbox_, id](mesh::CircuitReachRoe) { outbox.Emit(live_hop_pick_event::Continue{id}); });
    return;
  }
  Attach(walk);
}

void LiveHopPick::Attach(const std::shared_ptr<Walking>& walk) {
  const mesh::MeshHopCandidate& hop = walk->trying.hop;
  const bool self_hop = !walk->local_peer_id.empty() && hop.peer_id == walk->local_peer_id;
  if (!self_hop && (!deps_.dial || !deps_.dial->IsDialable(hop.peer_id))) {
    Failed(*walk, "hop not dialable");
    Try(walk);
    return;
  }
  std::string hop_ma = hop.multiaddr;
  if (hop_ma.empty() && deps_.dial) {
    if (auto ma = deps_.dial->PreferredMultiaddr(hop.peer_id)) {
      hop_ma = *ma;
    }
  }
  log().info << "SoftMigrate try hop=" << pp::logging::LogId(hop.peer_id)
             << " affinity=" << static_cast<int>(hop.affinity) << " ma=" << (hop_ma.empty() ? "(circuit)" : hop_ma);
  // The dial starts inside the product's attach (one take in flight). If another hop is already dialing, skip this
  // candidate so the pick does not stall on a coalesced no-op.
  if (!path_.DialingRelay().empty() && path_.DialingRelay() != hop.peer_id) {
    log().info << "SoftMigrate defer hop (a dial in flight) call_id=" << pp::logging::LogId(walk->ask.session_id)
               << " hop=" << pp::logging::LogId(hop.peer_id)
               << " in_flight=" << pp::logging::LogId(path_.DialingRelay());
    Try(walk);
    return;
  }
  path_.SetAttachingRelay(hop.peer_id);
  LiveHopTry attempt{hop.peer_id, hop_ma, self_hop, walk->within};
  if (walk->hooks.trying) {
    walk->hooks.trying(attempt);
  }
  auto attach = walk->hooks.attach;
  attach(attempt, [this, walk, attempt](Roe<void> attached) { OnAttached(walk, attempt, std::move(attached)); });
}

void LiveHopPick::OnAttached(const std::shared_ptr<Walking>& walk, const LiveHopTry& hop, Roe<void> attached) {
  if (!attached) {
    Failed(*walk, attached.error().message);
    Next([this, walk]() { Try(walk); });
    return;
  }
  walk->result.picked = hop;
  End(*walk);
}

void LiveHopPick::Failed(Walking& walk, std::string detail) {
  const std::string& peer_id = walk.trying.hop.peer_id;
  if (detail.find(peer_id) == std::string::npos) {
    detail += " (hop=" + peer_id + ")";
  }
  log().warning << "SoftMigrate hop failed: " << detail;
  walk.result.failures.push_back(std::move(detail));
}

void LiveHopPick::End(Walking& walk) {
  for (const Candidate& candidate : walk.left) {
    if (questions_.Of(walk.ask.session_id, candidate.hop.peer_id, walk.gate) == LiveHopAnswer::Failed) {
      walk.result.passed_over.push_back(candidate.hop.peer_id);
    }
  }
  questions_.Forget(walk.ask.session_id); // a later pick asks anew
  walk.done(std::move(walk.result));
}

void LiveHopPick::Next(std::function<void()> step) {
  outbox_.Emit(live_hop_pick_event::Continue{steps_.Store(std::move(step))});
}

} // namespace pp::live
