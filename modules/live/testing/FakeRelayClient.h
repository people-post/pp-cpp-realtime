#pragma once

#include "mesh/l4/media_relay/client/IMediaRelayClient.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include "live/types/Names.h"

namespace pp::live::live_testing {

/** One device's relay client as a test scripts it: each answer set, each ask kept, the frames sent and handed back. */
class FakeMediaRelayClient final : public mesh::IMediaRelayClient {
public:
  Roe<std::string> LocalPeerIdBase58() const override { return local_peer_id; }

  bool IsStarted() const override { return started; }

  mesh::MediaRelayRoe<mesh::MediaRelayQuote> RequestQuote(const std::string& hop_peer_key,
                                                          const mesh::MediaRelayQuoteRequest& request,
                                                          int /*timeout_ms*/) override {
    ++quote_calls;
    std::this_thread::sleep_for(quote_takes);
    last_quote_hop = hop_peer_key;
    ++quotes_by_hop[hop_peer_key];
    last_quote_session = request.session_id;
    last_quote = request;
    if (!quote_ok || refusing_hops.contains(hop_peer_key)) {
      return mesh::MediaRelayFailure::Of(mesh::MediaRelayErr::Generic, quote_error);
    }
    mesh::MediaRelayQuote q;
    q.ok = true;
    q.quote_id = "quote-" + std::to_string(quote_calls);
    q.a_up_bps = quote_up_bps;
    q.rate = quote_rate;
    q.pricing_mode = quote_rate > 0 ? "paid" : "volunteer";
    return q;
  }

  void RequestQuoteAsync(const std::string& hop_peer_key, const mesh::MediaRelayQuoteRequest& request,
                         std::function<void(mesh::MediaRelayRoe<mesh::MediaRelayQuote>)> on_done,
                         int timeout_ms) override {
    if (!hold_quotes) {
      on_done(RequestQuote(hop_peer_key, request, timeout_ms));
      return;
    }
    held_quotes[hop_peer_key] = [this, hop_peer_key, request, timeout_ms, on_done = std::move(on_done)]() {
      on_done(RequestQuote(hop_peer_key, request, timeout_ms));
    };
  }
  /** `hop` answers the quote it holds, as `RequestQuote` would now; false: it was not asked. */
  bool AnswerQuote(const std::string& hop) {
    auto held = held_quotes.extract(hop);
    if (held.empty()) {
      return false;
    }
    held.mapped()();
    return true;
  }
  /** The upload each quote allows. */
  int64_t quote_up_bps = 64'000;
  /** At least this long passes in each quote. */
  std::chrono::milliseconds quote_takes{0};
  /** Keep each quote asked for until the test answers it. */
  bool hold_quotes = false;
  std::map<std::string, std::function<void()>> held_quotes;

  mesh::MediaRelayRoe<mesh::MediaRelayAttachResult> AcceptAndAttach(
      const std::string& hop_peer_key, const std::string& /*quote_id*/, const std::string& session_id,
      const std::string& auth, std::function<void(mesh::MediaDataFrame)> /*on_frame*/, int timeout_ms) override {
    ++attach_calls;
    last_attach_timeout_ms = timeout_ms;
    last_attach_hop = hop_peer_key;
    last_attach_session = session_id;
    last_attach_auth = auth;
    if (!attach_ok) {
      return mesh::MediaRelayFailure::Of(mesh::MediaRelayErr::Generic, attach_error);
    }
    if (before_accept_done) {
      before_accept_done();
    }
    attached_ = true;
    mesh::MediaRelayAttachResult r;
    r.ok = true;
    r.session_token = "tok";
    return r;
  }

  void StartClientFrameReader() override { ++reader_starts; }
  double PathPressure() const override { return path_pressure.load(); }
  /** What PathPressure reports (the hop's drop pressure, V032). */
  std::atomic<double> path_pressure{0.0};

  uint64_t AddClientTransportLostObserver(std::function<void(mesh::MediaRelayClientLoss)> observer) override {
    session_end_observers[next_observer_token] = std::move(observer);
    return next_observer_token++;
  }
  void RemoveClientTransportLostObserver(uint64_t token) override { session_end_observers.erase(token); }

