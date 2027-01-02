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
    return IsDialableByOwnAddress(peer_key) || booked_by_another || (open_bookings > 0 && !hide_bookings);
  }
  bool IsDialableByOwnAddress(const std::string& peer_key) const override {
    return endpoints.count(peer_key) > 0 || relay_routes.count(peer_key) > 0;
  }
  Roe<mesh::DialBooking> BookBehind(const std::string& peer_id, const std::string& multiaddr,
                                    std::chrono::milliseconds most) override {
    if (refuse_bookings) {
      return Error("book behind: refused");
    }
    booked.push_back(peer_id + " " + multiaddr);
    booked_for = most;
    ++open_bookings;
    return mesh::DialBooking([this]() { --open_bookings; });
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
  /** What was booked behind, each as "<peer> <address>"; how many of them have not ended. */
  std::vector<std::string> booked;
  std::chrono::milliseconds booked_for{0};
  int open_bookings = 0;
  bool refuse_bookings = false;
  /** As on the mesh's io lane: the book takes the address after the booking is returned. */
  bool hide_bookings = false;
  /** An address is there by a booking that is not this attach's. */
  bool booked_by_another = false;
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
    if (on_ask) {
      on_ask();
    }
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
    if (on_ask) {
      on_ask();
    }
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
  /** Runs at each quote and each attach asked for. */
  std::function<void()> on_ask;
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

MediaRelayAttachRequest Stated(MediaRelayAttachRequest request) {
  request.hop_multiaddr_stated = true;
  return request;
}

// Another participant's word is booked behind what the dial book holds, while the attach or the quote runs: nothing is
// registered and no backoff cleared. However it ends, the booking ends with it, and the caller hears of it after that.
TEST_F(MediaRelayAttachTest, AStatedAddressIsBookedBehindForTheAttachAlone) {
  const std::vector<std::string> one = {std::string(kHop) + " " + kAt};
  std::vector<int> open_at_each_ask;
  relay_.on_ask = [&] { open_at_each_ask.push_back(dial_.open_bookings); };
  MediaRelayAttachHooks refusing;
  refusing.accept_quote = [](const mesh::MediaRelayQuote&) -> Roe<void> { return Error("too dear"); };
  MediaRelayAttachHooks unwanted;
  unwanted.still_wanted = [] { return false; };
  struct Way {
    const char* name;
    bool quote_ok, attach_ok;
    MediaRelayAttachHooks hooks;
    std::vector<int> asks;
    bool ok;
  };
  const std::vector<Way> ways = {{"seated", true, true, {}, {1, 1}, true},
                                 {"the quote refused", false, true, {}, {1}, false},
                                 {"the quote not taken", true, true, refusing, {1}, false},
                                 {"no longer wanted", true, true, unwanted, {1}, false},
                                 {"the attach refused", true, false, {}, {1, 1}, false}};
  for (const Way& way : ways) {
    SCOPED_TRACE(way.name);
    relay_.quote_ok = way.quote_ok;
    relay_.attach_ok = way.attach_ok;
    dial_.booked.clear();
    open_at_each_ask.clear();
    std::optional<bool> ok;
    int open_when_told = -1;
    AttachToMediaRelayAsync(Ports(), Stated(Request(kAt)), way.hooks, [&](mesh::MediaRelayRoe<MediaRelayAttached> r) {
      ok = static_cast<bool>(r);
      open_when_told = dial_.open_bookings;
    });
    EXPECT_EQ(ok, way.ok);
    EXPECT_EQ(dial_.booked, one);
    EXPECT_EQ(open_at_each_ask, way.asks);
    EXPECT_EQ(open_when_told, 0);
    EXPECT_EQ(dial_.open_bookings, 0);
  }
  EXPECT_EQ(dial_.booked_for, mesh::IDialRegistry::kBookBehindMost);

  relay_.quote_ok = true;
  dial_.booked.clear();
  open_at_each_ask.clear();
  QuoteMediaRelayAsync(Ports(), Stated(Request(kAt)), [](mesh::MediaRelayRoe<mesh::MediaRelayQuote>) {});
  EXPECT_EQ(dial_.booked, one);
  EXPECT_EQ(open_at_each_ask, std::vector<int>{1});
  EXPECT_EQ(dial_.open_bookings, 0);
  EXPECT_TRUE(dial_.endpoints.empty());
  EXPECT_EQ(dial_.clear_backoff, 0);
  EXPECT_EQ(reach_.calls, 0) << "the booked address is the way: no circuit is asked for";
}

// A hostname is looked up at the dial: the relay is registered at it, whoever names it.
TEST_F(MediaRelayAttachTest, AHostnameIsRegisteredWhoeverNamesIt) {
  for (const char* host : {"/dns4/relay.example", "/dns6/relay.example", "/dns/relay.example"}) {
    SCOPED_TRACE(host);
    const std::string named = std::string(host) + "/udp/1/adp/2/p2p/" + kHop;
    dial_.endpoints.clear();
    const auto seated = Run(Stated(Request(named)));
    ASSERT_TRUE(seated && *seated);
    EXPECT_EQ(dial_.endpoints[kHop], named);
    EXPECT_TRUE(dial_.booked.empty());
  }
}

// A booking refused is no failure: the attach goes on with what the dial book holds, or through a circuit.
TEST_F(MediaRelayAttachTest, AStatedAddressNotBookedLeavesTheWayThereIs) {
  dial_.refuse_bookings = true;
  const auto through_a_circuit = Run(Stated(Request(kAt)));
  ASSERT_TRUE(through_a_circuit && *through_a_circuit);
  EXPECT_EQ(reach_.calls, 1);
  EXPECT_TRUE(dial_.endpoints.empty());

  const std::string ours = std::string("/ip4/198.51.100.4/udp/1/adp/2/p2p/") + kHop;
  dial_.endpoints[kHop] = ours;
  const auto at_ours = Run(Stated(Request(kAt)));
  ASSERT_TRUE(at_ours && *at_ours);
  EXPECT_EQ(reach_.calls, 1);
  EXPECT_EQ(dial_.endpoints[kHop], ours);
}

// What another question booked for the relay is not this one's way to it: it goes through a circuit as if nothing were
// there, and says the relay is not dialable when there is no circuit.
TEST_F(MediaRelayAttachTest, AnotherQuestionsBookingIsNoWayOfThisOne) {
  dial_.booked_by_another = true;
  const auto seated = Run(Request(""));
  ASSERT_TRUE(seated && *seated);
  EXPECT_EQ(reach_.calls, 1);

  dial_.relay_routes.clear();
  dial_.refuse_bookings = true;
  const auto refused_its_own = Run(Stated(Request(kAt)));
  ASSERT_TRUE(refused_its_own && *refused_its_own);
  EXPECT_EQ(reach_.calls, 2);

  dial_.relay_routes.clear();
  mesh::MediaRelayReachPorts no_circuit = Ports();
  no_circuit.service_reach = nullptr;
  const int asked = relay_.quotes;
  int answers = 0;
  AttachToMediaRelayAsync(no_circuit, Request(""), {}, [&](mesh::MediaRelayRoe<MediaRelayAttached> r) {
    ++answers;
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().GetCode(), mesh::MediaRelayErr::HopNoEndpoint);
  });
  QuoteMediaRelayAsync(no_circuit, Request(""), [&](mesh::MediaRelayRoe<mesh::MediaRelayQuote> r) {
    ++answers;
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().GetCode(), mesh::MediaRelayErr::HopNoEndpoint);
  });
  EXPECT_EQ(answers, 2);
  EXPECT_EQ(relay_.quotes, asked);
}

// A question that is dropped without an answer takes the booking with it.
TEST_F(MediaRelayAttachTest, AStatedAddressIsNotKeptByAQuestionThatIsDropped) {
  {
    std::function<void(mesh::MediaRelayRoe<MediaRelayAttached>)> done = [](const auto&) { FAIL() << "answered"; };
    struct Silent final : mesh::ICircuitHopReach {
      mesh::CircuitReachRoe TryEnsureHopReachable(const std::string&) override { return {}; }
      mesh::CircuitReachRoe TryEnsurePeerReachable(const std::string&) override { return {}; }
      void TryEnsureHopReachableAsync(const std::string&, mesh::CircuitReachDone on_done) override {
        held = std::move(on_done);
      }
      mesh::CircuitReachDone held;
    } silent;
    mesh::MediaRelayReachPorts ports = Ports();
    ports.service_reach = &silent;
    dial_.hide_bookings = true;
    AttachToMediaRelayAsync(ports, Stated(Request(kAt)), {}, std::move(done));
    EXPECT_EQ(dial_.open_bookings, 1);
  }
  EXPECT_EQ(dial_.open_bookings, 0) << "dropped with the question";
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
