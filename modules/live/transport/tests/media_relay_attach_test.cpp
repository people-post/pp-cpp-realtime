#include "live/transport/MediaRelayAttach.h"
#include "live/transport/RelayAddress.h"

#include <gtest/gtest.h>

#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace pp::live {
namespace {

constexpr const char* kHop = "12D3KooWRelayHop";
/** Where it is. */
constexpr const char* kAt = "/ip4/203.0.113.9/udp/1/adp/2/p2p/12D3KooWRelayHop";

class FakeDial final : public mesh::IDialRegistry {
public:
  Roe<void> RegisterEndpoint(const std::string& peer_key, const std::string& multiaddr) override {
    endpoints[peer_key] = multiaddr;
    return {};
  }
  bool IsDialable(const std::string& peer_key) const override {
    return endpoints.count(peer_key) > 0 || relay_routes.count(peer_key) > 0;
  }
  std::optional<std::string> PreferredMultiaddr(const std::string& peer_key) const override {
    if (auto it = endpoints.find(peer_key); it != endpoints.end()) {
      return it->second;
    }
    return std::nullopt;
  }
  void ClearDialBackoff(const std::string& /*peer_key*/) override { ++clear_backoff; }
  void AbortInflightDial(const std::string& /*peer_key*/) override {}
  void ClearPeerCircuitHop(const std::string& /*peer_key*/) override {}

  std::unordered_map<std::string, std::string> endpoints;
  std::unordered_set<std::string> relay_routes;
  int clear_backoff = 0;
};

/** Service reach: registers a protocol-keyed route (dialable) when `lands`. */
class FakeServiceReach final : public mesh::ICircuitHopReach {
public:
  explicit FakeServiceReach(FakeDial& dial) : dial_(dial) {}
  mesh::CircuitReachRoe TryEnsureHopReachable(const std::string& hop) override {
    ++calls;
    if (during_reach) {
      during_reach();
    }
    if (lands) {
      dial_.relay_routes.insert(hop);
      return {};
    }
    return mesh::CircuitReachFailure::Of(mesh::CircuitReachErr::NoRelays, "circuit hop reach failed");
  }
  mesh::CircuitReachRoe TryEnsurePeerReachable(const std::string& /*peer*/) override {
    return mesh::CircuitReachFailure::Of(mesh::CircuitReachErr::Generic, "unused");
  }

  bool lands = true;
  int calls = 0;
  /** Runs while the reach is outstanding (e.g. the mesh stops). */
  std::function<void()> during_reach;

private:
  FakeDial& dial_;
};

class FakeRelay final : public mesh::IMediaRelayClient {
public:
  Roe<std::string> LocalPeerIdBase58() const override { return std::string("12D3KooWLocal"); }
  bool IsStarted() const override { return true; }
  mesh::MediaRelayRoe<mesh::MediaRelayQuote> RequestQuote(const std::string& hop,
                                                          const mesh::MediaRelayQuoteRequest& request,
                                                          int timeout_ms) override {
    ++quotes;
    quote_timeout_ms = timeout_ms;
    std::this_thread::sleep_for(quote_takes);
    last_quote_hop = hop;
    last_quote = request;
    if (!quote_ok) {
      return mesh::MediaRelayFailure::Of(mesh::MediaRelayErr::HopBusy, "quote refused"); // as a hop's refusal arrives
    }
    mesh::MediaRelayQuote q;
    q.ok = true;
    q.quote_id = "q-1";
    q.a_up_bps = 32000;
    q.rate = rate;
    return q;
  }
  mesh::MediaRelayRoe<mesh::MediaRelayAttachResult> AcceptAndAttach(const std::string& hop, const std::string& quote_id,
                                                                    const std::string& session_id,
                                                                    const std::string& auth,
                                                                    std::function<void(mesh::MediaDataFrame)> on_frame,
                                                                    int timeout_ms) override {
    ++attaches;
    attach_timeout_ms = timeout_ms;
    last_attach = {hop, quote_id, session_id, auth};
    frame_sink = std::move(on_frame);
    if (!attach_ok) {
      return mesh::MediaRelayFailure::Of(mesh::MediaRelayErr::AuthFailed, "attach refused");
    }
    mesh::MediaRelayAttachResult r;
    r.ok = true;
    return r;
  }
  void StartClientFrameReader() override {}
  mesh::MediaRelayRoe<mesh::MediaRelayAttachResult> AttachAsLocalHop(
      const std::string&, std::function<void(mesh::MediaDataFrame)>) override {
    return mesh::MediaRelayFailure::Of(mesh::MediaRelayErr::Generic, "unused");
  }
  mesh::MediaRelayRoe<void> Subscribe(uint32_t, uint16_t) override { return {}; }
  mesh::MediaRelayRoe<void> Unsubscribe(uint32_t, uint16_t) override { return {}; }
  mesh::MediaRelayRoe<void> SendFrame(const mesh::MediaDataFrame&) override { return {}; }
  void Detach() override {}
  bool IsAttached() const override { return false; }
  bool IsLocalHopAttached() const override { return false; }

