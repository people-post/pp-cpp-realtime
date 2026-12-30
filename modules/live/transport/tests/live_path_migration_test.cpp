// A call's paths moving: the call layer's tests of the mechanics — migration, and a relayed session under disturbance —
// on the live paths, and relay-only holding everywhere. A reaches B over a relay circuit (A↔R, R↔B, a nested link over
// the carrier); a direct A↔B link may join. On the mesh's VirtualClock harness (AmpMeshTripleHarness).
#include "live/transport/LivePaths.h"

#include "amp/link/AmpRuntime.h"
#include "amp/testing/LinkFaults.h"
#include "live/transport/LivePathMessages.h"
#include "live/transport/LivePathPort.h"
#include "mesh/l4/circuit/CircuitRelayTypes.h"
#include "mesh/l4/shared/ProductChannelPolicies.h"
#include "mesh/l4/circuit/client/AmpCircuitHopRegistry.h"
#include "mesh/l4/circuit/client/CircuitClientCoordinator.h"
#include "mesh/l4/circuit/serve/CircuitRelayServer.h"
#include "live/testing/LivePathsHarness.h"
#include "mesh/testing/mesh_triple_harness.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

namespace pp::live {
namespace {

using namespace std::chrono_literals;
using live_testing::LiveCallEnd;
using live_testing::LiveTestFrame;

/** A done's result, read from the test thread. */
struct Result {
  std::atomic<bool> done{false};
  std::atomic<LivePathErr> err{LivePathErr::Ok};
  std::mutex mu;
  std::string message;
  LivePathDone Fn() {
    return [this](LivePathRoe r) {
      if (!r) {
        std::lock_guard lock(mu);
        message = r.error().message;
      }
      err = r ? LivePathErr::Ok : r.error().GetCode();
      done = true;
    };
  }
  bool ok() const { return done.load() && err.load() == LivePathErr::Ok; }
  std::string Message() {
    std::lock_guard lock(mu);
    return message;
  }
};

class LivePathCircuitTest : public ::testing::Test {
protected:
  void SetUp() override {
    ASSERT_GE(sodium_init(), 0);
    auto created = mesh::test::AmpMeshTripleHarness::Create();
    ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
    harness_ = std::move(*created);
    // A↔R and R↔B only: A does not dial B directly.
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_a->RegisterEndpoint("relay", harness_->ma_r)));
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_r->RegisterEndpoint("a", harness_->ma_a)));
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_r->RegisterEndpoint("b", harness_->ma_b)));
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_r->RegisterEndpoint(harness_->peer_id_b, harness_->ma_b)));
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_b->RegisterEndpoint("relay", harness_->ma_r)));
    harness_->runtime_a->EnableNestedCarrierAccept(true);
    harness_->runtime_b->EnableNestedCarrierAccept(true);
    hops_ = std::make_unique<mesh::AmpCircuitHopRegistry>();
    circuit_r_ = std::make_unique<mesh::CircuitRelayServer>(*harness_->runtime_r);
    circuit_a_ = std::make_unique<mesh::CircuitClientCoordinator>(*harness_->runtime_a);
    circuit_r_->Start();
    circuit_r_->SetServeInbound(true);
    circuit_a_->Start();
  }

  void TearDown() override {
    if (a_) {
      a_->Stop();
    }
    if (b_) {
      b_->Stop();
    }
    if (circuit_a_) {
      circuit_a_->Stop();
    }
    if (circuit_r_) {
      circuit_r_->Stop();
    }
    a_.reset();
    b_.reset();
    circuit_a_.reset();
    circuit_r_.reset();
    hops_.reset();
    harness_.reset();
  }

  /** The two ends' live paths (made on first use, with the options a test set before). */
  void MakeEnds() {
    if (a_) {
      return;
    }
    a_ = std::make_unique<LiveCallEnd>(*harness_->runtime_a, a_options_);
    b_port_ = std::make_shared<live_testing::RecordingLivePathPort>(
        AmpLivePathPort(harness_->runtime_b->Guest(), live_testing::WithTestProtocol(b_options_).protocol));
    b_ = std::make_unique<LiveCallEnd>(*harness_->runtime_b, b_port_, b_options_);
    a_->reconnect_window = reconnect_window_;
    b_->reconnect_window = reconnect_window_;
    ASSERT_TRUE(a_->Serve());
    ASSERT_TRUE(b_->Serve());
  }

  /** A → R → B: a bridge on the relay, then a nested link to B over it. */
  Roe<void> EstablishNestedPairPath() {
    mesh::CircuitBridgeTarget target;
    target.target_peer_id = harness_->peer_id_b;
    target.target_multiaddr = harness_->ma_b;
    target.target_protocol = pp::amp::kAmpCircuitCarrierProtocolId;
    std::atomic<bool> bridged{false};
    std::optional<mesh::CircuitClientCoordinator::BridgeRoe> bridge;
    auto tunnel_id = circuit_a_->StartBridge(
        "relay", target, {}, {},
        [&](mesh::CircuitClientCoordinator::BridgeRoe r) {
          bridge = std::move(r);
          bridged = true;
        },
        8000);
    if (!tunnel_id) {
      return Error("start bridge failed");
    }
    harness_->PumpUntil([&] { return bridged.load(); }, 2000);
    if (!bridge || !*bridge || !(*bridge)->session) {
      return Error("bridge failed");
    }
    std::atomic<bool> nested{false};
    bool nested_ok = false;
    harness_->runtime_a->EstablishNestedOverCarrier(harness_->peer_id_b, (*bridge)->session, true,
                                                    [&](pp::amp::LinkRoe r) {
                                                      nested_ok = static_cast<bool>(r);
                                                      nested = true;
                                                    });
    harness_->PumpUntil([&] { return nested.load(); }, 2000);
    if (!nested_ok || !harness_->runtime_a->IsConnected(harness_->peer_id_b)) {
      return Error("nested link not connected on A");
    }
    (void)hops_->Install(harness_->peer_id_b, "relay", pp::amp::kAmpCircuitCarrierProtocolId, (*bridge)->session,
                         tunnel_id);
    return {};
  }

  /** A relayed call A (offerer) → B, and (unless `with_direct` is false) a direct A↔B link beside it. */
  void LiveRelayedCallWithDirectLink(const bool with_direct = true, const LivePathSpec& spec = {}) {
    MakeEnds();
    auto nested = EstablishNestedPairPath();
    ASSERT_TRUE(nested) << nested.error().message;
    call_ = a_->Place(harness_->peer_id_b, tag_, /*offerer=*/true, spec);
    harness_->PumpUntil([&] { return call_.log->ready.load() && B() && B().log->ready.load(); }, 2500);
    ASSERT_TRUE(call_.log->ready.load()) << LivePathErrName(call_.log->open_err.load());
    ASSERT_TRUE(B() && B().log->ready.load());
    ASSERT_EQ(AKind(), mesh::PeerLinkKind::Relayed);
    if (with_direct) {
      ConnectDirectLink();
    }
  }

  /** The direct A↔B link ("b-direct" on A). */
  void ConnectDirectLink(const std::string& key = "b-direct") {
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_a->RegisterEndpoint(key, harness_->ma_b)));
    std::atomic<bool> done{false};
    bool ok = false;
    harness_->runtime_a->EnsureAssociation(key, [&](pp::amp::LinkRoe r) {
      ok = static_cast<bool>(r);
      done = true;
    });
    harness_->PumpUntil([&] { return done.load(); }, 2000);
    ASSERT_TRUE(ok);
    const auto direct = harness_->runtime_a->SnapshotByDialKey(key);
    ASSERT_TRUE(direct.handle.valid());
    ASSERT_FALSE(direct.base.carrier_backed);
    direct_link_ = direct.handle;
  }

  LiveCallEnd::Call B() {
    return b_ ? b_->Get(tag_) : LiveCallEnd::Call{nullptr, std::make_shared<live_testing::LiveCallLog>()};
  }
  LivePathSetState AState() { return call_.set->State(); }
  LivePathSetState BState() { return B() ? B().set->State() : LivePathSetState{}; }
  mesh::PeerLinkKind AKind() { return AState().active_kind; }
  mesh::PeerLinkKind BKind() { return BState().active_kind; }

  /** One frame each way, as a live call sends (A's must go while it has a path). */
  void SendNext() {
    const auto sent = call_.set->Send(LiveTestFrame(0, ++seq_));
    if (!AState().reconnecting) {
      ASSERT_TRUE(static_cast<bool>(sent)) << sent.error().message;
    }
    if (auto b = B()) {
      (void)b.set->Send(LiveTestFrame(0, seq_, {0x33}));
    }
  }

  /** Pumps until `done` while `budget` of virtual time passes, 5 ms a round (every path timer runs on that clock). */
  bool PumpVirtualUntil(const std::function<bool()>& done, const std::chrono::milliseconds budget) {
    constexpr int64_t kRoundMs = 5;
    for (int64_t passed = 0; !done() && passed < budget.count(); passed += kRoundMs) {
      harness_->PumpAll(); // advances the clock 1 ms
      harness_->clock->Advance(kRoundMs - 1);
    }
    return done();
  }

  /** Sends while pumping until `done` (rounds, not time): a migration's handshake at network pace. */
  bool SendUntil(const std::function<bool()>& done, const int rounds = 400) {
    for (int i = 0; i < rounds && !done(); ++i) {
      SendNext();
      harness_->PumpAll();
    }
    return done();
  }

  /** The call under way a moment: each end has heard the other's heartbeats (silence then means a dead path). */
  void HearEachOther() {
    PumpVirtualUntil([] { return false; }, std::chrono::milliseconds(2 * kLivePathActiveHeartbeatMs));
  }

  size_t BFrames() { return B().log->Frames(); }

  /** Frames from A reach B again (after a switch or a failover). */
  void ExpectMediaFlows(const char* what) {
    const size_t before = BFrames();
    SendNext();
    harness_->PumpUntil([&] { return BFrames() > before; }, 2000);
    EXPECT_GT(BFrames(), before) << what;
  }

  /**
   * B's mux sends A a CLOSE for its media channel on the direct link, behind B's paths' back (no bye follows): the
   * channel B's port handed over with class Realtime on its direct link to A, closed from below (Amp's LinkFaults).
   */
  bool InjectMediaCloseFromB() {
    const auto direct = harness_->runtime_b->SnapshotByPeerId(harness_->peer_id_a, pp::amp::TransportClass::Adp);
    if (!direct.handle.valid() || direct.base.carrier_backed) {
      return false;
    }
    for (const auto& seen : b_port_->Channels()) {
      if (seen.link != direct.handle || seen.cls != pp::amp::ChannelClass::Realtime) {
        continue;
      }
      const auto state = harness_->runtime_b->GetChannelState(seen.link, seen.channel_id);
      if (state == pp::amp::ChannelState::Open) {
        return static_cast<bool>(
            pp::amp::testing::CloseChannelFromBelow(*harness_->runtime_b, seen.link, seen.channel_id));
      }
    }
    return false;
  }

  /** The call moved relayed → direct, the relay kept as both ends' standby. */
  void OnDirectWithRelayStandby() {
    LiveRelayedCallWithDirectLink();
    Result moved;
    call_.set->MigrateTo(direct_link_, moved.Fn());
    ASSERT_TRUE(PumpVirtualUntil(
        [&] {
          SendNext();
          return moved.ok() && AState().standby && BState().standby;
        },
        4s))
        << moved.Message();
    ASSERT_EQ(AKind(), mesh::PeerLinkKind::Direct);
    ASSERT_EQ(BKind(), mesh::PeerLinkKind::Direct);
  }

  /** A control channel of A's to B on `link`, opened beside A's live paths; what B answers on it is kept. */
  struct RawControl {
    std::shared_ptr<pp::amp::ChannelSession> session;
    std::vector<std::string> replies;
  };
  std::shared_ptr<RawControl> OpenRawControl(const pp::amp::LinkHandle link) {
    auto raw = std::make_shared<RawControl>();
    std::optional<pp::amp::ChannelRoe> opened;
    const pp::amp::ChannelPolicy control = pp::amp::CallMediaControlChannelPolicy();
    harness_->runtime_a->OpenChannel(link, live_testing::kLiveTestProtocolId, control,
                                     [&](pp::amp::ChannelRoe r) { opened = r; });
    const bool open = SendUntil([&] {
      return opened.has_value() && *opened &&
             harness_->runtime_a->GetChannelState(link, opened->value()) == pp::amp::ChannelState::Open;
    });
    if (open) {
      raw->session = harness_->runtime_a->BindChannel(link, opened->value(), control,
                                                      [raw = raw.get()](pp::Roe<std::vector<uint8_t>> body) {
                                                        if (body) {
                                                          raw->replies.emplace_back(body->begin(), body->end());
                                                        }
                                                        return true;
                                                      });
    }
    return raw;
  }

  /** B's answer to a `migrate` (or `path_add`) numbered `gen` on a fresh control channel; nothing when none came. */
  std::optional<LivePathMessage> AskB(const pp::amp::LinkHandle link, const uint32_t gen,
                                      const bool standby_only = false) {
    raw_.push_back(OpenRawControl(link)); // held: an accepted channel stays open, as a real asker's does
    const auto& raw = raw_.back();
    const std::string ask = EncodeLivePathMigrate(tag_, 1, gen, standby_only);
    if (!raw->session || !raw->session->Send(std::vector<uint8_t>(ask.begin(), ask.end())).isOk() ||
        !SendUntil([&] { return !raw->replies.empty(); })) {
      return std::nullopt;
    }
    return DecodeLivePathMessage(raw->replies.front());
  }
  std::vector<std::shared_ptr<RawControl>> raw_;

  std::unique_ptr<mesh::test::AmpMeshTripleHarness> harness_;
  std::unique_ptr<mesh::AmpCircuitHopRegistry> hops_;
  std::unique_ptr<mesh::CircuitRelayServer> circuit_r_;
  std::unique_ptr<mesh::CircuitClientCoordinator> circuit_a_;
  LivePaths::Options a_options_;
  LivePaths::Options b_options_;
  std::chrono::milliseconds reconnect_window_{kLivePathReconnectWindowMs};
  std::unique_ptr<LiveCallEnd> a_;
  std::unique_ptr<LiveCallEnd> b_;
  /** B's port, recording the channels it hands over (InjectMediaCloseFromB). */
  std::shared_ptr<live_testing::RecordingLivePathPort> b_port_;
  const std::string tag_ = "call-migrate";
  LiveCallEnd::Call call_;
  pp::amp::LinkHandle direct_link_{};
  uint32_t seq_ = 0;
};

