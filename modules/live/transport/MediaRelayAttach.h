#pragma once

#include "mesh/connectivity/MeshMediaRelay.h"
#include "mesh/l4/media_relay/client/IMediaRelayClient.h"
#include "mesh/l4/media_relay/MediaRelayTypes.h"
#include "mesh/reach/MeshReachPorts.h"
#include "mesh/types/MeshExecutors.h"
#include "common/Lifetime.h"

#include "common/Error.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
namespace pp::live {

struct MediaRelayAttachRequest {
  std::string hop_peer_id;
  /** Dial hint; registered as the hop's endpoint (and its backoff cleared) when it is a whole address that names the hop. */
  std::string hop_multiaddr;
  /**
   * `hop_multiaddr` is another participant's word, not this device's own: an IP address is booked behind what the dial
   * book holds for the hop, for this attach or quote alone and 60 s at most (`IDialRegistry::BookBehind`), and the
   * hop's backoff stays. A booking refused is no failure: the attach goes on with what the dial book holds. While
   * this request has a booking, whatever is booked for the hop is a way to it; with none, what another question booked
   * is no way of this one's.
   */
  bool hop_multiaddr_stated = false;
  /** Opaque session id / auth for AcceptAndAttach (a call id today). */
  std::string session_id;
  std::string auth;
  /** Built by the caller (participants, bandwidth wants) — policy, not mechanism. */
  mesh::MediaRelayQuoteRequest quote;
  /** The time the quote and the attach have together (0: each its own usual time). */
  std::chrono::milliseconds within{0};
};

struct MediaRelayAttachHooks {
  /** Gate a quote before accepting it (e.g. pricing). Empty = accept any ok quote; a refusal is `QuoteDeclined`. */
  std::function<Roe<void>(const mesh::MediaRelayQuote& quote)> accept_quote;
  /** Checked after the quote, before AcceptAndAttach; false aborts ("attach aborted"). */
  std::function<bool()> still_wanted;
  /** Frame sink handed to AcceptAndAttach — runs on the mesh IO thread; caller decrypts. */
  std::function<void(mesh::MediaDataFrame)> on_frame;
};

struct MediaRelayAttached {
  std::string hop_peer_id;
  std::string quote_id;
  /** Granted uplink from the quote (feeds the caller's adaptation). */
  int64_t a_up_bps = 0;
  /** The video levels the relay carries for this participant (publish exactly these). */
  std::vector<uint8_t> video_levels;
};

/**
 * Attach to a remote `media_relay` hop as a client: make the hop's service dialable (register the
 * hint; service reach when not dialable), quote, gate the quote, AcceptAndAttach. Stateless and feature-neutral: what
 * to do with the attached session (start media, subscribe, fan-out) and how to recover from loss stay with the caller.
 *
 * Threading: continues on the mesh's `work` executor after service reach (off the IO strand) and completes
 * on whatever thread the relay client completes on — callers hop to their own thread.
 */
void AttachToMediaRelayAsync(const mesh::MediaRelayReachPorts& ports, MediaRelayAttachRequest request,
                             MediaRelayAttachHooks hooks,
                             std::function<void(mesh::MediaRelayRoe<MediaRelayAttached>)> on_done);

/**
 * Quote only — the same reach steps as `AttachToMediaRelayAsync` (register the hint, service reach
 * when not dialable), then a quote, no AcceptAndAttach. A reachability / capacity probe (an
 * invitee checks the planned hop while ringing). Completes on whatever thread the relay client does.
 */
void QuoteMediaRelayAsync(const mesh::MediaRelayReachPorts& ports, MediaRelayAttachRequest request,
                          std::function<void(mesh::MediaRelayRoe<mesh::MediaRelayQuote>)> on_done);

} // namespace pp::live
