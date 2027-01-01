#include "live/transport/MediaRelayAttach.h"
#include "live/transport/RelayAddress.h"

#include "common/Logger.h"
#include "common/LogText.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <utility>
namespace pp::live {
namespace {

constexpr int kQuoteTimeoutMs = 5000;
constexpr int kAttachTimeoutMs = 8000;

using Clock = std::chrono::steady_clock;

/** A step's own time, or what is left of `within` when that is less (0: no such bound). */
int StepTimeoutMs(const int own_ms, const std::chrono::milliseconds within, const Clock::time_point began) {
  if (within.count() <= 0) {
    return own_ms;
  }
  const auto left = within - std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - began);
  return static_cast<int>(std::clamp<int64_t>(left.count(), 0, own_ms));
}

logging::Logger& AttachLog() {
  static logging::Logger log = logging::getLogger("MediaRelayAttach");
  return log;
}

using Err = mesh::MediaRelayErr;
using Failure = mesh::MediaRelayFailure;

Failure PortsGoneError() {
  return Failure::Of(Err::Aborted, "mesh media stopped");
}

Failure HopNotDialable() {
  return Failure::Of(Err::HopNoEndpoint, "hop not dialable");
}

/** The dial book has a way to the hop: an address of its own, or any booked for it while this request `booked` one. */
bool IsDialable(const mesh::MediaRelayReachPorts& ports, const MediaRelayAttachRequest& request, const bool booked) {
  return booked ? ports.dial->IsDialable(request.hop_peer_id) : ports.dial->IsDialableByOwnAddress(request.hop_peer_id);
}

void QuoteThenAttach(mesh::MediaRelayReachPorts ports, MediaRelayAttachRequest request, const bool booked,
                     MediaRelayAttachHooks hooks,
                     std::function<void(mesh::MediaRelayRoe<MediaRelayAttached>)> on_done) {
  if (!ports.Live()) {
    on_done(PortsGoneError());
    return;
  }
  if (!IsDialable(ports, request, booked)) {
    on_done(HopNotDialable());
    return;
  }
  const std::string hop = request.hop_peer_id;
  const mesh::MediaRelayQuoteRequest quote_request = request.quote;
  const Clock::time_point began = Clock::now();
  const int quote_timeout_ms = StepTimeoutMs(kQuoteTimeoutMs, request.within, began);
  ports.relay->RequestQuoteAsync(
      hop, quote_request,
      [ports, request = std::move(request), hooks = std::move(hooks), on_done = std::move(on_done),
       began](mesh::MediaRelayRoe<mesh::MediaRelayQuote> quote) mutable {
        if (!quote) {
          on_done(quote.error());
          return;
        }
        if (!quote->ok) {
          on_done(Failure::Of(Err::BadReply, quote->error.empty() ? "quote not ok" : quote->error));
          return;
        }
        if (hooks.accept_quote) {
          if (auto accepted = hooks.accept_quote(*quote); !accepted) {
            AttachLog().info << "quote not accepted hop=" << logging::LogId(request.hop_peer_id)
                             << " rate=" << quote->rate << " err=" << accepted.error().message;
            on_done(Failure::Of(Err::QuoteDeclined, accepted.error().message));
            return;
          }
        }
        if (hooks.still_wanted && !hooks.still_wanted()) {
          on_done(Failure::Of(Err::Aborted, "attach aborted"));
          return;
        }
        if (!ports.Live()) {
          on_done(PortsGoneError());
          return;
        }
        const int attach_timeout_ms = StepTimeoutMs(kAttachTimeoutMs, request.within, began);
        if (attach_timeout_ms <= 0) {
          on_done(Failure::Of(Err::Timeout, "no time left to attach"));
          return;
        }
        MediaRelayAttached attached;
        attached.hop_peer_id = request.hop_peer_id;
        attached.quote_id = quote->quote_id;
        attached.a_up_bps = quote->a_up_bps;
        attached.video_levels = quote->video_levels;
        ports.relay->AcceptAndAttachAsync(
            request.hop_peer_id, attached.quote_id, request.session_id, request.auth, std::move(hooks.on_frame),
            [attached, on_done = std::move(on_done)](mesh::MediaRelayRoe<mesh::MediaRelayAttachResult> result) mutable {
              if (!result) {
                on_done(result.error());
                return;
              }
              if (!result->ok) {
                on_done(Failure::Of(Err::BadReply, result->error.empty() ? "attach not ok" : result->error));
                return;
              }
              AttachLog().info << "AcceptAndAttach ok hop=" << logging::LogId(attached.hop_peer_id)
                               << " quote=" << logging::LogId(attached.quote_id);
              on_done(std::move(attached));
            },
            attach_timeout_ms);
      },
      quote_timeout_ms);
}

/** The request's address is booked behind the dial book, and not registered. */
bool IsBookedBehind(const MediaRelayAttachRequest& request) {
  return request.hop_multiaddr_stated && IsIpAddress(request.hop_multiaddr);
}

/**
 * A stated address, booked behind what the dial book holds for the hop until `on_done` is called or dropped. True: it
 * is.
 */
template <typename Result>
bool BookUntilDone(const mesh::MediaRelayReachPorts& ports, const MediaRelayAttachRequest& request,
                   std::function<void(Result)>& on_done) {
  if (!IsBookedBehind(request)) {
    return false;
  }
  auto booked =
      ports.dial->BookBehind(request.hop_peer_id, request.hop_multiaddr, mesh::IDialRegistry::kBookBehindMost);
  if (!booked) {
    AttachLog().info << "stated address not booked hop=" << logging::LogId(request.hop_peer_id)
                     << " err=" << booked.error().message;
    return false;
  }
  on_done = [booking = std::make_shared<mesh::DialBooking>(std::move(*booked)),
             told = std::move(on_done)](Result result) {
    booking->End(); // what the peer's link stands at stays in the dial book
    told(std::move(result));
  };
  return true;
}

/**
 * Register the hop hint and make its service reachable (circuit when not dialable), then `next` off
 * the IO strand. Registration is posted to Amp IO: quoting right after it would find no endpoint.
 */
void ReachHopService(const mesh::MediaRelayReachPorts& ports, const MediaRelayAttachRequest& request, const bool booked,
                     std::function<void()> next) {
  if (!IsBookedBehind(request) && IsAddressOfRelay(request.hop_multiaddr, request.hop_peer_id)) {
    (void)ports.dial->RegisterEndpoint(request.hop_peer_id, request.hop_multiaddr);
    ports.dial->ClearDialBackoff(request.hop_peer_id);
  }
  if (!IsDialable(ports, request, booked) && ports.service_reach) {
    // Service reach finishes on Amp IO; quote / attach take the relay client's lock, so continue on
    // the mesh's `work` executor, not the IO strand.
    ports.service_reach->TryEnsureHopReachableAsync(
        request.hop_peer_id, [work = ports.work, next = std::move(next)](mesh::CircuitReachRoe) mutable {
          mesh::PostOrRun(work, std::move(next));
        });
    return;
  }
  next();
}

} // namespace