// ---- migration
// -------------------------------------------------------------------------------------------------------

using LivePathMigrationTest = LivePathCircuitTest;

// Make-before-break: the call moves from the relay to a direct link while frames keep flowing — every frame once,
// in order — then the relay path is released and may go silent without touching the call.
TEST_F(LivePathMigrationTest, RelayedSessionMovesToDirectWithoutLosingAFrame) {
  LiveRelayedCallWithDirectLink();
  for (int i = 0; i < 5; ++i) {
    SendNext();
    harness_->PumpAll();
  }
  Result migrated;
  call_.set->MigrateTo(direct_link_, migrated.Fn());
  ASSERT_TRUE(SendUntil([&] { return migrated.done.load() && B().log->path.load() == mesh::PeerLinkKind::Direct; }));
  ASSERT_TRUE(migrated.ok()) << migrated.Message();
  for (int i = 0; i < 20; ++i) {
    SendNext();
    harness_->PumpAll();
  }
  harness_->PumpUntil([&] { return BFrames() >= seq_; }, 2000);
  EXPECT_EQ(AKind(), mesh::PeerLinkKind::Direct);
  EXPECT_EQ(BKind(), mesh::PeerLinkKind::Direct);
  EXPECT_EQ(call_.log->path.load(), mesh::PeerLinkKind::Direct);
  EXPECT_EQ(AState().active_gen, 1u);
  EXPECT_EQ(call_.log->path_gen.load(), 1u) << "the event says the generation";
  std::vector<uint32_t> expected(seq_);
  for (uint32_t i = 0; i < seq_; ++i) {
    expected[i] = i + 1;
  }
  EXPECT_EQ(B().log->Seqs(), expected) << "every frame once, in order, across the switch";
  EXPECT_TRUE(PumpVirtualUntil(
      [&] {
        SendNext();
        return !AState().retiring && !BState().retiring;
      },
      4s))
      << "old path released";
  harness_->io_r->SetDropRate(1.0);
  for (int i = 0; i < 40; ++i) {
    harness_->clock->Advance(250);
    SendNext();
    harness_->PumpAll();
  }
  EXPECT_EQ(AState().phase, LivePathSetState::Phase::Ready);
  EXPECT_EQ(BState().phase, LivePathSetState::Phase::Ready);
  ExpectMediaFlows("frames flow on the direct path");
  EXPECT_EQ(call_.log->gone.load() + B().log->gone.load(), 0);
}

// The direct link dies mid-call; both ends switch to the warm relay standby at once.
TEST_F(LivePathMigrationTest, LostDirectLinkFailsOverToTheRelayStandby) {
  OnDirectWithRelayStandby();
  ASSERT_GT(harness_->runtime_a->RequestDropLink("b-direct"), 0u);
  SendUntil([&] { return AKind() == mesh::PeerLinkKind::Relayed && BKind() == mesh::PeerLinkKind::Relayed; });
  EXPECT_EQ(AKind(), mesh::PeerLinkKind::Relayed);
  EXPECT_EQ(BKind(), mesh::PeerLinkKind::Relayed);
  EXPECT_EQ(call_.log->path.load(), mesh::PeerLinkKind::Relayed);
  EXPECT_EQ(B().log->path.load(), mesh::PeerLinkKind::Relayed);
  const size_t before = BFrames();
  for (int i = 0; i < 10; ++i) {
    SendNext();
    harness_->PumpAll();
  }
  harness_->PumpUntil([&] { return BFrames() >= before + 10; }, 2000);
  EXPECT_GE(BFrames(), before + 10) << "every frame after the switch arrives";
  EXPECT_EQ(call_.log->gone.load() + B().log->gone.load(), 0);
}

// The direct path goes quiet while its link stays up: after 1.5 s without heartbeat or media both ends move.
TEST_F(LivePathMigrationTest, SilentDirectPathFailsOverToTheRelayStandby) {
  OnDirectWithRelayStandby();
  b_->paths->SetSilencedKindForTest(mesh::PeerLinkKind::Direct);
  EXPECT_TRUE(PumpVirtualUntil(
      [&] {
        SendNext();
        return AKind() == mesh::PeerLinkKind::Relayed && BKind() == mesh::PeerLinkKind::Relayed;
      },
      5s))
      << "both ends fail over";
  b_->paths->SetSilencedKindForTest(mesh::PeerLinkKind::Unknown);
  ExpectMediaFlows("frames flow on the relay");
  EXPECT_EQ(call_.log->gone.load() + B().log->gone.load(), 0);
}

// The peer's media CLOSE (best effort) can overtake its bye. While the path waits for the control channel's word,
// silence switches nothing and frames drop quietly; with no word by the wait's end the path is lost — onto the standby.
TEST_F(LivePathMigrationTest, AMediaCloseAheadOfTheByeHoldsThePathForTheWait) {
  OnDirectWithRelayStandby();
  b_->paths->SetSilencedKindForTest(mesh::PeerLinkKind::Direct);
  (void)PumpVirtualUntil(
      [&] {
        SendNext();
        return false;
      },
      600ms);
  ASSERT_EQ(AKind(), mesh::PeerLinkKind::Direct) << "not silent long enough to fail over yet";
  ASSERT_TRUE(InjectMediaCloseFromB());
  EXPECT_FALSE(PumpVirtualUntil(
      [&] {
        SendNext();
        return AKind() != mesh::PeerLinkKind::Direct;
      },
      std::chrono::milliseconds(kLivePathByeAwaitMs - 100)));
  EXPECT_TRUE(PumpVirtualUntil(
      [&] {
        SendNext();
        return AKind() == mesh::PeerLinkKind::Relayed;
      },
      1000ms))
      << "no word: a lost path, onto the standby";
  EXPECT_EQ(call_.log->gone.load(), 0);
  EXPECT_EQ(call_.log->byes.load(), 0);
}

// A muted peer still heartbeats and sends silence frames — a quiet mic never trips failover.
TEST_F(LivePathMigrationTest, QuietButAliveDirectPathStays) {
  OnDirectWithRelayStandby();
  EXPECT_FALSE(PumpVirtualUntil(
      [&] {
        SendNext();
        return AKind() != mesh::PeerLinkKind::Direct || BKind() != mesh::PeerLinkKind::Direct;
      },
      2500ms));
}

// The call's only path (the relay) dies and the peer has no other link. Both ends keep the set (reconnecting)
// and say so, until the offerer moves it onto a new direct link.
TEST_F(LivePathMigrationTest, SessionWithNoPathLeftReconnectsOntoANewLink) {
  LiveRelayedCallWithDirectLink(/*with_direct=*/false);
  HearEachOther();
  harness_->io_r->SetDropRate(1.0);
  for (int i = 0; i < 60 && !(AState().reconnecting && BState().reconnecting); ++i) {
    harness_->clock->Advance(250);
    harness_->PumpAll();
  }
  ASSERT_TRUE(AState().reconnecting) << "the relay is gone: no path left";
  ASSERT_TRUE(BState().reconnecting);
  EXPECT_EQ(AState().phase, LivePathSetState::Phase::Ready) << "kept for the reconnect window";
  harness_->PumpUntil([&] { return call_.log->lost.load() > 0 && B().log->lost.load() > 0; }, 1000);
  EXPECT_EQ(call_.log->lost.load(), 1) << "no other link: the loss is reported at once";
  EXPECT_EQ(B().log->lost.load(), 1);

  ConnectDirectLink();
  Result moved;
  call_.set->MigrateTo(LivePathSpec{}, 2s, moved.Fn());
  ASSERT_TRUE(SendUntil([&] { return moved.done.load() && !BState().reconnecting; }));
  ASSERT_TRUE(moved.ok()) << moved.Message();
  EXPECT_FALSE(AState().reconnecting);
  EXPECT_FALSE(BState().reconnecting);
  EXPECT_EQ(AKind(), mesh::PeerLinkKind::Direct);
  EXPECT_EQ(BKind(), mesh::PeerLinkKind::Direct);
  (void)PumpVirtualUntil(
      [&] {
        SendNext();
        return false;
      },
      1500ms); // past the release
  EXPECT_FALSE(AState().standby) << "the lost path left no channel-less standby behind";
  EXPECT_FALSE(BState().standby);
  ExpectMediaFlows("frames flow again");
  EXPECT_EQ(call_.log->gone.load() + B().log->gone.load(), 0);
}

// No new path within the reconnect window → the set is gone (a dropped call, never a clean end).
TEST_F(LivePathMigrationTest, NoNewPathWithinTheWindowFailsTheSession) {
  reconnect_window_ = 300ms;
  LiveRelayedCallWithDirectLink(/*with_direct=*/false);
  HearEachOther();
  harness_->io_r->SetDropRate(1.0);
  for (int i = 0; i < 60 && !AState().reconnecting; ++i) {
    harness_->clock->Advance(250);
    harness_->PumpAll();
  }
  ASSERT_TRUE(AState().reconnecting);
  EXPECT_TRUE(PumpVirtualUntil([&] { return call_.log->gone.load() > 0 && B().log->gone.load() > 0; }, 3s));
  EXPECT_EQ(call_.log->gone_why.load(), LivePathsGone::ReconnectWindow);
  EXPECT_EQ(B().log->gone_why.load(), LivePathsGone::ReconnectWindow);
  EXPECT_EQ(AState().phase, LivePathSetState::Phase::Closed);
  EXPECT_EQ(call_.log->byes.load() + B().log->byes.load(), 0);
}

