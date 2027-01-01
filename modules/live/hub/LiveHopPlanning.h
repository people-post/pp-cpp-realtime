#pragma once

#include "common/Module.h"
#include "live/hub/LiveHopPlan.h"
#include "live/hub/LiveHopQuestions.h"
#include "live/LiveHopTypes.h"
#include "live/LiveIds.h"
#include "live/hub/LiveHopRanking.h"
#include "common/runtime/OwnerOutbox.h"
#include "live/hub/LiveHopRelayDeps.h"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <variant>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "live/types/Names.h"

namespace pp::live {

/** Hop planning's own events (V050). */
namespace live_hop_planning_event {

/** A hop quote probe answered (from a worker / I/O); `round` names the invitation's probe round. */
struct ProbeAnswered {
  std::string call_id;
  uint64_t round = 0;
  std::string hop_peer_id;
  bool ok = false;
  std::string error;
};

} // namespace live_hop_planning_event

using LiveHopPlanningEvent = std::variant<live_hop_planning_event::ProbeAnswered, LiveHopQuestionEvent>;

/**
 * V050 group hop planning: the initiator plans one hop for everyone it invites; each invitee probes
 * it (and a couple of other ranked hops) while invited and reports in its answer; at the first
 * group migrate the plan is kept, adjusted once, or the joiner refused; later hop hints skip hops a
 * member reported unreachable. Per-call state is bounded (one ringing / group call in practice).
 * Calls owner.
 */
class LiveHopPlanning : public Module {
public:
  /** At the first group migrate. */
  struct JoinOutcome {
    enum class Action {
      Proceed,
      /** No hop every participant reaches: refuse the joiner (no migration now). */
      RefuseJoiner,
    };
    Action action = Action::Proceed;
    /** The one adjustment: the group's new planned hop, for the caller to record on the session. */
    std::optional<LivePlannedHop> adjusted_plan;
    /** The joiner is refused because it cannot use a node of our person's, on which the call is (V071 § 3). */
    bool joiner_cannot_use_own_node = false;
  };

  /** The hop a session was planned on, as its product recorded it (none: no plan). */
  using PlannedHopOf = std::function<std::optional<LivePlannedHop>(const LiveSessionId& session)>;

  LiveHopPlanning(PlannedHopOf planned_hop, const LiveHopRanking& ranking);

  void SetMediaRelayDeps(const LiveHopRelayDeps* deps) {
    deps_ = deps;
    questions_.SetMediaRelayDeps(deps);
  }
  /** Where planning reports what relays answered (its parent binds it). */
  void SetOutbox(OwnerOutbox<LiveHopPlanningEvent> outbox);
  /** An answer it reported, back from the calls owner's queue. */
  void Handle(LiveHopPlanningEvent& event);

  /**
   * The hop to plan for everyone the initiator invites (joined or not) — same ranking as SoftMigrate
   * PickHop with the scope inferred from the invitees (unknown → Wide → org seed). No quote, no
   * attach. nullopt when no candidate.
   */
  std::optional<LivePlannedHop> Plan(const std::vector<std::string>& invitees, const std::string& local_identity) const;
  /**
   * Initiator, just after it planned and placed the call (V071 § 4): ask the planned hop, the next two of its order and
   * its person's own nodes whether they would carry the group. What they say moves their place in the pick.
   */
  void AskWhileRinging(const std::string& call_id, const std::vector<std::string>& invitees,
                       const std::string& local_identity);
  /** The initiator's questions and their answers: each session's pick reads them. */
  LiveHopQuestions& Questions() { return questions_; }
  /**
   * Invitee, ringing: quote the planned hop and up to two other ranked hops; the results feed
   * `ReportForAccept`. A private planned-hop MA off our LAN is not asked (the same rule a guest applies
   * to a seat notice). No-op without a planned hop.
   *
   * `inside_audience`: `inviter` is one this device may be reached by directly. For one who is not, what is asked does
   * not depend on the plan: the two hops this device ranks best, where it has them itself. The planned one is asked only
   * if it is among those, its address in the invite is not used, and our answer says nothing of it if it was not.
   *
   * The plan is `inviter`'s word: an IP address this device does not itself have for the hop is booked behind what the dial
   * book holds while the quote runs, at most `kStatedAddressesPerInviter` at once for one inviter; past that the hop is
   * quoted without the address.
   */
  void ProbeInvite(const std::string& call_id, const std::string& inviter, bool inside_audience);
  static constexpr size_t kStatedAddressesPerInviter = 8;
  /**
   * Planned-hop reachability + reached hops for our answer (unknown while pending). A planned hop that was not asked is
   * unreachable if it is off our LAN now too; else it is unknown: the link that confirms our LAN may come up after the
   * invite.
   */
  LiveHopReport ReportForAccept(const std::string& call_id) const;
  /** Initiator: what a joiner reported in its answer. */
  void NoteAcceptReport(const std::string& call_id, const std::string& identity, const LiveHopReport& report);
  /** Initiator: `identity` could not attach to `hop`: out of its reach for as long as it stays in the call. */
  void NoteAttachFailed(const std::string& call_id, const std::string& identity, const std::string& hop);
  /**
   * Initiator: a pick or a move of ours ended on another relay, and `hop` had failed in it, tried or at its question
   * (V071 § 4): it is named to us in vain for the rest of the call. This is for what the mesh does not hold down: a relay
   * that answers and refuses.
   */
  void NoteMissedByUs(const std::string& call_id, const std::string& hop);
  /** Initiator: `identity` came into the call, not being in it: what it failed on in an earlier stay is forgotten. */
  void NoteNewStay(const std::string& call_id, const std::string& identity);