  struct AttachArgs {
    std::string hop, quote_id, session_id, auth;
  };
  bool quote_ok = true;
  bool attach_ok = true;
  double rate = 0.0;
  int quotes = 0;
  int attaches = 0;
  int quote_timeout_ms = 0;
  int attach_timeout_ms = 0;
  std::chrono::milliseconds quote_takes{0};
  std::string last_quote_hop;
  mesh::MediaRelayQuoteRequest last_quote;
  AttachArgs last_attach;
  std::function<void(mesh::MediaDataFrame)> frame_sink;
};

class MediaRelayAttachTest : public ::testing::Test {
protected:
  mesh::MediaRelayReachPorts Ports() {
    mesh::MediaRelayReachPorts p;
    p.relay = &relay_;
    p.dial = &dial_;
    p.service_reach = &reach_;
    return p;
  }
  static MediaRelayAttachRequest Request(const std::string& multiaddr = {}) {
    MediaRelayAttachRequest r;
    r.hop_peer_id = kHop;
    r.hop_multiaddr = multiaddr;
    r.session_id = "session-1";
    r.auth = "auth-1";
    r.quote.session_id = "session-1";
    r.quote.participants = 3;
    return r;
  }
  std::optional<mesh::MediaRelayRoe<MediaRelayAttached>> Run(MediaRelayAttachRequest request,
                                                             MediaRelayAttachHooks hooks = {}) {
    std::optional<mesh::MediaRelayRoe<MediaRelayAttached>> out;
    AttachToMediaRelayAsync(Ports(), std::move(request), std::move(hooks),
                            [&out](mesh::MediaRelayRoe<MediaRelayAttached> r) { out = std::move(r); });
    return out;
  }