// A close with bye says it on the active path ahead of the channels' close: the peer's call hears its word (and
// ends) — no lost path, no reconnect window.
TEST_F(LivePathMigrationTest, AHangUpSaysByeAndThePeersLinkEndsCleanly) {
  LiveRelayedCallWithDirectLink(/*with_direct=*/false);
  for (int i = 0; i < 5; ++i) {
    SendNext();
    harness_->PumpAll();
  }
  auto b = B();
  call_.set->Close(/*say_bye=*/true);
  harness_->PumpUntil([&] { return b.set->State().phase == LivePathSetState::Phase::Closed; }, 2000);
  EXPECT_EQ(b.set->State().phase, LivePathSetState::Phase::Closed) << "the peer's set is gone at once";
  EXPECT_EQ(b.log->byes.load(), 1) << "the bye came up as the call's word";
  EXPECT_EQ(b.log->gone.load(), 0);
  EXPECT_EQ(b.log->lost.load(), 0);
  EXPECT_EQ(call_.log->gone.load(), 0) << "our own close reports nothing";
}

// A call on a direct path, the relay as its standby, loses both, as when a device changes networks: one end fell back to
// the relay first (path 0), the other was still on the direct path (1). The next path has one number for both, whichever
// end is ahead, and one MigrateTo brings the call back.
class LivePathNumberTest : public LivePathCircuitTest {
protected:
  /** Every packet lost (neither end hears of the other's losses), or none. */
  void SetSilence(const bool silent) {
    for (auto* io : {harness_->io_a.get(), harness_->io_r.get(), harness_->io_b.get()}) {
      io->SetDropRate(silent ? 1.0 : 0.0);
    }
  }
  static void Lose(pp::amp::AmpRuntime& runtime, const std::string& peer_id) {
    const auto link = runtime.SnapshotByPeerId(peer_id, pp::amp::TransportClass::Adp).handle;
    ASSERT_TRUE(link.valid());
    ASSERT_TRUE(pp::amp::testing::LoseAssociation(runtime, link, pp::amp::testing::AssociationLoss::Silent));
  }

  /**
   * `a_fell_back` says whose last path was the relay (0); the other's was the direct one (1). Both reconnecting, or
   * (`both_know` false) only the end that fell back: the other has not noticed yet. A new link is up then: a direct one,
   * or (the other's direct link still standing) a relayed one.
   */
  void LoseOnDifferentPaths(const bool a_fell_back, const bool both_know = true) {
    OnDirectWithRelayStandby();
    HearEachOther();
    auto& fell = a_fell_back ? *harness_->runtime_a : *harness_->runtime_b;
    auto& stayed = a_fell_back ? *harness_->runtime_b : *harness_->runtime_a;
    const std::string& peer_of_fell = a_fell_back ? harness_->peer_id_b : harness_->peer_id_a;
    const auto state_fell = [&, a_fell_back] { return a_fell_back ? AState() : BState(); };
    const auto state_stayed = [&, a_fell_back] { return a_fell_back ? BState() : AState(); };
    SetSilence(true);
    ASSERT_NO_FATAL_FAILURE(Lose(stayed, harness_->peer_id_r));
    ASSERT_TRUE(PumpVirtualUntil([&] { return !state_stayed().standby; }, 2s));
    ASSERT_NO_FATAL_FAILURE(Lose(fell, peer_of_fell));
    ASSERT_TRUE(PumpVirtualUntil([&] { return state_fell().active_kind == mesh::PeerLinkKind::Relayed; }, 2s));
    ASSERT_NO_FATAL_FAILURE(Lose(fell, harness_->peer_id_r));
    ASSERT_TRUE(
        PumpVirtualUntil([&] { return state_fell().reconnecting && (!both_know || state_stayed().reconnecting); }, 8s));
    ASSERT_EQ(state_fell().active_gen, 0u);
    ASSERT_EQ(state_stayed().active_gen, 1u);
    SetSilence(false);
    if (both_know) {
      (void)stayed.RequestDropLink(a_fell_back ? harness_->peer_id_a : harness_->peer_id_b);
      if (!a_fell_back) {
        (void)stayed.RequestDropLink("b-direct");
      }
      harness_->PumpUntil([] { return false; }, 20);
    }
    if (!both_know) {
      ASSERT_NO_FATAL_FAILURE(TheRelayStartsAfresh());
      return;
    }
    ConnectDirectLink("b-again");
  }

  /** The relay's links with both ends are new ones, and A reaches B over it. */
  void TheRelayStartsAfresh() {
    for (const auto& peer : {harness_->peer_id_a, harness_->peer_id_b}) {
      (void)harness_->runtime_r->RequestDropLink(peer);
    }
    harness_->PumpUntil([] { return false; }, 20);
    auto nested = EstablishNestedPairPath();
    ASSERT_TRUE(nested) << nested.error().message;
  }

  /** B's direct link `link` ends, if a newer one to the same peer has not ended it already. */
  bool EndAtB(const pp::amp::LinkHandle link) {
    for (const auto& seen : harness_->runtime_b->Guest().LinksOfPeer(harness_->peer_id_a)) {
      if (seen.handle == link) {
        return pp::amp::testing::LoseAssociation(*harness_->runtime_b, link, pp::amp::testing::AssociationLoss::Silent);
      }
    }
    return true;
  }

  void ExpectBackOn(const uint32_t gen) {
    ASSERT_TRUE(SendUntil([&] { return !AState().reconnecting && !BState().reconnecting; }));
    EXPECT_EQ(AState().active_gen, gen);
    EXPECT_EQ(BState().active_gen, gen) << "one number at both ends";
    EXPECT_EQ(call_.log->gone.load() + B().log->gone.load(), 0);
    ExpectMediaFlows("frames flow again");
  }

  /** B's end of the direct link that A lost. */
  pp::amp::LinkHandle b_dead_link_{};
};

/** Whether the offerer is the end that fell back to the relay. */
class LivePathsApartTest : public LivePathNumberTest, public ::testing::WithParamInterface<bool> {};

TEST_P(LivePathsApartTest, TheNextPathMeetsAtOneMove) {
  ASSERT_NO_FATAL_FAILURE(LoseOnDifferentPaths(GetParam()));
  Result moved;
  call_.set->MigrateTo(LivePathSpec{}, 2s, moved.Fn());
  ASSERT_TRUE(SendUntil([&] { return moved.done.load(); }));
  ASSERT_TRUE(moved.ok()) << moved.Message();
  ExpectBackOn(GetParam() ? 1 : 2);
}

// A peer of a release before this rule takes its own next number alone: the asker finds it among those of the paths it
// held, in the same move.
TEST_P(LivePathsApartTest, TheAskerFindsTheNumberAnOlderPeerTakes) {
  ASSERT_NO_FATAL_FAILURE(LoseOnDifferentPaths(GetParam()));
  b_->paths->SetTakesOnlyNextNumberForTest(true);
  Result moved;
  call_.set->MigrateTo(LivePathSpec{}, 2s, moved.Fn());
  ASSERT_TRUE(SendUntil([&] { return moved.done.load(); }));
  ASSERT_TRUE(moved.ok()) << moved.Message();
  ExpectBackOn(GetParam() ? 2 : 1);
}

// Both ends ask at once, each with its own number: the glare winner's (the offerer's) stands.
TEST_P(LivePathsApartTest, BothAskingAtOnceEndOnTheWinnersNumber) {
  ASSERT_NO_FATAL_FAILURE(LoseOnDifferentPaths(GetParam()));
  Result a_moved;
  Result b_moved;
  B().set->MigrateTo(LivePathSpec{}, 2s, b_moved.Fn());
  call_.set->MigrateTo(LivePathSpec{}, 2s, a_moved.Fn());
  ASSERT_TRUE(SendUntil([&] { return a_moved.done.load() && b_moved.done.load(); }));
  EXPECT_TRUE(a_moved.ok()) << a_moved.Message();
  EXPECT_FALSE(b_moved.ok()) << "the answerer's own attempt yields";
  ExpectBackOn(GetParam() ? 1 : 2);
}

INSTANTIATE_TEST_SUITE_P(WhoFellBack, LivePathsApartTest, ::testing::Bool(),
                         [](const auto& info) { return info.param ? "TheOfferer" : "TheAnswerer"; });

// The offerer lost both its paths while its peer still counts on the direct one: that peer, on a path, takes its own
// next number only, and the offerer finds it.
TEST_F(LivePathNumberTest, AnEndWithoutAPathMeetsAPeerStillOnOne) {
  ASSERT_NO_FATAL_FAILURE(LoseOnDifferentPaths(/*a_fell_back=*/true, /*both_know=*/false));
  ASSERT_FALSE(BState().reconnecting);
  Result moved;
  call_.set->MigrateTo(LivePathSpec{}, 2s, moved.Fn());
  ASSERT_TRUE(SendUntil([&] { return moved.done.load(); }));
  ASSERT_TRUE(moved.ok()) << moved.Message();
  ExpectBackOn(2);
}

/**
 * The offerer came back over the relay with no path to let go of. As a release before K017 it does not release the one
 * its peer left either, unless a test says so. That path's link is a dead direct one. A new direct link to the same peer
 * may end it or leave it up (Amp's table decides): what is asked about the path still draining is asked over the relay
 * link, with no other link up.
 */
class LivePathBackOnTheRelayTest : public LivePathNumberTest {
protected:
  void BackOnTheRelayWithThePeersPathRetiring() {
    ASSERT_NO_FATAL_FAILURE(LoseOnDifferentPaths(/*a_fell_back=*/true, /*both_know=*/false));
    ASSERT_NO_FATAL_FAILURE(BackOnTheRelay());
  }
  void BackOnTheRelay() {
    b_dead_link_ = BState().active_link;
    a_->paths->SetReleasesNothingAfterReconnectForTest(!releases_);
    Result back;
    call_.set->MigrateTo(LivePathSpec{}, 2s, back.Fn());
    ASSERT_TRUE(SendUntil([&] { return back.done.load() && !AState().reconnecting; }));
    ASSERT_TRUE(back.ok()) << back.Message();
    ASSERT_EQ(AKind(), mesh::PeerLinkKind::Relayed);
    ASSERT_FALSE(AState().retiring);
    if (!releases_) {
      ASSERT_TRUE(BState().retiring) << "the case these tests are for";
    }
  }
  bool releases_ = false;
  /** The next number after the call's, asked over the relay link. */
  std::optional<LivePathMessage> AskForTheNext(const bool standby_only = false) {
    return AskB(AState().active_link, BState().active_gen + 1, standby_only);
  }
};

// K017: the end that came back releases the path its peer left, at the peer's first heartbeat on the new one. The peer
// need not wait, then, for the abandon time nor for that path to fall silent, whatever release it runs: it may make the
// next move at once.
TEST_F(LivePathBackOnTheRelayTest, TheEndThatCameBackReleasesThePathItsPeerLeft) {
  releases_ = true;
  ASSERT_NO_FATAL_FAILURE(BackOnTheRelayWithThePeersPathRetiring());
  ASSERT_TRUE(SendUntil([&] { return !BState().retiring; }));
  EXPECT_FALSE(AState().standby) << "the offerer has no such path";
  ExpectBackOn(2);
  ConnectDirectLink("b-again");
  pp::amp::LinkHandle direct;
  for (const auto& seen : harness_->runtime_b->Guest().LinksOfPeer(harness_->peer_id_a)) {
    if (!seen.base.carrier_backed && seen.handle != b_dead_link_) {
      direct = seen.handle;
    }
  }
  Result moved;
  B().set->MigrateTo(direct, moved.Fn());
  ASSERT_TRUE(SendUntil([&] { return moved.done.load() && AKind() == mesh::PeerLinkKind::Direct; }));
  ASSERT_TRUE(moved.ok()) << moved.Message();
  ExpectBackOn(3);
}