  /**
   * The first group migrate with these joined remotes: keep the planned hop, make the one adjustment
   * (the session's new planned hop, returned to be recorded), or refuse the joiner. Settled once per call.
   */
  JoinOutcome ResolveAtJoin(const std::string& call_id, const std::string& joiner_identity,
                            const std::vector<std::string>& joined_remotes);
  /**
   * Where `guest`, who failed on a hop, may meet the group: `hops` (in order) without those `guest` failed to attach to,
   * and those one of `others` reported unreachable or failed to attach to. An unknown one stays, and so does one the
   * group is on already (`group_is_on`), whatever the others said: that is no move. Nor does the group move to one that
   * this device cannot take itself: the mesh holds it down, a pick or a move of ours missed it, or it failed our
   * question and the pick did not come to it (NoteMissedByUs). Each failure takes a hop away, so the moves end; who left
   * or was refused is not in `others` and limits nobody. When `guest` failed on a node of our person's (`failed_hop`),
   * the group moves only to a durable relay or to one that somebody in the call has reached (V071 § 3).
   */
  std::vector<std::string> UsableForMove(const std::string& call_id, const std::string& guest,
                                         const std::vector<std::string>& others, const std::vector<std::string>& hops,
                                         const std::function<bool(const std::string& hop)>& group_is_on,
                                         const std::string& failed_hop = {}) const;
  /** The call's group hop is no longer settled (its media stopped). */
  void Forget(const std::string& call_id) {
    resolved_.erase(call_id);
    attach_failures_.erase(call_id);
    missed_by_us_.erase(call_id);
    questions_.Forget(call_id);
  }

private:
  /** `stated_by`: who stated the address (empty: this device has it itself). */
  void QuoteProbe(const std::string& call_id, const std::string& hop_peer_id, std::string hop_multiaddr,
                  const std::string& stated_by = {});
  /** A place among `inviter`'s stated addresses, held until the last copy goes; null when all are taken. */
  std::shared_ptr<void> TakeStatedPlace(const std::string& inviter);
  void OnProbeAnswered(const live_hop_planning_event::ProbeAnswered& answer);

  PlannedHopOf planned_hop_;
  const LiveHopRanking& ranking_;
  const LiveHopRelayDeps* deps_ = nullptr;
  /** Invitee: hop PeerId → quote ok (nullopt while in flight), per call. */
  std::unordered_map<std::string, std::map<std::string, std::optional<bool>>> probes_;
  std::unordered_map<std::string, std::string> probe_planned_hop_;
  /**
   * Invitee: the planned hop that was not asked, per call: this device might not dial it (`LiveHopRanking::GuestHopMa`)
   * when the invite came, or its inviter is outside the audience.
   */
  std::unordered_map<std::string, LivePlannedHop> not_asked_;
  /** Initiator: joiner identity → its accept report, per call. */
  std::unordered_map<std::string, std::map<std::string, LiveHopReport>> accept_reports_;
  /** Initiator: identity → the hops it failed to attach to in this stay, per call. */
  std::unordered_map<std::string, std::map<std::string, std::set<std::string>>> attach_failures_;
  /** Initiator: the hops a pick of ours missed or passed over as failed, per call; one pick notes 7 of those at most. */
  std::unordered_map<std::string, std::set<std::string>> missed_by_us_;
  /** Calls whose first group hop is settled (planned kept or the one adjustment made). */
  std::unordered_set<std::string> resolved_;
  /** Per call: the invite's probe round (an answer from an earlier round is stale). */
  std::unordered_map<std::string, uint64_t> probe_round_;
  /** Invitee: the quotes open at an address an inviter stated, per inviter (an ended one is gone). */
  std::unordered_map<std::string, std::vector<std::weak_ptr<void>>> stated_;
  LiveHopQuestions questions_;
  OwnerOutbox<LiveHopPlanningEvent> outbox_;
};

} // namespace pp::live
