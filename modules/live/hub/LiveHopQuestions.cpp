#include "live/hub/LiveHopQuestions.h"

#include "live/hub/LiveHopRelayDeps.h"
#include "live/transport/MediaRelayAttach.h"

#include "common/LogText.h"

#include <algorithm>
#include <type_traits>
#include <utility>
#include "live/types/Names.h"

namespace pp::live {

namespace {

/** One ringing / group call at a time in practice: keep the per-session map bounded. */
constexpr size_t kMaxTrackedSessions = 4;

} // namespace

void QuoteHopForGroup(const LiveHopRelayDeps& deps, const LiveSessionId& session, const LivePlannedHop& hop,
                      std::function<void(mesh::MediaRelayRoe<mesh::MediaRelayQuote>)> done, const bool stated) {
  MediaRelayAttachRequest request;
  request.hop_peer_id = hop.peer_id;
  request.hop_multiaddr = hop.multiaddr;
  request.hop_multiaddr_stated = stated;
  request.session_id = session;
  request.quote.session_id = session;
  request.quote.participants = 3; // a group is what this hop would serve
  QuoteMediaRelayAsync(deps.AttachPorts(), std::move(request), std::move(done));
}

LiveHopQuestions::LiveHopQuestions() {
  redirectLogger("LiveHopQuestions");
}

void LiveHopQuestions::Handle(LiveHopQuestionEvent& event) {
  std::visit(
      [this](auto& e) {
        using E = std::decay_t<decltype(e)>;
        if constexpr (std::is_same_v<E, live_hop_question_event::Answered>) {
          OnAnswered(e);
        } else if constexpr (std::is_same_v<E, live_hop_question_event::TimeOver>) {
          OnTimeOver(e);
        } else {
          static_assert(!sizeof(E), "handle every LiveHopQuestionEvent");
        }
      },
      event);
}

void LiveHopQuestions::Ask(const LiveSessionId& session, const std::vector<LivePlannedHop>& hops) {
  if (!deps_ || !deps_->relay || !outbox_.IsBound() || session.empty()) {
    return; // no answer could come back: it stays not asked, and a pick waits for nothing
  }
  if (sessions_.size() >= kMaxTrackedSessions && !sessions_.contains(session)) {
    Forget(std::min_element(sessions_.begin(), sessions_.end(), [](const auto& a, const auto& b) {
             return a.second.last_round < b.second.last_round;
           })->first);
  }
  const uint64_t round = ++round_;
  Asked& asked = sessions_[session];
  asked.last_round = round;
  std::vector<LivePlannedHop> asking;
  for (const LivePlannedHop& hop : hops) {
    if (!hop.peer_id.empty() && asked.hops.try_emplace(hop.peer_id, Question{.round = round}).second) {
      asking.push_back(hop);
    }
  }
  if (asking.empty()) {
    return;
  }
  log().info << "asking relays for a group session=" << pp::logging::LogId(session) << " relays=" << asking.size();
  (void)outbox_.After(kHopQuestionTime, live_hop_question_event::TimeOver{session, round});
  for (const LivePlannedHop& hop : asking) {
    // Edge: the quote answers on a worker / I/O — it only reports.
    QuoteHopForGroup(
        *deps_, session, hop,
        [outbox = outbox_, session, round, peer_id = hop.peer_id](mesh::MediaRelayRoe<mesh::MediaRelayQuote> quote) {
          live_hop_question_event::Answered answer{session, peer_id, round, std::nullopt, {}};
          if (!quote) {
            answer.error = quote.error().message;
          } else if (!quote->ok) {
            answer.error = quote->error.empty() ? "quote not ok" : quote->error;
          } else {
            answer.quote = std::move(*quote);
          }
          outbox.Emit(std::move(answer));
        });
  }
}

LiveHopAnswer LiveHopQuestions::Of(const LiveSessionId& session, const std::string& hop_peer_id,
                                   const QuoteGate& gate) const {
  const auto asked = sessions_.find(session);
  if (asked == sessions_.end()) {
    return LiveHopAnswer::NotAsked;
  }
  const auto question = asked->second.hops.find(hop_peer_id);
  if (question == asked->second.hops.end()) {
    return LiveHopAnswer::NotAsked;
  }
  if (question->second.answer == LiveHopAnswer::Good && gate && !gate(question->second.quote)) {
    return LiveHopAnswer::Failed;
  }
  return question->second.answer;
}

void LiveHopQuestions::WhenOneEnds(const LiveSessionId& session, std::function<void()> wake) {
  const auto asked = sessions_.find(session);
  if (asked == sessions_.end()) {
    wake(); // nothing asked: nothing to wait for
    return;
  }
  asked->second.waiting.push_back(std::move(wake));
}

void LiveHopQuestions::Forget(const LiveSessionId& session) {
  if (auto asked = sessions_.extract(session); !asked.empty()) {
    Wake(asked.mapped());
  }
}

void LiveHopQuestions::OnAnswered(live_hop_question_event::Answered& answer) {
  const auto asked = sessions_.find(answer.session);
  if (asked == sessions_.end()) {
    return;
  }
  const auto question = asked->second.hops.find(answer.hop_peer_id);
  if (question == asked->second.hops.end() || question->second.round != answer.round ||
      question->second.answer != LiveHopAnswer::Open) {
    return; // of questions since forgotten, or after its time
  }
  question->second.answer = answer.quote ? LiveHopAnswer::Good : LiveHopAnswer::Failed;
  if (answer.quote) {
    question->second.quote = std::move(*answer.quote);
  }
  log().info << "relay answered session=" << pp::logging::LogId(answer.session)
             << " hop=" << pp::logging::LogId(answer.hop_peer_id) << " ok=" << (answer.quote ? 1 : 0)
             << (answer.quote ? "" : " err=" + answer.error);
  Wake(asked->second);
}

void LiveHopQuestions::OnTimeOver(const live_hop_question_event::TimeOver& over) {
  const auto asked = sessions_.find(over.session);
  if (asked == sessions_.end()) {
    return;
  }
  bool ended = false;
  for (auto& [hop, question] : asked->second.hops) {
    if (question.round == over.round && question.answer == LiveHopAnswer::Open) {
      question.answer = LiveHopAnswer::Failed;
      ended = true;
      log().info << "relay did not answer in time session=" << pp::logging::LogId(over.session)
                 << " hop=" << pp::logging::LogId(hop);
    }
  }
  if (ended) {
    Wake(asked->second);
  }
}

void LiveHopQuestions::Wake(Asked& asked) {
  for (const std::function<void()>& wake : std::exchange(asked.waiting, {})) {
    wake();
  }
}

} // namespace pp::live