// The path the peer left was silent when it left it: released, it is let go, not held as a standby that would take a
// failover nowhere until its link is found lost.
TEST_F(LivePathBackOnTheRelayTest, AReleasedPathThatWasSilentIsNoStandby) {
  releases_ = true;
  b_options_.timers.active_silence_lost = 60s; // the peer never notices the loss
  ASSERT_NO_FATAL_FAILURE(LoseOnDifferentPaths(/*a_fell_back=*/true, /*both_know=*/false));
  PumpVirtualUntil([] { return false; }, std::chrono::milliseconds(kLivePathActiveSilenceFailoverMs));
  ASSERT_NO_FATAL_FAILURE(BackOnTheRelay());
  ASSERT_TRUE(SendUntil([&] { return !BState().retiring; }));
  EXPECT_FALSE(BState().standby);
  ExpectBackOn(2);
}

// The same when the peer tried its relay in between and came back to the silent path: going back to a path is not
// hearing anything on it.
TEST_F(LivePathBackOnTheRelayTest, ASilentPathFailedOverToAgainIsNoStandby) {
  releases_ = true;
  OnDirectWithRelayStandby();
  HearEachOther();
  auto& a = *harness_->runtime_a;
  auto& b = *harness_->runtime_b;
  SetSilence(true);
  ASSERT_NO_FATAL_FAILURE(Lose(a, harness_->peer_id_b));
  ASSERT_TRUE(PumpVirtualUntil([&] { return AKind() == mesh::PeerLinkKind::Relayed; }, 2s));
  ASSERT_NO_FATAL_FAILURE(Lose(a, harness_->peer_id_r));
  ASSERT_TRUE(PumpVirtualUntil([&] { return AState().reconnecting; }, 2s));
  ASSERT_TRUE(PumpVirtualUntil([&] { return BKind() == mesh::PeerLinkKind::Relayed; }, 4s)) << "silent, so the relay";
  ASSERT_NO_FATAL_FAILURE(Lose(b, harness_->peer_id_r));
  ASSERT_TRUE(PumpVirtualUntil([&] { return BKind() == mesh::PeerLinkKind::Direct; }, 2s)) << "back on the silent one";
  ASSERT_FALSE(BState().reconnecting);
  SetSilence(false);
  ASSERT_NO_FATAL_FAILURE(TheRelayStartsAfresh());
  ASSERT_NO_FATAL_FAILURE(BackOnTheRelay());
  ASSERT_TRUE(SendUntil([&] { return !BState().retiring; }));
  EXPECT_FALSE(BState().standby);
  ExpectBackOn(2);
}

// One that was heard until the switch stays, however long its release takes to come.
TEST_F(LivePathBackOnTheRelayTest, AReleasedPathHeardUntilTheSwitchStaysTheStandby) {
  releases_ = true;
  b_options_.timers.active_silence_failover = 60s; // no path here counts as silent
  b_options_.timers.active_silence_lost = 60s;
  ASSERT_NO_FATAL_FAILURE(LoseOnDifferentPaths(/*a_fell_back=*/true, /*both_know=*/false));
  ASSERT_NO_FATAL_FAILURE(BackOnTheRelay());
  ASSERT_TRUE(SendUntil([&] { return !BState().retiring; }));
  EXPECT_TRUE(BState().standby);
  ExpectBackOn(2);
}

// A call nobody sends on releases the path it left only at the latest time, long after the last word on it: both ends
// keep it, since it was alive when they left it.
TEST_F(LivePathMigrationTest, ALateReleaseOfALivePathLeavesTheStandby) {
  ASSERT_NO_FATAL_FAILURE(LiveRelayedCallWithDirectLink());
  HearEachOther();
  Result moved;
  call_.set->MigrateTo(direct_link_, moved.Fn());
  ASSERT_TRUE(PumpVirtualUntil([&] { return moved.done.load() && BKind() != mesh::PeerLinkKind::Relayed; }, 4s));
  ASSERT_TRUE(moved.ok()) << moved.Message();
  ASSERT_FALSE(PumpVirtualUntil([&] { return AState().standby || BState().standby; },
                                std::chrono::milliseconds(kLivePathActiveSilenceLostMs)))
      << "the release comes later than a silent path is lost";
  EXPECT_TRUE(PumpVirtualUntil([&] { return AState().standby && BState().standby; },
                               std::chrono::milliseconds(kLivePathRetireAtMostMs)));
}

// Back on a direct link nothing is released: the peer would keep the dead path as its standby, and refuse the relayed
// one that this end adds next.
TEST_F(LivePathBackOnTheRelayTest, BackOnADirectLinkThePeersPathIsNotReleased) {
  ASSERT_NO_FATAL_FAILURE(LoseOnDifferentPaths(/*a_fell_back=*/true, /*both_know=*/false));
  ConnectDirectLink("b-again");
  Result back;
  call_.set->MigrateTo(LivePathSpec{}, 2s, back.Fn());
  ASSERT_TRUE(SendUntil([&] { return back.done.load() && !AState().reconnecting; }));
  ASSERT_TRUE(back.ok()) << back.Message();
  ASSERT_NE(AKind(), mesh::PeerLinkKind::Relayed);
  PumpVirtualUntil([] { return false; }, std::chrono::milliseconds(2 * kLivePathActiveHeartbeatMs));
  EXPECT_FALSE(BState().standby);
  pp::amp::LinkHandle relayed;
  for (const auto& seen : harness_->runtime_a->Guest().LinksOfPeer(harness_->peer_id_b)) {
    if (seen.base.carrier_backed) {
      relayed = seen.handle;
    }
  }
  Result added;
  call_.set->AddStandby(relayed, added.Fn());
  ASSERT_TRUE(SendUntil([&] { return added.done.load(); }));
  EXPECT_TRUE(added.ok()) << added.Message();
  ASSERT_TRUE(SendUntil([&] { return BState().standby; }));
}

// The number after its active path's says that the peer is past the path draining here: it is let go at once.
TEST_F(LivePathBackOnTheRelayTest, TheNextMovesNumberLetsThePathGo) {
  ASSERT_NO_FATAL_FAILURE(BackOnTheRelayWithThePeersPathRetiring());
  const auto ack = AskForTheNext();
  ASSERT_TRUE(ack.has_value());
  EXPECT_TRUE(ack->ok) << ack->error;
  EXPECT_FALSE(BState().retiring);
}

// The same for a standby (refused here only because it is asked for on the active path's own link).
TEST_F(LivePathBackOnTheRelayTest, AStandbysNumberLetsThePathGo) {
  ASSERT_NO_FATAL_FAILURE(BackOnTheRelayWithThePeersPathRetiring());
  const auto ack = AskForTheNext(/*standby_only=*/true);
  ASSERT_TRUE(ack.has_value());
  EXPECT_EQ(ack->error, "same path");
  EXPECT_FALSE(BState().retiring);
}

// Only a number it takes: a refused one leaves the path that is still draining.
TEST_F(LivePathBackOnTheRelayTest, AMoveRefusedForItsNumberLeavesThePathDraining) {
  ASSERT_NO_FATAL_FAILURE(BackOnTheRelayWithThePeersPathRetiring());
  const uint32_t gen = BState().active_gen;
  for (const uint32_t asked : {0u, gen, gen + 2, UINT32_MAX}) {
    const auto ack = AskB(AState().active_link, asked);
    ASSERT_TRUE(ack.has_value()) << asked;
    EXPECT_FALSE(ack->ok) << asked;
    EXPECT_EQ(ack->error, "path_gen") << asked;
    EXPECT_TRUE(BState().retiring) << asked;
  }
}

/** The offerer's direct link that comes up soon after: whether the dead one ends with it, or as Amp's table has it. */
class LivePathNextLinkTest : public LivePathBackOnTheRelayTest, public ::testing::WithParamInterface<bool> {
protected:
  void ANewDirectLinkComesUp() {
    ASSERT_NO_FATAL_FAILURE(BackOnTheRelayWithThePeersPathRetiring());
    ConnectDirectLink("b-again");
    if (GetParam()) {
      ASSERT_TRUE(EndAtB(b_dead_link_));
      ASSERT_TRUE(SendUntil([&] { return !BState().retiring; }));
    }
  }
};

TEST_P(LivePathNextLinkTest, TheMoveOntoItLands) {
  ASSERT_NO_FATAL_FAILURE(ANewDirectLinkComesUp());
  Result direct;
  call_.set->MigrateTo(direct_link_, direct.Fn());
  ASSERT_TRUE(SendUntil([&] { return direct.done.load(); }));
  ASSERT_TRUE(direct.ok()) << direct.Message();
  ExpectBackOn(3);
  EXPECT_EQ(AKind(), mesh::PeerLinkKind::Direct);
  EXPECT_EQ(BKind(), mesh::PeerLinkKind::Direct);
}

TEST_P(LivePathNextLinkTest, ItIsTakenAsTheStandby) {
  ASSERT_NO_FATAL_FAILURE(ANewDirectLinkComesUp());
  Result added;
  call_.set->AddStandby(direct_link_, added.Fn());
  ASSERT_TRUE(SendUntil([&] { return added.done.load(); }));
  ASSERT_TRUE(added.ok()) << added.Message();
  ASSERT_TRUE(SendUntil([&] { return BState().standby; }));
  EXPECT_FALSE(BState().retiring);
  ExpectBackOn(2);
  EXPECT_EQ(BKind(), mesh::PeerLinkKind::Relayed) << "a standby moves nothing";
}

INSTANTIATE_TEST_SUITE_P(TheDeadLink, LivePathNextLinkTest, ::testing::Bool(),
                         [](const auto& info) { return info.param ? "Ends" : "AsAmpHasIt"; });

// An older peer refuses that move until it has let its path go, ten seconds at most. The refusal costs the session
// nothing: it stays on the relay with its frames, and the same move lands afterwards.
TEST_F(LivePathBackOnTheRelayTest, AnOlderPeersRefusalLeavesTheSessionOnTheRelay) {
  ASSERT_NO_FATAL_FAILURE(BackOnTheRelayWithThePeersPathRetiring());
  b_->paths->SetBusyForTest(true);
  ConnectDirectLink("b-again");
  Result refused;
  call_.set->MigrateTo(direct_link_, refused.Fn());
  ASSERT_TRUE(SendUntil([&] { return refused.done.load(); }));
  ASSERT_FALSE(refused.ok());
  EXPECT_NE(refused.Message().find("busy"), std::string::npos) << refused.Message();
  ExpectBackOn(2);
  EXPECT_EQ(AKind(), mesh::PeerLinkKind::Relayed);
  EXPECT_EQ(BKind(), mesh::PeerLinkKind::Relayed);

  ASSERT_TRUE(
      PumpVirtualUntil([&] { return !BState().retiring; }, std::chrono::milliseconds(kLivePathRetireAbandonMs + 1000)));
  b_->paths->SetBusyForTest(false);
  ConnectDirectLink("b-later");
  Result direct;
  call_.set->MigrateTo(direct_link_, direct.Fn());
  ASSERT_TRUE(SendUntil([&] { return direct.done.load(); }));
  ASSERT_TRUE(direct.ok()) << direct.Message();
  ExpectBackOn(3);
  EXPECT_EQ(BKind(), mesh::PeerLinkKind::Direct);
}

