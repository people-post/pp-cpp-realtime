#pragma once

#include "common/Error.h"
#include "common/Module.h"
#include "common/runtime/OwnerOutbox.h"
#include "live/LiveHopTypes.h"
#include "live/LiveIds.h"
#include "mesh/l4/media_relay/MediaRelayErr.h"
#include "mesh/l4/media_relay/MediaRelayTypes.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <variant>
#include <vector>
#include "live/types/Names.h"

namespace pp::live {

struct LiveHopRelayDeps;

/** What a relay said to the group's owner. */
enum class LiveHopAnswer {
  NotAsked,
  /** Asked, and its time is not over. */
  Open,
  /** It would carry the group. */
  Good,
  /** It refused, could not be reached, said nothing in its time, or asks what the caller does not take. */
  Failed,
};

namespace live_hop_question_event {
/** A relay answered, or could not be asked (from a worker / I/O). */
struct Answered {
  LiveSessionId session;
  std::string hop_peer_id;
  uint64_t round = 0;
  /** The relay's terms; none: `error` says why. */
  std::optional<mesh::MediaRelayQuote> quote;
  std::string error;
};
/** The time of the questions asked in `round` is over. */
struct TimeOver {
  LiveSessionId session;
  uint64_t round = 0;
};
} // namespace live_hop_question_event

using LiveHopQuestionEvent = std::variant<live_hop_question_event::Answered, live_hop_question_event::TimeOver>;

/**
 * Quote `hop` for a group in `session`, over the reach steps of a real attach; `done` runs on a worker or the I/O.
 * `stated`: its address is another participant's word (`MediaRelayAttachRequest::hop_multiaddr_stated`).
 */
void QuoteHopForGroup(const LiveHopRelayDeps& deps, const LiveSessionId& session, const LivePlannedHop& hop,
                      std::function<void(mesh::MediaRelayRoe<mesh::MediaRelayQuote>)> done, bool stated = false);

/**
 * V071 § 4: what a group's owner asked the relays it may use, and what they said: a quote each, no seat taken. The
 * questions of one `Ask` run at once and end together after `kHopQuestionTime`: what is open then has failed. An answer
 * decides one thing, where a pick tries that relay (LiveHopPick). Passive; per session, and bounded. Owner only.
 */
class LiveHopQuestions : public Module {
public:
  using QuoteGate = std::function<Roe<void>(const mesh::MediaRelayQuote&)>;

  LiveHopQuestions();

  void SetMediaRelayDeps(const LiveHopRelayDeps* deps) { deps_ = deps; }
  void SetOutbox(OwnerOutbox<LiveHopQuestionEvent> outbox) { outbox_ = std::move(outbox); }
  void Handle(LiveHopQuestionEvent& event);

  /** Ask each of `hops` that `session` has not asked yet. */
  void Ask(const LiveSessionId& session, const std::vector<LivePlannedHop>& hops);
  /** What `hop` said; with `gate`, terms it refuses count as Failed. */
  LiveHopAnswer Of(const LiveSessionId& session, const std::string& hop_peer_id, const QuoteGate& gate = {}) const;
  /** `wake` once, when a question of `session` has ended or its questions are forgotten; now, when it asked none. */
  void WhenOneEnds(const LiveSessionId& session, std::function<void()> wake);
  /** What was asked for `session` counts no more: its pick is over, or its media stopped. */
  void Forget(const LiveSessionId& session);

private:
  struct Question {
    uint64_t round = 0;
    LiveHopAnswer answer = LiveHopAnswer::Open;
    mesh::MediaRelayQuote quote;
  };
  struct Asked {
    std::map<std::string, Question> hops;
    std::vector<std::function<void()>> waiting;
    uint64_t last_round = 0;
  };

  void OnAnswered(live_hop_question_event::Answered& answer);
  void OnTimeOver(const live_hop_question_event::TimeOver& over);
  static void Wake(Asked& asked);

  const LiveHopRelayDeps* deps_ = nullptr;
  std::map<LiveSessionId, Asked> sessions_;
  uint64_t round_ = 0;
  OwnerOutbox<LiveHopQuestionEvent> outbox_;
};

/** A quote's usual time, and all that a question gets, its way to the relay included. */
inline constexpr std::chrono::milliseconds kHopQuestionTime{5000};

} // namespace pp::live