void AttachToMediaRelayAsync(const mesh::MediaRelayReachPorts& ports, MediaRelayAttachRequest request,
                             MediaRelayAttachHooks hooks,
                             std::function<void(mesh::MediaRelayRoe<MediaRelayAttached>)> on_done) {
  if (!on_done) {
    return;
  }
  if (!ports.relay || !ports.dial) {
    on_done(Failure::Of(Err::NotStarted, "media_relay not available"));
    return;
  }
  if (request.hop_peer_id.empty()) {
    on_done(Failure::Of(Err::BadRequest, "missing hop_peer_id"));
    return;
  }
  const bool booked = BookUntilDone(ports, request, on_done);
  const MediaRelayAttachRequest reach_request = request;
  ReachHopService(
      ports, reach_request, booked,
      [ports, request = std::move(request), booked, hooks = std::move(hooks), on_done = std::move(on_done)]() mutable {
        QuoteThenAttach(ports, std::move(request), booked, std::move(hooks), std::move(on_done));
      });
}

void QuoteMediaRelayAsync(const mesh::MediaRelayReachPorts& ports, MediaRelayAttachRequest request,
                          std::function<void(mesh::MediaRelayRoe<mesh::MediaRelayQuote>)> on_done) {
  if (!on_done) {
    return;
  }
  if (!ports.relay || !ports.dial) {
    on_done(Failure::Of(Err::NotStarted, "media_relay not available"));
    return;
  }
  if (request.hop_peer_id.empty()) {
    on_done(Failure::Of(Err::BadRequest, "missing hop_peer_id"));
    return;
  }
  const bool booked = BookUntilDone(ports, request, on_done);
  const MediaRelayAttachRequest reach_request = request;
  ReachHopService(ports, reach_request, booked,
                  [ports, request = std::move(request), booked, on_done = std::move(on_done)]() mutable {
                    if (!ports.Live()) {
                      on_done(PortsGoneError());
                      return;
                    }
                    if (!IsDialable(ports, request, booked)) {
                      on_done(HopNotDialable());
                      return;
                    }
                    ports.relay->RequestQuoteAsync(request.hop_peer_id, request.quote, std::move(on_done),
                                                   kQuoteTimeoutMs);
                  });
}

} // namespace pp::live