// The end that never noticed may be the one to move next (it is the offerer, or a punch landed at it). It has a path to
// let go of, which the peer will not release: it waits until that path has been silent as long as a lost one, no longer.
// What it answers to a move onto the link it is on tells the two apart.
TEST_F(LivePathBackOnTheRelayTest, AnEndWhosePeerReleasesNothingMovesOnOnceThePathIsSilent) {
  ASSERT_NO_FATAL_FAILURE(BackOnTheRelayWithThePeersPathRetiring());
  const auto move_onto = [&](const pp::amp::LinkHandle link, Result& moved) {
    B().set->MigrateTo(link, moved.Fn());
    ASSERT_TRUE(SendUntil([&] { return moved.done.load(); }));
  };
  Result early;
  ASSERT_NO_FATAL_FAILURE(move_onto(BState().active_link, early));
  EXPECT_EQ(early.err.load(), LivePathErr::InProgress) << "too soon to say";
  EXPECT_TRUE(BState().retiring);
  PumpVirtualUntil(
      [&] {
        SendNext();
        return false;
      },
      std::chrono::milliseconds(kLivePathActiveSilenceLostMs));
  ASSERT_TRUE(BState().retiring) << "it stays until this end wants to move";
  Result silent;
  ASSERT_NO_FATAL_FAILURE(move_onto(BState().active_link, silent));
  EXPECT_EQ(silent.err.load(), LivePathErr::AlreadyOnLink) << "the draining path stands in the way no more";

  ConnectDirectLink("b-again");
  pp::amp::LinkHandle direct;
  for (const auto& seen : harness_->runtime_b->Guest().LinksOfPeer(harness_->peer_id_a)) {
    if (!seen.base.carrier_backed && seen.handle != b_dead_link_) {
      direct = seen.handle;
    }
  }
  ASSERT_TRUE(direct.valid());
  Result moved;
  ASSERT_NO_FATAL_FAILURE(move_onto(direct, moved));
  ASSERT_TRUE(moved.ok()) << moved.Message();
  ASSERT_TRUE(SendUntil([&] { return AKind() == mesh::PeerLinkKind::Direct; }));
  ExpectBackOn(3);
  EXPECT_EQ(BKind(), mesh::PeerLinkKind::Direct);
}

// An end that drove the switch releases the path it left itself (after 5 s here: the peer sends no media), and moves on
// only then: a silent path is no reason to skip that, for the peer waits for the release.
TEST_F(LivePathMigrationTest, AnEndThatDroveTheSwitchReleasesItsPathBeforeItMovesOn) {
  LiveRelayedCallWithDirectLink();
  Result moved;
  call_.set->MigrateTo(direct_link_, moved.Fn());
  ASSERT_TRUE(PumpVirtualUntil([&] { return moved.done.load() && BKind() == mesh::PeerLinkKind::Direct; }, 2s));
  ASSERT_TRUE(moved.ok()) << moved.Message();
  PumpVirtualUntil([] { return false; }, std::chrono::milliseconds(kLivePathActiveSilenceLostMs + 500));
  ASSERT_TRUE(AState().retiring);
  Result early;
  call_.set->AddStandby(LivePathSpec{}, 1s, early.Fn());
  ASSERT_TRUE(PumpVirtualUntil([&] { return early.done.load(); }, 1s));
  EXPECT_EQ(early.err.load(), LivePathErr::InProgress);
  EXPECT_TRUE(PumpVirtualUntil([&] { return AState().standby && BState().standby; }, 3s))
      << "released: the relay path is both ends' standby";
}

// The same with an added standby (path 1): the answerer failed over to it, the offerer lost it first and never did.
TEST_F(LivePathNumberTest, AnAddedStandbysNumberIsOfferedToo) {
  LiveRelayedCallWithDirectLink();
  Result added;
  call_.set->AddStandby(direct_link_, added.Fn());
  ASSERT_TRUE(SendUntil([&] { return added.done.load() && BState().standby; }));
  ASSERT_TRUE(added.ok()) << added.Message();
  HearEachOther();
  SetSilence(true);
  ASSERT_NO_FATAL_FAILURE(Lose(*harness_->runtime_a, harness_->peer_id_b));
  ASSERT_TRUE(PumpVirtualUntil([&] { return !AState().standby; }, 2s));
  ASSERT_NO_FATAL_FAILURE(Lose(*harness_->runtime_b, harness_->peer_id_r));
  ASSERT_TRUE(PumpVirtualUntil([&] { return BKind() == mesh::PeerLinkKind::Direct; }, 2s));
  ASSERT_NO_FATAL_FAILURE(Lose(*harness_->runtime_b, harness_->peer_id_a));
  ASSERT_NO_FATAL_FAILURE(Lose(*harness_->runtime_a, harness_->peer_id_r));
  ASSERT_TRUE(PumpVirtualUntil([&] { return AState().reconnecting && BState().reconnecting; }, 8s));
  ASSERT_EQ(AState().active_gen, 0u);
  ASSERT_EQ(BState().active_gen, 1u);
  SetSilence(false);
  ConnectDirectLink("b-again");
  b_->paths->SetTakesOnlyNextNumberForTest(true);
  Result moved;
  call_.set->MigrateTo(LivePathSpec{}, 2s, moved.Fn());
  ASSERT_TRUE(SendUntil([&] { return moved.done.load(); }));
  ASSERT_TRUE(moved.ok()) << moved.Message();
  ExpectBackOn(2);
}

// A set without a path follows its peer's number, a new path's and not far past the highest it held; every other is
// refused, and the set waits on unharmed.
TEST_F(LivePathNumberTest, WithoutAPathNumbersOutOfBoundsAreRefused) {
  ASSERT_NO_FATAL_FAILURE(LoseOnDifferentPaths(/*a_fell_back=*/true));
  constexpr uint32_t kHighestHeld = 1;
  for (const uint32_t gen : {0u, kHighestHeld + kLivePathNumberAhead + 1, UINT32_MAX}) {
    const auto ack = AskB(direct_link_, gen);
    ASSERT_TRUE(ack.has_value()) << gen;
    EXPECT_FALSE(ack->ok) << gen;
    EXPECT_EQ(ack->error, "path_gen") << gen;
    EXPECT_TRUE(BState().reconnecting);
  }
  const auto add = AskB(direct_link_, 1, /*standby_only=*/true);
  ASSERT_TRUE(add.has_value());
  EXPECT_FALSE(add->ok) << "a standby is added beside a path: its number is strict";
  const auto last = AskB(direct_link_, kHighestHeld + kLivePathNumberAhead);
  ASSERT_TRUE(last.has_value());
  EXPECT_TRUE(last->ok) << last->error;
  EXPECT_EQ(B().log->gone.load(), 0);
}

// A set on a path takes the next number and no other: a late or repeated request never moves a live call.
TEST_F(LivePathNumberTest, OnAPathOnlyTheNextNumberIsTaken) {
  ASSERT_NO_FATAL_FAILURE(OnDirectWithRelayStandby());
  ASSERT_EQ(BState().active_gen, 1u);
  for (const uint32_t gen : {0u, 1u, 3u, UINT32_MAX}) {
    const auto ack = AskB(direct_link_, gen);
    ASSERT_TRUE(ack.has_value()) << gen;
    EXPECT_FALSE(ack->ok) << gen;
    EXPECT_EQ(ack->error, "path_gen") << gen;
    EXPECT_EQ(BState().active_gen, 1u);
  }
  EXPECT_FALSE(BState().reconnecting);
  ExpectMediaFlows("the call never moved");
}

// One end lost the path (its peer went quiet) and closed it. That close, with no bye, is a lost path at the other
// end too: both keep the set, and the offerer's move onto a new link brings it back.
TEST_F(LivePathMigrationTest, APathClosedWithoutByeIsLostAtBothEndsAndTheSessionComesBack) {
  LiveRelayedCallWithDirectLink(/*with_direct=*/false);
  (void)PumpVirtualUntil(
      [&] {
        SendNext();
        return false;
      },
      700ms);
  a_->paths->SetSilencedKindForTest(mesh::PeerLinkKind::Relayed);
  EXPECT_TRUE(PumpVirtualUntil(
      [&] {
        SendNext();
        return AState().reconnecting && BState().reconnecting;
      },
      8s))
      << "B lost the path to the silence and closed it; A took that close as a lost path";
  harness_->PumpUntil([&] { return call_.log->lost.load() > 0 && B().log->lost.load() > 0; }, 1000);
  EXPECT_EQ(call_.log->lost.load(), 1);
  EXPECT_EQ(B().log->lost.load(), 1);
  EXPECT_EQ(call_.log->gone.load(), 0) << "a bare peer_close is no hang-up";
  EXPECT_EQ(AState().phase, LivePathSetState::Phase::Ready) << "kept for the reconnect window";

  a_->paths->SetSilencedKindForTest(mesh::PeerLinkKind::Unknown);
  ConnectDirectLink();
  Result moved;
  call_.set->MigrateTo(LivePathSpec{}, 2s, moved.Fn());
  ASSERT_TRUE(SendUntil([&] { return moved.done.load() && !BState().reconnecting; }));
  ASSERT_TRUE(moved.ok()) << moved.Message();
  EXPECT_FALSE(AState().reconnecting);
  EXPECT_FALSE(BState().reconnecting);
  ExpectMediaFlows("frames flow again");
}

// The call's link dies while the peer is still connected on another one (a dual-dial election dropped the link the
// call had bound). The offerer moves the set there at once and neither end reports a loss.
TEST_F(LivePathMigrationTest, LostLinkWithAnotherLinkToThePeerRebindsQuietly) {
  LiveRelayedCallWithDirectLink();
  HearEachOther();
  harness_->io_r->SetDropRate(1.0);
  for (int i = 0; i < 60 && AKind() == mesh::PeerLinkKind::Relayed && BKind() == mesh::PeerLinkKind::Relayed; ++i) {
    harness_->clock->Advance(250);
    SendNext();
    harness_->PumpAll();
  }
  EXPECT_TRUE(PumpVirtualUntil(
      [&] {
        SendNext();
        return AKind() == mesh::PeerLinkKind::Direct && BKind() == mesh::PeerLinkKind::Direct &&
               !AState().reconnecting && !BState().reconnecting;
      },
      3s))
      << "both ends on the surviving direct link";
  PumpVirtualUntil(
      [&] {
        SendNext();
        return false;
      },
      std::chrono::milliseconds(kLivePathQuietRebindGraceMs + 300));
  EXPECT_EQ(call_.log->lost.load(), 0);
  EXPECT_EQ(B().log->lost.load(), 0);
  EXPECT_FALSE(AState().standby) << "the dead relay leaves no standby behind";
  EXPECT_FALSE(BState().standby);
  EXPECT_EQ(call_.log->path.load(), mesh::PeerLinkKind::Direct);
  EXPECT_EQ(B().log->path.load(), mesh::PeerLinkKind::Direct);
  ExpectMediaFlows("frames flow on the direct link");
}

// A second path joins as the warm standby (`path_add`) while TX stays; losing the active path fails over.
TEST_F(LivePathMigrationTest, AddedStandbyKeepsTheSessionWhereItIsAndTakesOverOnLoss) {
  LiveRelayedCallWithDirectLink();
  Result added;
  call_.set->AddStandby(LivePathSpec{}, 2s, added.Fn());
  ASSERT_TRUE(SendUntil([&] { return added.done.load() && BState().standby; }));
  ASSERT_TRUE(added.ok()) << added.Message();
  EXPECT_EQ(AKind(), mesh::PeerLinkKind::Relayed) << "TX did not move";
  EXPECT_EQ(BKind(), mesh::PeerLinkKind::Relayed);
  EXPECT_EQ(AState().standby_kind, mesh::PeerLinkKind::Direct);
  EXPECT_EQ(BState().standby_kind, mesh::PeerLinkKind::Direct);
  EXPECT_EQ(call_.log->path_changes.load(), 0) << "no path change reported";
  harness_->PumpUntil([&] { return BFrames() >= seq_; }, 2000);
  std::vector<uint32_t> expected(seq_);
  for (uint32_t i = 0; i < seq_; ++i) {
    expected[i] = i + 1;
  }
  EXPECT_EQ(B().log->Seqs(), expected) << "every frame once, in order";

  Result second;
  call_.set->AddStandby(LivePathSpec{}, 2s, second.Fn());
  harness_->PumpUntil([&] { return second.done.load(); }, 500);
  EXPECT_EQ(second.err.load(), LivePathErr::StandbyPresent) << "one standby per set";

  harness_->io_r->SetDropRate(1.0);
  for (int i = 0; i < 60 && !(AKind() == mesh::PeerLinkKind::Direct && BKind() == mesh::PeerLinkKind::Direct); ++i) {
    harness_->clock->Advance(250);
    SendNext();
    harness_->PumpAll();
  }
  EXPECT_EQ(AKind(), mesh::PeerLinkKind::Direct);
  EXPECT_EQ(BKind(), mesh::PeerLinkKind::Direct);
  EXPECT_EQ(call_.log->lost.load(), 0) << "a failover, not a reconnect";
  EXPECT_EQ(call_.log->gone.load() + B().log->gone.load(), 0);
}

