#pragma once

#include "live/LiveHopTypes.h"
#include "live/LiveIds.h"

#include "common/Error.h"
#include "common/Module.h"
#include "common/runtime/OwnerOutbox.h"
#include "common/runtime/OwnerSteps.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <variant>
#include <vector>
#include "live/types/Names.h"

namespace pp::live {

struct LiveHopRelayDeps;
class LiveHopQuestions;
class LiveHopRanking;
class LiveRelayPath;

/** One hop the pick tries: whose relay, where (empty: by circuit), and whether it is this device's own. */
struct LiveHopTry {
  std::string peer_id;
  std::string multiaddr;
  bool self_hop = false;
  /** The time its attach has in all (0: each step's usual time). */
  std::chrono::milliseconds within{0};
};

/**
 * What a product asks the pick for (calls-through-live CT001: the hop choice is live's). The session's other members
 * judge the hop's scope and whether their LAN is confirmed; a named hop (a re-pick) goes first, else the planned hop
 * its invite carried; `avoid_hop` (a relay just lost) is not tried. `expected_gen`: the relay path's generation the
 * ask was made in (0: any).
 */
struct LiveHopAsk {
  LiveSessionId session_id;
  std::vector<std::string> peer_identities;
  std::string prefer_hop;
  std::optional<LivePlannedHop> planned_hop;
  std::string avoid_hop;
  uint64_t expected_gen = 0;
};

/** The pick's own events: a stored step's turn (the circuit reach or a question ended, or the next hop is due). */
namespace live_hop_pick_event {
struct Continue {
  uint64_t id = 0;
};
} // namespace live_hop_pick_event

using LiveHopPickEvent = std::variant<live_hop_pick_event::Continue>;

/**
 * A session's hop pick (calls-through-live C2, the hop service's pick half): ranks the relays a session may use for
 * its peers and walks them in order — registers a hop's address, reaches it by circuit when it is not dialable yet,
 * skips one another dial holds, and asks the product to attach to each until one holds. The product says who picks
 * and when, its words while a pick runs, and what an attached hop means to its members; live says which hop.
 *
 * Before each hop it looks at what the session's relays answered (V071 § 4, LiveHopQuestions): one that failed goes
 * after all the rest; one whose question is open gets the rest of its time at its turn; the person's own nodes have
 * one turn, for the first in order that answered well.
 *
 * Passive (live-sessions LS006): what answers on another thread comes back as a `LiveHopPickEvent` through the outbox
 * its owner lends, and the owner hands it to `Handle`. One per relay path; owner only (`kMediaSessionsOwner`).
 */
class LiveHopPick : public Module {
public:
  /** The product's attach to one hop: its seat notice and take; `done` once it holds or failed. */
  using AttachFn = std::function<void(const LiveHopTry& hop, std::function<void(Roe<void>)> done)>;

  struct Hooks {
    AttachFn attach;
    /** Optional: once, when the ranking found hops to try (none: the walk ends at once, with no failures). */
    std::function<void()> walking;
    /** Optional: just before each attach (the product's words, a self hop's record). */
    std::function<void(const LiveHopTry& hop)> trying;
  };

  /**
   * How a walk ended: the hop that holds, or none with each tried hop's failure (empty: there was none to try).
   * `stale`: the relay path moved to another generation meanwhile, so the walk stopped without a verdict.
   */
  struct Result {
    std::optional<LiveHopTry> picked;
    std::vector<std::string> failures;
    /** Relays whose question failed and that the walk did not come to: this device could not take them either. */
    std::vector<std::string> passed_over;
    bool stale = false;
  };
  using Done = std::function<void(Result)>;

  LiveHopPick(const LiveHopRelayDeps& deps, const LiveHopRanking& ranking, LiveHopQuestions& questions,
              LiveRelayPath& path);

  void SetOutbox(OwnerOutbox<LiveHopPickEvent> outbox) { outbox_ = std::move(outbox); }

  /** This device's peer id on its relay client (empty when it has none). */
  std::string LocalPeerId() const;

  /**
   * Rank the device's relays for `ask` (live's hop ranking, ordered for the peers' scope, then the named hop or the
   * planned one first) and walk them in order; `done` once a hop holds, all failed, or the path moved on.
   */
  void Walk(const LiveHopAsk& ask, Hooks hooks, Done done);

  void Handle(LiveHopPickEvent& event);

private:
  struct Candidate;
  struct Walking;
  std::vector<Candidate> Rank(const LiveHopAsk& ask) const;
  /** The hop to try now goes to `walk.trying`; false: the one whose turn it is has not answered yet. */
  bool TakeNext(Walking& walk);
  /** The same for the turn of the person's own nodes, which are at the front. */
  bool TakeOwnNode(Walking& walk);
  void Try(const std::shared_ptr<Walking>& walk);
  void Attach(const std::shared_ptr<Walking>& walk);
  void OnAttached(const std::shared_ptr<Walking>& walk, const LiveHopTry& hop, Roe<void> attached);
  /** `walk.trying` came to nothing, for `detail`. */
  void Failed(Walking& walk, std::string detail);
  void End(Walking& walk);
  /** `step` as the pick's next event, never inside the flow that reported it. */
  void Next(std::function<void()> step);

  const LiveHopRelayDeps& deps_;
  const LiveHopRanking& ranking_;
  LiveHopQuestions& questions_;
  LiveRelayPath& path_;
  OwnerOutbox<LiveHopPickEvent> outbox_;
  OwnerSteps steps_;
};

} // namespace pp::live