  FakeDial dial_;
  FakeServiceReach reach_{dial_};
  FakeRelay relay_;
};

TEST_F(MediaRelayAttachTest, DialableHopQuotesThenAttachesWithOpaqueSession) {
  bool framed = false;
  MediaRelayAttachHooks hooks;
  hooks.on_frame = [&framed](mesh::MediaDataFrame) { framed = true; };
  auto out = Run(Request(kAt), std::move(hooks));
  ASSERT_TRUE(out && *out) << (out ? out->error().message : "no completion");
  EXPECT_EQ((*out)->quote_id, "q-1");
  EXPECT_EQ((*out)->a_up_bps, 32000);
  EXPECT_EQ(dial_.clear_backoff, 1) << "hint registered and backoff cleared";
  EXPECT_EQ(reach_.calls, 0) << "no service reach when already dialable";
  EXPECT_EQ(relay_.last_quote.participants, 3) << "caller-built quote passed through";
  EXPECT_EQ(relay_.last_attach.session_id, "session-1");
  EXPECT_EQ(relay_.last_attach.auth, "auth-1");
  ASSERT_TRUE(relay_.frame_sink);
  relay_.frame_sink({});
  EXPECT_TRUE(framed) << "frames go to the caller's sink";
}

// `within` bounds the quote and the attach together: the attach gets what the quote left, and none if it left none.
TEST_F(MediaRelayAttachTest, TheAttachHasWhatTheQuoteLeftOfTheWholeTime) {
  ASSERT_TRUE(Run(Request(kAt)));
  EXPECT_EQ(relay_.quote_timeout_ms, 5'000);
  EXPECT_EQ(relay_.attach_timeout_ms, 8'000) << "each its own time, without a bound";

  MediaRelayAttachRequest bounded = Request(kAt);
  bounded.within = std::chrono::hours(1);
  ASSERT_TRUE(Run(bounded));
  EXPECT_EQ(relay_.attach_timeout_ms, 8'000) << "never more than its own";

  bounded.within = std::chrono::milliseconds(8'000);
  relay_.quote_takes = std::chrono::milliseconds(20);
  ASSERT_TRUE(Run(bounded));
  EXPECT_EQ(relay_.quote_timeout_ms, 5'000);
  EXPECT_LE(relay_.attach_timeout_ms, 7'980);

  bounded.within = std::chrono::milliseconds(10);
  const int attaches = relay_.attaches;
  const auto out = Run(bounded);
  EXPECT_LE(relay_.quote_timeout_ms, 10);
  ASSERT_TRUE(out);
  ASSERT_FALSE(*out);
  EXPECT_EQ(out->error().GetCode(), mesh::MediaRelayErr::Timeout);
  EXPECT_EQ(relay_.attaches, attaches);
}

/** What says nothing of where kHop is: an address of another peer, of two, of none, and what is no address. */
const std::vector<std::string>& NotItsAddresses() {
  static const std::string host = "/ip4/203.0.113.9/udp/1/adp/2";
  static const std::string its = std::string("/p2p/") + kHop;
  static const std::vector<std::string> all = {
      host + "/p2p/12D3KooWSomeoneElse",
      host + "/p2p/12D3KooWSomeoneElse" + its,
      host + its + "/p2p/12D3KooWSomeoneElse",
      host + its + its,
      host + "/p2p/",
      host + "/p2p/not a peer id",
      host + its + "/",
      host,
      "/ip4/203.0.113.9/udp/1" + its,
      its,
      kHop,
  };
  return all;
}

// An address that does not say where the relay is: nothing is registered, and the relay is reached as without one.
TEST_F(MediaRelayAttachTest, OnlyAnAddressOfTheRelayIsRegistered) {
  for (const std::string& address : NotItsAddresses()) {
    SCOPED_TRACE(address);
    dial_.relay_routes.clear();
    reach_.calls = 0;
    auto attached = Run(Request(address));
    ASSERT_TRUE(attached && *attached);
    EXPECT_EQ(reach_.calls, 1);
    dial_.relay_routes.clear();
    std::optional<mesh::MediaRelayRoe<mesh::MediaRelayQuote>> quoted;
    QuoteMediaRelayAsync(Ports(), Request(address),
                         [&quoted](mesh::MediaRelayRoe<mesh::MediaRelayQuote> r) { quoted = std::move(r); });
    ASSERT_TRUE(quoted && *quoted);
    EXPECT_EQ(reach_.calls, 2);
    EXPECT_TRUE(dial_.endpoints.empty());
    EXPECT_EQ(dial_.clear_backoff, 0);
  }
}

TEST_F(MediaRelayAttachTest, AnAddressOfTheRelayIsAWholeOneThatNamesIt) {
  EXPECT_TRUE(IsAddressOfRelay(kAt, kHop));
  EXPECT_TRUE(IsAddressOfRelay(std::string("/ip6/2001:db8::9/udp/1/adp/2/p2p/") + kHop, kHop));
  EXPECT_TRUE(IsAddressOfRelay(std::string("/dns4/relay.example/udp/1/adp/2/p2p/") + kHop, kHop));
  for (const std::string& address : NotItsAddresses()) {
    EXPECT_FALSE(IsAddressOfRelay(address, kHop)) << address;
  }
  EXPECT_FALSE(IsAddressOfRelay("", kHop));
  EXPECT_FALSE(IsAddressOfRelay("", "")) << "nobody's";
  EXPECT_FALSE(IsAddressOfRelay("/ip4/203.0.113.9/udp/1/adp/2/p2p/", ""));
}

TEST_F(MediaRelayAttachTest, UndialableHopUsesServiceReachFirst) {
  auto out = Run(Request());
  ASSERT_TRUE(out && *out);
  EXPECT_EQ(reach_.calls, 1);
  EXPECT_EQ(relay_.attaches, 1);
}

TEST_F(MediaRelayAttachTest, ServiceReachMissFailsBeforeQuote) {
  reach_.lands = false;
  auto out = Run(Request());
  ASSERT_TRUE(out);
  ASSERT_FALSE(*out);
  EXPECT_EQ(out->error().GetCode(), mesh::MediaRelayErr::HopNoEndpoint);
  EXPECT_EQ(relay_.quotes, 0);
}

TEST_F(MediaRelayAttachTest, QuoteGateRejectsWithoutAttaching) {
  relay_.rate = 0.25;
  MediaRelayAttachHooks hooks;
  hooks.accept_quote = [](const mesh::MediaRelayQuote& q) -> Roe<void> {
    return q.rate > 0 ? Roe<void>(Error("paid hop")) : Roe<void>();
  };
  auto out = Run(Request(kAt), std::move(hooks));
  ASSERT_TRUE(out);
  ASSERT_FALSE(*out);
  EXPECT_EQ(out->error().GetCode(), mesh::MediaRelayErr::QuoteDeclined);
  EXPECT_EQ(out->error().message, "paid hop");
  EXPECT_EQ(relay_.attaches, 0);
}

TEST_F(MediaRelayAttachTest, NoLongerWantedAbortsAfterQuote) {
  MediaRelayAttachHooks hooks;
  hooks.still_wanted = []() { return false; };
  auto out = Run(Request(kAt), std::move(hooks));
  ASSERT_TRUE(out);
  ASSERT_FALSE(*out);
  EXPECT_EQ(out->error().GetCode(), mesh::MediaRelayErr::Aborted);
  EXPECT_EQ(relay_.quotes, 1);
  EXPECT_EQ(relay_.attaches, 0);
}

TEST_F(MediaRelayAttachTest, RelayRefusalsSurface) {
  relay_.quote_ok = false;
  auto quoted = Run(Request(kAt));
  ASSERT_TRUE(quoted);
  ASSERT_FALSE(*quoted);
  EXPECT_EQ(quoted->error().GetCode(), mesh::MediaRelayErr::HopBusy) << "the hop's code passes through";

  relay_.quote_ok = true;
  relay_.attach_ok = false;
  auto attached = Run(Request(kAt));
  ASSERT_TRUE(attached);
  ASSERT_FALSE(*attached);
  EXPECT_EQ(attached->error().GetCode(), mesh::MediaRelayErr::AuthFailed);
}

// The mesh may stop (and free relay / dial) while service reach is outstanding — the continuation must fail on the
// owner's liveness, not touch the freed objects.
TEST_F(MediaRelayAttachTest, MeshStopDuringServiceReachFailsWithoutTouchingPorts) {
  pp::Lifetime objects;
  mesh::MediaRelayReachPorts ports = Ports();
  ports.objects_alive = objects.token();
  ports.objects_snap = objects.Snapshot();
  reach_.during_reach = [&objects]() { objects.Invalidate(); };

  std::optional<mesh::MediaRelayRoe<MediaRelayAttached>> attached;
  AttachToMediaRelayAsync(ports, Request(), {},
                          [&attached](mesh::MediaRelayRoe<MediaRelayAttached> r) { attached = std::move(r); });
  ASSERT_TRUE(attached);
  ASSERT_FALSE(*attached);
  EXPECT_EQ(attached->error().GetCode(), mesh::MediaRelayErr::Aborted) << attached->error().message;

  dial_.relay_routes.clear();              // the first reach landed; the quote must go through reach again
  ports.objects_snap = objects.Snapshot(); // the objects were rebuilt: a fresh generation
  reach_.during_reach = [&objects]() { objects.Invalidate(); };
  std::optional<mesh::MediaRelayRoe<mesh::MediaRelayQuote>> quoted;
  QuoteMediaRelayAsync(ports, Request(),
                       [&quoted](mesh::MediaRelayRoe<mesh::MediaRelayQuote> r) { quoted = std::move(r); });
  ASSERT_TRUE(quoted);
  ASSERT_FALSE(*quoted);
  EXPECT_EQ(quoted->error().GetCode(), mesh::MediaRelayErr::Aborted) << quoted->error().message;
  EXPECT_EQ(relay_.quotes, 0);
  EXPECT_EQ(relay_.attaches, 0);
}

TEST_F(MediaRelayAttachTest, MissingPortsFail) {
  std::optional<mesh::MediaRelayRoe<MediaRelayAttached>> out;
  AttachToMediaRelayAsync(mesh::MediaRelayReachPorts{}, Request(), {},
                          [&out](mesh::MediaRelayRoe<MediaRelayAttached> r) { out = r; });
  ASSERT_TRUE(out);
  EXPECT_FALSE(*out);
}

} // namespace
} // namespace pp::live