// A standby carries nothing until a failover, so the call's own control channel keeps its link hot — at both
// ends — and only while the set holds it.
TEST_F(LivePathMigrationTest, AStandbyKeepsItsLinkHotOnlyWhileTheSessionHoldsIt) {
  LiveRelayedCallWithDirectLink();
  harness_->runtime_a->MarkWarm("b-direct"); // chat to the same peer
  Result added;
  call_.set->AddStandby(direct_link_, added.Fn());
  ASSERT_TRUE(SendUntil([&] { return added.done.load() && BState().standby; }));
  ASSERT_TRUE(added.ok()) << added.Message();
  const auto tiers = [&] {
    std::pair<pp::amp::KeepaliveTier, pp::amp::KeepaliveTier> out{};
    if (const auto a = harness_->runtime_a->SnapshotOf(direct_link_)) {
      out.first = a->keepalive_tier;
    }
    if (const auto b = harness_->runtime_b->SnapshotByPeerId(harness_->peer_id_a);
        b.handle.valid() && !b.base.carrier_backed) {
      out.second = b.keepalive_tier;
    }
    return out;
  };
  EXPECT_EQ(tiers().first, pp::amp::KeepaliveTier::Hot) << "the standby keeps the link hot";
  EXPECT_EQ(tiers().second, pp::amp::KeepaliveTier::Hot) << "at the far end too";
  call_.set->Close(false);
  for (int i = 0; i < 50; ++i) {
    harness_->PumpAll();
  }
  EXPECT_EQ(tiers().first, pp::amp::KeepaliveTier::Warm) << "the call is over: chat's warm mark, not hot";
  EXPECT_EQ(tiers().second, pp::amp::KeepaliveTier::None) << "the far end held it for the call only";
}

// Amp v9 keeps no order across a link's channels: a peer that let its standby go and at once added a fresh one on the
// same link may have its `path_add` read before the old standby's close. The fresh channels replace the old ones —
// the add is not refused as "standby present".
TEST_F(LivePathMigrationTest, AFreshPathAddOnTheStandbysLinkReplacesItsOldChannels) {
  LiveRelayedCallWithDirectLink();
  Result added;
  call_.set->AddStandby(direct_link_, added.Fn());
  ASSERT_TRUE(SendUntil([&] { return added.done.load() && BState().standby; }));
  ASSERT_TRUE(added.ok()) << added.Message();
  // As A would send it, on a fresh control channel on the same link, while B still holds the old standby.
  const auto ack = AskB(direct_link_, BState().active_gen + 1, /*standby_only=*/true);
  ASSERT_TRUE(ack.has_value());
  EXPECT_TRUE(ack->ok) << ack->error;
}

// A `path_add` the peer never answers: the add times out and the set is unharmed.
TEST_F(LivePathMigrationTest, AnUnansweredStandbyAddLeavesTheSessionWithoutAStandby) {
  a_options_.timers.migrate_timeout = 300ms;
  LiveRelayedCallWithDirectLink();
  b_->paths->SetIgnorePathRequestsForTest(true);
  Result added;
  call_.set->AddStandby(direct_link_, added.Fn());
  EXPECT_TRUE(PumpVirtualUntil(
      [&] {
        SendNext();
        return added.done.load();
      },
      3s));
  EXPECT_EQ(added.err.load(), LivePathErr::Timeout);
  EXPECT_FALSE(AState().standby);
  EXPECT_EQ(AKind(), mesh::PeerLinkKind::Relayed);
  EXPECT_EQ(call_.log->gone.load() + B().log->gone.load(), 0);
}

// The link a call just moved onto dies while the path it left is still retiring: both ends go back onto that one.
TEST_F(LivePathMigrationTest, NewPathDyingBeforeTheReleaseFallsBackToThePathItLeft) {
  LiveRelayedCallWithDirectLink();
  Result moved;
  call_.set->MigrateTo(direct_link_, moved.Fn());
  ASSERT_TRUE(SendUntil([&] { return moved.done.load() && BKind() == mesh::PeerLinkKind::Direct; }));
  ASSERT_TRUE(moved.ok()) << moved.Message();
  ASSERT_TRUE(AState().retiring) << "the relay path is still draining";
  ASSERT_GT(harness_->runtime_a->RequestDropLink("b-direct"), 0u);
  SendUntil([&] { return AKind() == mesh::PeerLinkKind::Relayed && BKind() == mesh::PeerLinkKind::Relayed; });
  EXPECT_EQ(AKind(), mesh::PeerLinkKind::Relayed);
  EXPECT_EQ(BKind(), mesh::PeerLinkKind::Relayed);
  EXPECT_FALSE(AState().reconnecting);
  EXPECT_FALSE(BState().reconnecting);
  EXPECT_EQ(call_.log->path.load(), mesh::PeerLinkKind::Relayed);
  ExpectMediaFlows("frames flow on the relay again");
  PumpVirtualUntil(
      [&] {
        SendNext();
        return false;
      },
      std::chrono::milliseconds(kLivePathQuietRebindGraceMs + 300));
  EXPECT_EQ(call_.log->lost.load(), 0);
  EXPECT_EQ(B().log->lost.load(), 0);
  EXPECT_EQ(call_.log->gone.load() + B().log->gone.load(), 0);
}

/**
 * The offerer moved the call from the relay onto a direct link, lost that link and went back onto the relay path it was
 * leaving, before the answerer noticed: there the dead link's path is still the active one, and the relay path, the one
 * the offerer sends on, is still retiring.
 */
class LivePathPeerWentBackTest : public LivePathNumberTest {
protected:
  void OffererWentBackUnnoticed() {
    LiveRelayedCallWithDirectLink();
    relay_link_ = AState().active_link;
    Result moved;
    call_.set->MigrateTo(direct_link_, moved.Fn());
    ASSERT_TRUE(SendUntil([&] { return moved.done.load() && BKind() == mesh::PeerLinkKind::Direct; }));
    ASSERT_TRUE(moved.ok()) << moved.Message();
    b_dead_link_ = BState().active_link;
    ASSERT_NO_FATAL_FAILURE(Lose(*harness_->runtime_a, harness_->peer_id_b));
    ASSERT_TRUE(SendUntil([&] { return AKind() == mesh::PeerLinkKind::Relayed; }));
    EXPECT_EQ(AState().active_gen, 0u);
    EXPECT_FALSE(AState().retiring);
    ExpectUnnoticed();
  }
  void ExpectUnnoticed() {
    EXPECT_EQ(BState().active_gen, 1u) << "the case these tests are for: the answerer has not noticed";
    EXPECT_TRUE(BState().retiring) << "the path the offerer is on stays";
  }
  /** The offerer's next number is the answerer's own: refused, and the answerer lets nothing go. */
  void ExpectRefusedAndHeard(const bool standby_only) {
    const auto ack = AskB(relay_link_, AState().active_gen + 1, standby_only);
    ASSERT_TRUE(ack.has_value());
    EXPECT_FALSE(ack->ok);
    EXPECT_EQ(ack->error, "path_gen");
    ExpectUnnoticed();
    ExpectMediaFlows("the offerer is heard on the relay path");
  }
  /** The link the offerer dials from its new address, the answerer's dead one ending for it. */
  void OffererDialsFromAnotherAddress() {
    auto moved_to = harness_->addr_a;
    moved_to.port = static_cast<uint16_t>(moved_to.port + 1000);
    harness_->io_a->Rebind(moved_to);
    ASSERT_NO_FATAL_FAILURE(ConnectDirectLink("b-winner"));
    ASSERT_TRUE(EndAtB(b_dead_link_));
    ASSERT_TRUE(SendUntil([&] { return BKind() == mesh::PeerLinkKind::Relayed; }));
  }
  /** Both ends on the path the offerer went back onto, with nothing left to let go of. */
  void ExpectBothWentBack() {
    for (const auto& state : {AState(), BState()}) {
      EXPECT_EQ(state.active_kind, mesh::PeerLinkKind::Relayed);
      EXPECT_EQ(state.active_gen, 0u);
      EXPECT_FALSE(state.retiring);
    }
  }
  pp::amp::LinkHandle relay_link_{};
};

TEST_F(LivePathPeerWentBackTest, AMoveAskedForBeforeTheAnswererNoticedLetsNothingGo) {
  ASSERT_NO_FATAL_FAILURE(OffererWentBackUnnoticed());
  ASSERT_NO_FATAL_FAILURE(ExpectRefusedAndHeard(/*standby_only=*/false));
  EXPECT_EQ(call_.log->lost.load() + B().log->lost.load(), 0);
}

TEST_F(LivePathPeerWentBackTest, AStandbyAskedForBeforeTheAnswererNoticedLetsNothingGo) {
  ASSERT_NO_FATAL_FAILURE(OffererWentBackUnnoticed());
  ASSERT_NO_FATAL_FAILURE(ExpectRefusedAndHeard(/*standby_only=*/true));
  EXPECT_EQ(call_.log->lost.load() + B().log->lost.load(), 0);
}

// Nor does the answerer let the path go for a move of its own while the offerer is heard on it, however long that takes.
TEST_F(LivePathPeerWentBackTest, AMoveOfTheAnswerersOwnWaitsWhileTheOffererIsHeardOnThatPath) {
  ASSERT_NO_FATAL_FAILURE(OffererWentBackUnnoticed());
  PumpVirtualUntil(
      [&] {
        SendNext();
        return false;
      },
      std::chrono::milliseconds(kLivePathActiveSilenceLostMs + 500));
  ExpectUnnoticed();
  Result own;
  B().set->AddStandby(LivePathSpec{}, 1s, own.Fn());
  ASSERT_TRUE(SendUntil([&] { return own.done.load(); }));
  EXPECT_EQ(own.err.load(), LivePathErr::InProgress);
  ExpectUnnoticed();
  ExpectMediaFlows("the offerer is heard on the relay path");
}

TEST_F(LivePathPeerWentBackTest, ANewDirectLinkBringsTheAnswererBackAndTheMoveLands) {
  ASSERT_NO_FATAL_FAILURE(OffererWentBackUnnoticed());
  ASSERT_NO_FATAL_FAILURE(OffererDialsFromAnotherAddress());
  ExpectBothWentBack();
  Result moved;
  call_.set->MigrateTo(direct_link_, moved.Fn());
  ASSERT_TRUE(SendUntil([&] { return moved.done.load() && BKind() == mesh::PeerLinkKind::Direct; }));
  ASSERT_TRUE(moved.ok()) << moved.Message();
  EXPECT_EQ(AState().active_gen, 1u);
  EXPECT_EQ(BState().active_gen, 1u);
  ExpectMediaFlows("on the link that won");
  EXPECT_EQ(call_.log->lost.load() + B().log->lost.load(), 0);
}

TEST_F(LivePathPeerWentBackTest, AMoveThatFailsAfterwardsLeavesBothOnTheRelayPath) {
  a_options_.timers.migrate_timeout = 300ms;
  ASSERT_NO_FATAL_FAILURE(OffererWentBackUnnoticed());
  ASSERT_NO_FATAL_FAILURE(OffererDialsFromAnotherAddress());
  b_->paths->SetIgnorePathRequestsForTest(true);
  Result moved;
  call_.set->MigrateTo(direct_link_, moved.Fn());
  ASSERT_TRUE(PumpVirtualUntil(
      [&] {
        SendNext();
        return moved.done.load();
      },
      3s));
  EXPECT_FALSE(moved.ok());
  ExpectBothWentBack();
  ExpectMediaFlows("still on the relay path");
  EXPECT_EQ(call_.log->lost.load() + B().log->lost.load(), 0);
}