  void FireSessionEnd(mesh::MediaRelayClientLoss loss = mesh::MediaRelayClientLoss::TransportLost) {
    for (const auto& [token, observer] : session_end_observers) {
      (void)token;
      observer(loss);
    }
  }

  mesh::MediaRelayRoe<mesh::MediaRelayAttachResult> AttachAsLocalHop(
      const std::string& /*session_id*/, std::function<void(mesh::MediaDataFrame)> on_frame) override {
    ++local_hop_calls;
    frames_to_us = std::move(on_frame);
    if (!local_hop_ok) {
      return mesh::MediaRelayFailure::Of(mesh::MediaRelayErr::Generic, local_hop_error);
    }
    attached_ = true;
    local_hop_attached_ = true;
    mesh::MediaRelayAttachResult r;
    r.ok = true;
    r.session_token = "local-tok";
    return r;
  }

  mesh::MediaRelayRoe<void> Subscribe(uint32_t stream_id, uint16_t channel_id) override {
    // Product relay Subscribe is thread-safe (coordinator mutex) and is called from the calls owner
    // and relay paths — the fake must be too (ASan double-free in the vector otherwise).
    std::lock_guard lock(subscribe_mu);
    subscribed_streams.push_back(stream_id);
    subscribed_channels.push_back(channel_id);
    return {};
  }
  mesh::MediaRelayRoe<void> Unsubscribe(uint32_t /*stream_id*/, uint16_t /*channel_id*/) override { return {}; }
  mesh::MediaRelayRoe<void> SendFrame(const mesh::MediaDataFrame& frame) override {
    std::lock_guard lock(sent_mu); // the engine's capture thread sends
    sent_frames.push_back(frame);
    return {};
  }
  /** The frames sent from `from` on (the engine's capture thread is still sending). */
  std::vector<mesh::MediaDataFrame> SentFrames(const size_t from = 0) {
    std::lock_guard lock(sent_mu);
    return {sent_frames.begin() + static_cast<std::ptrdiff_t>(std::min(from, sent_frames.size())), sent_frames.end()};
  }
  void Detach() override {
    attached_ = false;
    local_hop_attached_ = false;
    ++detach_calls;
  }
  bool IsAttached() const override { return attached_; }
  bool IsLocalHopAttached() const override { return local_hop_attached_; }

  std::string local_peer_id = "12D3KooWLocal";
  bool started = true;
  bool quote_ok = true;
  /** Relays that answer and refuse the quote. */
  std::set<std::string> refusing_hops;
  double quote_rate = 0.0;
  bool attach_ok = true;
  bool local_hop_ok = true;
  std::string quote_error = "media-relay stream open failed: protocol not supported";
  std::string attach_error = "attach failed";
  std::string local_hop_error = "local hop failed";
  int quote_calls = 0;
  int attach_calls = 0;
  int local_hop_calls = 0;
  int detach_calls = 0;
  int reader_starts = 0;
  std::string last_quote_hop;
  std::map<std::string, int> quotes_by_hop;
  std::string last_quote_session;
  mesh::MediaRelayQuoteRequest last_quote;
  std::string last_attach_hop;
  int last_attach_timeout_ms = 0;
  std::string last_attach_session;
  std::string last_attach_auth;
  bool local_hop_attached_ = false;
  std::mutex subscribe_mu;
  std::vector<uint32_t> subscribed_streams;
  /** Where the local hop hands the frames it forwards to us (AttachAsLocalHop). */
  std::function<void(mesh::MediaDataFrame)> frames_to_us;
  std::vector<uint16_t> subscribed_channels;
  std::mutex sent_mu;
  std::vector<mesh::MediaDataFrame> sent_frames;
  std::map<uint64_t, std::function<void(mesh::MediaRelayClientLoss)>> session_end_observers;
  uint64_t next_observer_token = 1;
  std::function<void()> before_accept_done;

private:
  bool attached_ = false;
};

} // namespace pp::live::live_testing