// With nothing to end the dead link the answerer stays on it, for silence is not looked at while a path drains. It drops
// that path at the abandon time, with the offerer on it: both reconnect, and the next path brings the call back.
TEST_F(LivePathPeerWentBackTest, ADeadLinkThatStaysUpCostsBothTheirPathAtTheAbandonTime) {
  ASSERT_NO_FATAL_FAILURE(OffererWentBackUnnoticed());
  const auto for_ms = [&](const int64_t ms) {
    PumpVirtualUntil(
        [&] {
          SendNext();
          return AState().reconnecting && BState().reconnecting;
        },
        std::chrono::milliseconds(ms));
  };
  for_ms(kLivePathRetireAbandonMs - 1000);
  ExpectUnnoticed();
  EXPECT_FALSE(AState().reconnecting);
  for_ms(2000);
  ASSERT_TRUE(AState().reconnecting && BState().reconnecting);
  EXPECT_EQ(call_.log->gone.load() + B().log->gone.load(), 0);
  ASSERT_TRUE(EndAtB(b_dead_link_));
  ConnectDirectLink("b-again");
  Result back;
  call_.set->MigrateTo(direct_link_, back.Fn());
  ASSERT_TRUE(SendUntil([&] { return back.done.load(); }));
  ASSERT_TRUE(back.ok()) << back.Message();
  ExpectBackOn(AState().active_gen);
}

// ... and with another direct link to the peer up (the election's winner), the driver moves onto it at once — not after
// the auto-upgrade backoff, by which time an unused cold link is dead.
TEST_F(LivePathMigrationTest, AfterFallingBackTheSessionTakesTheSurvivingDirectLinkAtOnce) {
  LiveRelayedCallWithDirectLink();
  call_.set->SetAutoUpgrade(true); // the paths' own move arms its 10 s backoff
  EXPECT_TRUE(PumpVirtualUntil(
      [&] {
        SendNext();
        return AKind() == mesh::PeerLinkKind::Direct && BKind() == mesh::PeerLinkKind::Direct;
      },
      3s));
  ASSERT_TRUE(AState().retiring) << "the relay path is still draining";
  ASSERT_GT(harness_->runtime_a->RequestDropLink("b-direct"), 0u);
  EXPECT_TRUE(PumpVirtualUntil(
      [&] {
        SendNext();
        return AKind() == mesh::PeerLinkKind::Relayed;
      },
      2s));
  ConnectDirectLink("b-direct-2");
  EXPECT_TRUE(PumpVirtualUntil(
      [&] {
        SendNext();
        return AKind() == mesh::PeerLinkKind::Direct && BKind() == mesh::PeerLinkKind::Direct;
      },
      3s))
      << "on the surviving direct link well inside the 10 s backoff";
  EXPECT_EQ(call_.log->lost.load(), 0);
  EXPECT_EQ(call_.log->gone.load() + B().log->gone.load(), 0);
}

// The candidate link is lost mid-migration: the driver may take the winning direct link at once.
TEST_F(LivePathMigrationTest, LostCandidateLinkDoesNotHoldBackTheNextDirectLink) {
  LiveRelayedCallWithDirectLink();
  b_->paths->SetIgnorePathRequestsForTest(true); // keep the first migration in flight
  call_.set->SetAutoUpgrade(true);
  EXPECT_TRUE(PumpVirtualUntil(
      [&] {
        SendNext();
        return AState().candidate;
      },
      2s));
  ASSERT_GT(harness_->runtime_a->RequestDropLink("b-direct"), 0u);
  EXPECT_TRUE(PumpVirtualUntil(
      [&] {
        SendNext();
        return !AState().candidate;
      },
      2s))
      << "abandoned: candidate link lost";
  b_->paths->SetIgnorePathRequestsForTest(false);
  ConnectDirectLink("b-direct-2");
  EXPECT_TRUE(PumpVirtualUntil(
      [&] {
        SendNext();
        return AKind() == mesh::PeerLinkKind::Direct && BKind() == mesh::PeerLinkKind::Direct;
      },
      3s))
      << "well inside the 10 s backoff";
  EXPECT_EQ(call_.log->gone.load() + B().log->gone.load(), 0);
}

// A candidate that goes away mid-migration is abandoned: the set stays on its path, unharmed, at both ends.
TEST_F(LivePathMigrationTest, LostCandidateLeavesTheSessionOnItsPath) {
  LiveRelayedCallWithDirectLink();
  Result moved;
  call_.set->MigrateTo(direct_link_, moved.Fn());
  ASSERT_GT(harness_->runtime_a->RequestDropLink("b-direct"), 0u);
  ASSERT_TRUE(SendUntil([&] { return moved.done.load(); }));
  EXPECT_FALSE(moved.ok()) << "the migration did not complete";
  EXPECT_EQ(AKind(), mesh::PeerLinkKind::Relayed);
  EXPECT_EQ(AState().phase, LivePathSetState::Phase::Ready);
  EXPECT_EQ(BState().phase, LivePathSetState::Phase::Ready);
  EXPECT_FALSE(AState().candidate);
  harness_->PumpUntil([&] { return !BState().candidate; }, 500);
  EXPECT_FALSE(BState().candidate) << "the peer dropped its half too";
  ExpectMediaFlows("frames still flow on the relay");
  EXPECT_EQ(call_.log->gone.load() + B().log->gone.load(), 0);
}

// A `migrate` the peer never answers: the driver gives up at its timeout and the set stays on its path.
TEST_F(LivePathMigrationTest, AnUnansweredMigrateLeavesTheSessionOnItsPath) {
  a_options_.timers.migrate_timeout = 200ms;
  LiveRelayedCallWithDirectLink();
  b_->paths->SetIgnorePathRequestsForTest(true);
  Result moved;
  call_.set->MigrateTo(direct_link_, moved.Fn());
  EXPECT_TRUE(PumpVirtualUntil(
      [&] {
        SendNext();
        return moved.done.load();
      },
      3s));
  ASSERT_FALSE(moved.ok());
  EXPECT_EQ(moved.err.load(), LivePathErr::Timeout);
  EXPECT_NE(moved.Message().find("timed out"), std::string::npos) << moved.Message();
  EXPECT_EQ(AKind(), mesh::PeerLinkKind::Relayed);
  EXPECT_EQ(AState().phase, LivePathSetState::Phase::Ready);
  EXPECT_EQ(BState().phase, LivePathSetState::Phase::Ready);
}

// Either end may migrate (the answerer can be the one that notices the path is bad).
TEST_F(LivePathMigrationTest, TheAnswererMayMigrateToo) {
  LiveRelayedCallWithDirectLink();
  Result moved;
  B().set->MigrateTo(LivePathSpec{}, 2s, moved.Fn());
  ASSERT_TRUE(SendUntil([&] { return moved.done.load() && AKind() == mesh::PeerLinkKind::Direct; }));
  ASSERT_TRUE(moved.ok()) << moved.Message();
  EXPECT_EQ(AKind(), mesh::PeerLinkKind::Direct);
  EXPECT_EQ(BKind(), mesh::PeerLinkKind::Direct);
}

// Both ends start a migration at once: the glare winner's (the offerer's) goes ahead; the other yields and answers it.
TEST_F(LivePathMigrationTest, SimultaneousMigrationsTheOffererWins) {
  LiveRelayedCallWithDirectLink();
  Result a_moved;
  Result b_moved;
  call_.set->MigrateTo(direct_link_, a_moved.Fn());
  B().set->MigrateTo(LivePathSpec{}, 2s, b_moved.Fn());
  ASSERT_TRUE(SendUntil([&] { return a_moved.done.load() && b_moved.done.load(); }));
  EXPECT_TRUE(a_moved.ok()) << a_moved.Message();
  EXPECT_FALSE(b_moved.ok()) << "the answerer's own attempt yields";
  harness_->PumpUntil([&] { return BKind() == mesh::PeerLinkKind::Direct; }, 500);
  EXPECT_EQ(AKind(), mesh::PeerLinkKind::Direct);
  EXPECT_EQ(BKind(), mesh::PeerLinkKind::Direct);
  EXPECT_EQ(AState().active_gen, 1u) << "moved exactly once";
}

// An offerer that joined the answerer's hello still wins the glare (the paths' half): the role the caller gives — not
// the PeerId order — decides the glare. The offerer is made the PeerId loser here; it still drives.
TEST_F(LivePathMigrationTest, TheOffererTheCallerNamesWinsMigrationGlareWhateverThePeerIdOrder) {
  MakeEnds();
  auto nested = EstablishNestedPairPath();
  ASSERT_TRUE(nested) << nested.error().message;
  const bool b_offers = !LocalWinsLivePathGlare(false, false, harness_->peer_id_b, harness_->peer_id_a);
  // The offerer is the PeerId loser. A dials either way (B has no route to A but the nested link A made).
  call_ = a_->Place(harness_->peer_id_b, tag_, /*offerer=*/!b_offers);
  harness_->PumpUntil([&] { return call_.log->ready.load() && B() && B().log->ready.load(); }, 2500);
  ASSERT_TRUE(call_.log->ready.load());
  ConnectDirectLink();
  LiveCallEnd::Call offerer = b_offers ? B() : call_;
  LiveCallEnd::Call answerer = b_offers ? call_ : B();
  ASSERT_EQ(offerer.set->State().phase, LivePathSetState::Phase::Ready);
  Result off_moved;
  Result ans_moved;
  offerer.set->MigrateTo(LivePathSpec{}, 2s, off_moved.Fn());
  answerer.set->MigrateTo(LivePathSpec{}, 2s, ans_moved.Fn());
  for (int i = 0; i < 400 && !(off_moved.done.load() && ans_moved.done.load()); ++i) {
    harness_->PumpAll();
  }
  ASSERT_TRUE(off_moved.done.load() && ans_moved.done.load());
  EXPECT_TRUE(off_moved.ok()) << "the offerer drives: " << off_moved.Message();
  EXPECT_FALSE(ans_moved.ok()) << "the answerer's own attempt yields";
  harness_->PumpUntil([&] { return answerer.set->State().active_kind == mesh::PeerLinkKind::Direct; }, 500);
  EXPECT_EQ(offerer.set->State().active_kind, mesh::PeerLinkKind::Direct);
  EXPECT_EQ(answerer.set->State().active_kind, mesh::PeerLinkKind::Direct);
}

// TX-only escalation, make-before-break: a set on a direct link moves onto the relay; the automatic upgrade never
// takes it back onto the link it left.
TEST_F(LivePathMigrationTest, MovedToTheRelayItStaysOffTheLinkItLeft) {
  LiveRelayedCallWithDirectLink();
  Result to_direct;
  call_.set->MigrateTo(direct_link_, to_direct.Fn());
  ASSERT_TRUE(SendUntil([&] { return to_direct.done.load() && BKind() == mesh::PeerLinkKind::Direct; }));
  ASSERT_TRUE(to_direct.ok()) << to_direct.Message();
  ASSERT_TRUE(PumpVirtualUntil(
      [&] {
        SendNext();
        return !AState().retiring && !BState().retiring;
      },
      4s));
  call_.set->SetAutoUpgrade(true);
  B().set->SetAutoUpgrade(true);
  Result to_relay;
  LivePathSpec relayed;
  relayed.reach.exclude_direct = true;
  B().set->MigrateTo(relayed, 2s, to_relay.Fn());
  ASSERT_TRUE(SendUntil([&] { return to_relay.done.load() && AKind() == mesh::PeerLinkKind::Relayed; }));
  ASSERT_TRUE(to_relay.ok()) << to_relay.Message();
  EXPECT_EQ(AKind(), mesh::PeerLinkKind::Relayed);
  EXPECT_EQ(BKind(), mesh::PeerLinkKind::Relayed);
  EXPECT_FALSE(PumpVirtualUntil(
      [&] {
        SendNext();
        return AKind() == mesh::PeerLinkKind::Direct || BKind() == mesh::PeerLinkKind::Direct;
      },
      1500ms));
}

// A session survives its relay's silence with a direct path: a relayed set whose peer becomes reachable over a
// direct link moves there by itself (auto-upgrade, told by the link event first); the relay then goes silent unnoticed.
TEST_F(LivePathMigrationTest, AutoUpgradeMovesARelayedSetOntoADirectLinkAndTheRelayMayGoSilent) {
  LiveRelayedCallWithDirectLink(/*with_direct=*/false);
  call_.set->SetAutoUpgrade(true);
  B().set->SetAutoUpgrade(true);
  ConnectDirectLink();
  harness_->PumpUntil([&] { return call_.log->direct_available.load() > 0; }, 200);
  EXPECT_GT(call_.log->direct_available.load(), 0) << "the link event was told";
  ASSERT_TRUE(
      SendUntil([&] { return AKind() == mesh::PeerLinkKind::Direct && BKind() == mesh::PeerLinkKind::Direct; }));
  harness_->io_r->SetDropRate(1.0);
  for (int i = 0; i < 40; ++i) {
    harness_->clock->Advance(250);
    SendNext();
    harness_->PumpAll();
  }
  EXPECT_EQ(AState().phase, LivePathSetState::Phase::Ready);
  EXPECT_EQ(BState().phase, LivePathSetState::Phase::Ready);
  ExpectMediaFlows("frames keep flowing on the direct path");
}

// ---- relay-only holds everywhere -------------------------------------------------------------------------------------

using LivePathRelayOnlyTest = LivePathCircuitTest;

// A quiet rebind once could land a relay-only call on a direct link. A relay-only set whose relay dies with a
// direct link to the peer up does not take it: the loss is reported and the set waits for a relayed path.
TEST_F(LivePathRelayOnlyTest, AQuietRebindNeverTakesADirectLink) {
  b_options_ = {};
  MakeEnds();
  b_->answer_relay_only = true;
  LivePathSpec spec;
  spec.relay_only = true;
  LiveRelayedCallWithDirectLink(/*with_direct=*/true, spec);
  ASSERT_TRUE(AState().relay_only);
  ASSERT_TRUE(BState().relay_only);
  HearEachOther();
  harness_->io_r->SetDropRate(1.0);
  for (int i = 0; i < 60 && !(AState().reconnecting && BState().reconnecting); ++i) {
    harness_->clock->Advance(250);
    SendNext();
    harness_->PumpAll();
  }
  ASSERT_TRUE(AState().reconnecting);
  ASSERT_TRUE(BState().reconnecting);
  // No relayed link to rebind onto (the direct one is no target): the loss is told at once, not after a rebind's grace.
  EXPECT_TRUE(PumpVirtualUntil([&] { return call_.log->lost.load() > 0 && B().log->lost.load() > 0; },
                               std::chrono::milliseconds(kLivePathQuietRebindGraceMs / 4)));
  (void)PumpVirtualUntil(
      [&] {
        SendNext();
        return false;
      },
      std::chrono::milliseconds(kLivePathQuietRebindGraceMs + 500));
  EXPECT_NE(AKind(), mesh::PeerLinkKind::Direct);
  EXPECT_NE(BKind(), mesh::PeerLinkKind::Direct);
  EXPECT_EQ(call_.log->lost.load(), 1);
  EXPECT_EQ(B().log->lost.load(), 1);
  EXPECT_EQ(call_.log->path_changes.load(), 0) << "never moved onto the direct link";
}

// A relay-only set never upgrades: auto-upgrade on, a direct link up — it stays relayed, is not told of the direct
// link, and refuses an explicit move there.
TEST_F(LivePathRelayOnlyTest, AutoUpgradeAndMovesNeverTakeADirectLink) {
  LivePathSpec spec;
  spec.relay_only = true;
  LiveRelayedCallWithDirectLink(/*with_direct=*/false, spec);
  call_.set->SetAutoUpgrade(true, 100ms);
  ConnectDirectLink();
  EXPECT_FALSE(PumpVirtualUntil(
      [&] {
        SendNext();
        return AKind() != mesh::PeerLinkKind::Relayed;
      },
      2s));
  EXPECT_EQ(call_.log->direct_available.load(), 0);
  Result by_link;
  call_.set->MigrateTo(direct_link_, by_link.Fn());
  Result by_spec;
  call_.set->AddStandby(LivePathSpec{}, 2s, by_spec.Fn());
  harness_->PumpUntil([&] { return by_link.done.load() && by_spec.done.load(); }, 500);
  EXPECT_EQ(by_link.err.load(), LivePathErr::RelayOnly);
  EXPECT_FALSE(by_spec.ok()) << "the reach was asked with exclude_direct: only the relayed link, the active one";
  EXPECT_EQ(by_spec.err.load(), LivePathErr::AlreadyOnLink);
  EXPECT_EQ(AKind(), mesh::PeerLinkKind::Relayed);
}

// The peer (not relay-only, or an older build) asks a relay-only set onto a direct link: refused, it stays relayed.
TEST_F(LivePathRelayOnlyTest, APeersMoveOntoADirectLinkIsRefused) {
  MakeEnds();
  b_->answer_relay_only = true;
  LiveRelayedCallWithDirectLink();
  ASSERT_TRUE(BState().relay_only);
  Result moved;
  call_.set->MigrateTo(direct_link_, moved.Fn());
  ASSERT_TRUE(SendUntil([&] { return moved.done.load(); }));
  EXPECT_EQ(moved.err.load(), LivePathErr::PeerRefused);
  EXPECT_NE(moved.Message().find("relay only"), std::string::npos) << moved.Message();
  EXPECT_EQ(AKind(), mesh::PeerLinkKind::Relayed);
  EXPECT_EQ(BKind(), mesh::PeerLinkKind::Relayed);
  ExpectMediaFlows("the call is unharmed");
}

// ---- a relayed session under disturbance
// -----------------------------------------------------------------------------

class RelayedSessionDisturbanceTest : public LivePathCircuitTest {
protected:
  bool SessionLive() {
    LiveRelayedCallWithDirectLink(/*with_direct=*/false);
    return !HasFatalFailure() && FrameReaches({0x01}, 1);
  }

  /** A frame A → B with `payload` arrives. */
  bool FrameReaches(const std::vector<uint8_t>& payload, const uint32_t seq) {
    {
      std::lock_guard lock(B().log->mu);
      B().log->last_payload.clear();
    }
    if (!call_.set->Send(LiveTestFrame(0, seq, payload))) {
      return false;
    }
    const auto arrived = [&] {
      std::lock_guard lock(B().log->mu);
      return B().log->last_payload == payload;
    };
    harness_->PumpUntil(arrived, 1500);
    return arrived();
  }

  void Reserve(mesh::CircuitClientCoordinator& circuit, const std::string& relay_key, const int lease_ms = 15000) {
    std::atomic<bool> done{false};
    (void)circuit.StartReserve(relay_key, [&](mesh::CircuitClientCoordinator::BridgeRoe) { done = true; }, lease_ms);
    harness_->PumpUntil([&] { return done.load(); }, 1500);
  }
};

TEST_F(RelayedSessionDisturbanceTest, OffererReserveOnCarryingRelayKeepsAudio) {
  ASSERT_TRUE(SessionLive());
  Reserve(*circuit_a_, "relay");
  EXPECT_TRUE(FrameReaches({0x02, 0x02}, 2)) << "caller→callee frames lost after reserve on the carrying relay";
}

// Both ends parked on R before the call; A renews on R and on B every 10 s while earlier leases expire.
TEST_F(RelayedSessionDisturbanceTest, RenewalsOverTimeKeepAudioBothWays) {
  mesh::CircuitClientCoordinator circuit_b(*harness_->runtime_b);
  circuit_b.Start();
  Reserve(circuit_b, "relay");
  Reserve(*circuit_a_, "relay");
  ASSERT_TRUE(SessionLive());
  for (int round = 0; round < 4; ++round) {
    for (int i = 0; i < 40; ++i) { // 10 s of Amp time
      harness_->clock->Advance(250);
      harness_->PumpAll();
    }
    Reserve(*circuit_a_, "relay");
    Reserve(*circuit_a_, harness_->peer_id_b);
    Reserve(circuit_b, "relay");
    const auto tag = static_cast<uint8_t>(0x10 + round);
    EXPECT_TRUE(FrameReaches({tag, tag}, 10u + static_cast<uint32_t>(round))) << "lost after renewal round " << round;
    EXPECT_EQ(AState().phase, LivePathSetState::Phase::Ready) << round;
    EXPECT_EQ(BState().phase, LivePathSetState::Phase::Ready) << round;
  }
  circuit_b.Stop();
}

// Real-time lease expiry (the circuit coordinator's leases use steady_clock): 300 ms leases renewed every 200 ms.
TEST_F(RelayedSessionDisturbanceTest, LeaseExpiryDuringSessionKeepsAudio) {
  mesh::CircuitClientCoordinator circuit_b(*harness_->runtime_b);
  circuit_b.Start();
  Reserve(circuit_b, "relay", 300);
  Reserve(*circuit_a_, "relay", 300);
  ASSERT_TRUE(SessionLive());
  for (int round = 0; round < 12; ++round) {
    const auto until = std::chrono::steady_clock::now() + 200ms;
    while (std::chrono::steady_clock::now() < until) {
      harness_->PumpAll();
      std::this_thread::sleep_for(2ms);
    }
    Reserve(*circuit_a_, "relay", 300);
    Reserve(*circuit_a_, harness_->peer_id_b, 300);
    Reserve(circuit_b, "relay", 300);
    const auto tag = static_cast<uint8_t>(0x20 + round);
    ASSERT_TRUE(FrameReaches({tag, tag}, 20u + static_cast<uint32_t>(round))) << "lost after lease round " << round;
  }
  circuit_b.Stop();
}

// ~2 s blackout on the relay hop (longer than reliable retransmits) must not wedge one direction.
TEST_F(RelayedSessionDisturbanceTest, BurstLossOnRelayRecovers) {
  ASSERT_TRUE(SessionLive());
  harness_->io_r->SetDropRate(1.0);
  for (int i = 0; i < 40; ++i) {
    (void)call_.set->Send(LiveTestFrame(0, 100u + static_cast<uint32_t>(i), {0x55}));
    harness_->clock->Advance(50);
    harness_->PumpAll();
  }
  harness_->io_r->SetDropRate(0.0);
  for (int i = 0; i < 40; ++i) {
    harness_->clock->Advance(50);
    harness_->PumpAll();
  }
  EXPECT_TRUE(FrameReaches({0x66, 0x66}, 200)) << "caller→callee did not recover after burst loss";
  EXPECT_EQ(BState().phase, LivePathSetState::Phase::Ready);
}

// The hop bound the dialer's carrier as reliable while the dialer sends it best effort: one lost caller frame wedged
// caller→callee (dogfooding). 20 % uplink loss must not.
TEST_F(RelayedSessionDisturbanceTest, OffererUplinkLossDoesNotWedgeOffererToAnswerer) {
  ASSERT_TRUE(SessionLive());
  harness_->io_a->SetRngSeed(7);
  harness_->io_a->SetDropRate(0.2);
  for (int i = 0; i < 60; ++i) {
    (void)call_.set->Send(LiveTestFrame(0, 300u + static_cast<uint32_t>(i), {0x77}));
    harness_->clock->Advance(20);
    harness_->PumpAll();
  }
  harness_->io_a->SetDropRate(0.0);
  EXPECT_TRUE(FrameReaches({0x78, 0x78}, 400)) << "caller→callee wedged after caller uplink loss";
  EXPECT_EQ(BState().phase, LivePathSetState::Phase::Ready);
}

TEST_F(RelayedSessionDisturbanceTest, OffererReserveOnAnswererViaCarrierKeepsAudio) {
  ASSERT_TRUE(SessionLive());
  Reserve(*circuit_a_, harness_->peer_id_b);
  EXPECT_TRUE(FrameReaches({0x03, 0x03}, 3)) << "caller→callee lost after reserve on the callee via nested carrier";
}

} // namespace
} // namespace pp::live
