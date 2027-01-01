// calls-through-live C2: a session's hop pick (LiveHopPick) — the device's relays (live's ranking) ordered for a
// product's ask, then walked in order: a hop not dialable skipped, one reached by circuit first, the product's attach asked of each until one holds,
// and a walk the relay path left behind stopped without a verdict. Passive: what it gives back comes as its events
// through the outbox a test plays here.
#include "live/hub/LiveHopPick.h"
#include "live/testing/LiveManualClock.h"
#include "live/hub/LiveHopPlan.h"
#include "live/hub/LiveHopPlanning.h"
#include "live/hub/LiveHopRanking.h"
#include "live/hub/LiveHopRelayDeps.h"
#include "live/hub/LiveRelayPath.h"
#include "live/testing/FakeLivePolicy.h"
#include "live/testing/FakeLiveSignals.h"
#include "live/testing/FakeParticipantsOwner.h"
#include "live/testing/FakeRelayClient.h"
#include "live/testing/FakeSessionEngine.h"
#include "live/testing/LiveTestMesh.h"

#include "core/people/IContactBook.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "live/types/Names.h"

namespace pp::live {
namespace {

using live_testing::FakeLivePolicy;
using live_testing::FakeLiveSignals;

class NoContacts final : public IContactBook {
public:
  Roe<std::vector<Contact>> List() const override { return std::vector<Contact>{}; }
  Roe<std::optional<Contact>> FindByIdentity(const std::string& /*identity*/,
                                             std::optional<core::ContactIdKind> /*kind*/) const override {
    return std::optional<Contact>{};
  }
  Roe<Contact> Upsert(const Contact& /*contact*/) override { return Error("read only"); }
};

/** A dial registry whose dialable peers the test says; a registered address makes nothing dialable. */
class Dial final : public mesh::IDialRegistry {
public:
  Roe<void> RegisterEndpoint(const std::string& peer, const std::string& ma) override {
    registered.push_back(peer + " " + ma);
    return {};
  }
  Roe<mesh::DialBooking> BookBehind(const std::string& peer, const std::string& ma,
                                    std::chrono::milliseconds /*most*/) override {
    booked.push_back(peer + " " + ma);
    return mesh::DialBooking();
  }
  bool IsDialable(const std::string& peer) const override {
    return dialable.count(peer) > 0 || on_anothers_word.count(peer) > 0;
  }
  bool IsDialableByOwnAddress(const std::string& peer) const override { return dialable.count(peer) > 0; }
  std::optional<std::string> HeldMultiaddr(const std::string& peer) const override {
    return on_anothers_word.count(peer) > 0 ? std::nullopt : PreferredMultiaddr(peer);
  }
  std::optional<std::string> PreferredMultiaddr(const std::string& peer) const override {
    if (no_address.count(peer) > 0) {
      return std::nullopt;
    }
    if (const auto it = address.find(peer); it != address.end()) {
      return it->second;
    }
    return "/ip4/198.51.100.7/udp/4001/adp/2/p2p/" + peer;
  }
  void ClearDialBackoff(const std::string& /*peer*/) override {}
  void AbortInflightDial(const std::string& /*peer*/) override {}
  void ClearPeerCircuitHop(const std::string& /*peer*/) override {}

  std::set<std::string> dialable;
  std::set<std::string> on_anothers_word; // an address booked behind alone: dialled, and not this device's own
  std::set<std::string> no_address;
  std::map<std::string, std::string> address; // by peer; another one's is made up
  std::vector<std::string> registered;
  std::vector<std::string> booked; // behind, on another participant's word
};

/** A circuit reach that answers when the test says (as from another thread): the hop is dialable after it. */
class Reach final : public mesh::ICircuitHopReach {
public:
  explicit Reach(Dial& dial) : dial_(dial) {}
  mesh::CircuitReachRoe TryEnsureHopReachable(const std::string& /*hop*/) override { return {}; }
  mesh::CircuitReachRoe TryEnsurePeerReachable(const std::string& /*peer*/) override { return {}; }
  void TryEnsureHopReachableAsync(const std::string& hop, mesh::CircuitReachDone on_done) override {
    asked.push_back(hop);
    answer = [this, hop, on_done = std::move(on_done)]() {
      dial_.dialable.insert(hop);
      on_done({});
    };
  }

  std::vector<std::string> asked;
  std::function<void()> answer;

private:
  Dial& dial_;
};

const std::vector<std::string> kPeers = {"12D3KooWCmqCKgBL47m25WzUgiAPayf3GqKiRosmPvAqp2MQUFYR",
                                         "12D3KooW9xCm2jWjNVrwh51SWCQBMYdMyeU3NpT85QhLVkF6PcNM",
                                         "12D3KooWDpJ7As7BWAwRMfu1VU2WCqNjvq387JEYKDBj4kx6nXTN"};

std::string SeedAddr(const std::string& peer) {
  return "/ip4/203.0.113." + std::to_string(1 + (peer.back() % 50)) + "/udp/4001/adp/2/p2p/" + peer;
}

/** A relay path with its lent parts and a pick on it; the pick's events are kept for the test to hand back. */
struct Rig {
  explicit Rig(std::vector<std::string> seeds = kPeers)
      : channel("session:1", "frames|session:1", handle, nullptr, clock) {
    deps.dial = &dial;
    deps.circuit_reach = &reach;
    deps.prefer_contacts = false;
    deps.effective_seeds = [seeds]() {
      std::vector<mesh::MeshSeed> out;
      for (const std::string& peer : seeds) {
        out.push_back({peer, SeedAddr(peer), mesh::MeshSeedOrigin::Configured, true});
      }
      return out;
    };
    ranking.SetMediaRelayDeps(&deps);
    OwnerOutbox<LiveHopPickEvent>::Sink sink;
    sink.emit = [this](LiveHopPickEvent event) { events.push_back(std::move(event)); };
    pick.SetOutbox(OwnerOutbox<LiveHopPickEvent>(std::move(sink)));
  }

  /** The device's relays as a wide-scope pick orders them, with nothing named or planned. */
  std::vector<std::string> Base() const {
    std::vector<std::string> out;
    for (const mesh::MeshHopCandidate& hop : ranking.RankedFor(LiveHopScope::Wide, false, "", false)) {
      out.push_back(hop.peer_id);
    }
    return out;
  }

  /** Hand the pick its events, as its owner does, until none is left. */
  void Drain() {
    while (!events.empty()) {
      LiveHopPickEvent event = std::move(events.front());
      events.erase(events.begin());
      pick.Handle(event);
    }
  }

  LiveHopPick::Hooks Hooks() {
    LiveHopPick::Hooks hooks;
    hooks.walking = [this]() { ++walking; };
    hooks.trying = [this](const LiveHopTry& hop) { tried.push_back(hop.peer_id); };
    hooks.attach = [this](const LiveHopTry& hop, std::function<void(Roe<void>)> done) {
      attached.push_back(hop);
      done(failing.count(hop.peer_id) > 0 ? Roe<void>(Error("attach refused")) : Roe<void>());
    };
    return hooks;
  }

  /** Walk `ask` with every hop dialable and every attach refused: the order the pick tries them in. */
  std::vector<std::string> Order(const LiveHopAsk& ask) {
    deps.circuit_reach = nullptr;
    attached.clear();
    for (const std::string& peer : kPeers) {
      dial.dialable.insert(peer);
      failing.insert(peer);
    }
    dial.dialable.insert("peerP");
    failing.insert("peerP");
    pick.Walk(ask, Hooks(), [](LiveHopPick::Result) {});
    Drain();
    std::vector<std::string> out;
    for (const LiveHopTry& hop : attached) {
      out.push_back(hop.peer_id);
    }
    return out;
  }

  FakeLivePolicy policy;
  live_testing::LiveManualClock clock{1'000};
  FakeLiveSignals signals;
  live_testing::FakeSessionEngine engine;
  std::shared_ptr<LiveEngineHandle> handle = std::make_shared<LiveEngineHandle>("session:1", engine);
  LiveFrameChannel channel;
  LiveRelaySeat seat{[]() { return mesh::MediaRelayReachPorts{}; }};
  live_testing::FakeParticipantsOwner participants;
  ParticipantLivenessWatch liveness{LiveLivenessWindows{}};
  std::shared_ptr<LiveKeyRing> keys = std::make_shared<LiveKeyRing>();
  LiveRelayPath path{"session:1", channel, seat, *handle, keys, participants, liveness, signals, policy, clock};
  NoContacts contacts;
  LiveHopRanking ranking{contacts};
  Dial dial;
  Reach reach{dial};
  LiveHopRelayDeps deps;
  LiveHopQuestions questions;
  LiveHopPick pick{deps, ranking, questions, path};

  std::vector<LiveHopPickEvent> events;
  std::set<std::string> failing;
  int walking = 0;
  std::vector<std::string> tried;
  std::vector<LiveHopTry> attached;
};

TEST(LiveHopPickTest, TheRankingsOrderThenTheNamedOrPlannedHopFirst) {
  Rig rig;
  const std::vector<std::string> base = rig.Base();
  ASSERT_EQ(base.size(), 3U) << "the device's three seeds are its relays";
  LiveHopAsk ask;
  ask.session_id = "session:1";
  EXPECT_EQ(rig.Order(ask), base);

  ask.planned_hop = LivePlannedHop{base[2], ""};
  EXPECT_EQ(rig.Order(ask), (std::vector<std::string>{base[2], base[0], base[1]})) << "the invite's plan first";

  ask.prefer_hop = base[1];
  EXPECT_EQ(rig.Order(ask), (std::vector<std::string>{base[1], base[0], base[2]}))
      << "a re-pick's named hop beats the invite's plan";

  ask.prefer_hop.clear();
  ask.planned_hop = LivePlannedHop{"peerP", "/ip4/203.0.113.9/udp/4001/adp/2/p2p/peerP"};
  EXPECT_EQ(rig.Order(ask), (std::vector<std::string>{"peerP", base[0], base[1], base[2]}))
      << "a planned hop not among the relays joins them first, by its address";

  ask.planned_hop.reset();
  ask.avoid_hop = base[0];
  EXPECT_EQ(rig.Order(ask), (std::vector<std::string>{base[1], base[2]})) << "a relay just lost is not tried";
}

TEST(LiveHopPickTest, AHopNotDialableIsSkippedAndAFailedAttachTriesTheNext) {
  Rig rig;
  const std::vector<std::string> base = rig.Base();
  ASSERT_EQ(base.size(), 3U);
  rig.deps.circuit_reach = nullptr; // no reach: a hop not dialable is skipped at once
  rig.dial.dialable = {base[1], base[2]};
  rig.failing = {base[1]};
  std::optional<LiveHopPick::Result> result;
  LiveHopAsk ask;
  ask.session_id = "session:1";
  rig.pick.Walk(ask, rig.Hooks(), [&](LiveHopPick::Result r) { result = std::move(r); });
  EXPECT_FALSE(result) << "a failed attach goes on as the pick's next event, not inside the attach's answer";
  rig.Drain();

  ASSERT_TRUE(result);
  ASSERT_TRUE(result->picked);
  EXPECT_EQ(result->picked->peer_id, base[2]);
  EXPECT_EQ(result->picked->multiaddr, SeedAddr(base[2]));
  EXPECT_FALSE(result->stale);
  ASSERT_EQ(result->failures.size(), 2U);
  EXPECT_EQ(result->failures[0], "hop not dialable (hop=" + base[0] + ")");
  EXPECT_EQ(result->failures[1], "attach refused (hop=" + base[1] + ")");
  EXPECT_EQ(rig.walking, 1);
  EXPECT_EQ(rig.tried, (std::vector<std::string>{base[1], base[2]})) << "the product hears each hop it attaches to";
  EXPECT_EQ(rig.path.AttachingRelay(), base[2]);
  EXPECT_EQ(rig.dial.registered, (std::vector<std::string>{base[0] + " " + SeedAddr(base[0])}))
      << "only a hop not dialable has its published address registered";
}

// An address booked behind on another's word is not this device's own for the relay: the pick registers its own, asks
// the circuit reach, and with neither goes on.
TEST(LiveHopPickTest, AnAddressOnAnothersWordIsNoWayOfItsOwn) {
  LiveHopAsk ask;
  ask.session_id = "session:1";
  {
    Rig rig({kPeers[0]});
    rig.dial.on_anothers_word = {kPeers[0]};
    rig.pick.Walk(ask, rig.Hooks(), [](LiveHopPick::Result) {});
    EXPECT_EQ(rig.dial.registered, (std::vector<std::string>{kPeers[0] + " " + SeedAddr(kPeers[0])}));
    EXPECT_EQ(rig.reach.asked, (std::vector<std::string>{kPeers[0]}));
    EXPECT_TRUE(rig.attached.empty());
  }
  Rig rig({kPeers[0]});
  rig.dial.on_anothers_word = {kPeers[0]};
  rig.deps.circuit_reach = nullptr;
  std::optional<LiveHopPick::Result> result;
  rig.pick.Walk(ask, rig.Hooks(), [&](LiveHopPick::Result r) { result = std::move(r); });
  rig.Drain();
  ASSERT_TRUE(result);
  EXPECT_FALSE(result->picked);
  EXPECT_TRUE(rig.attached.empty());
}

// Nor does it make a relay one that this device can reach.
TEST(LiveHopRankingTest, AnAddressOnAnothersWordMakesNoRelayReachable) {
  Rig rig({});
  rig.deps.peer_has_media_relay = [](const std::string&) { return true; };
  rig.deps.list_directory_nodes = [] { // listed without an address
    mesh::MeshDirectoryNode node;
    node.peer_id = kPeers[0];
    node.media_relay = true;
    return std::vector<mesh::MeshDirectoryNode>{node};
  };
  mesh::MeshHopCandidate hop;
  hop.peer_id = kPeers[0];
  hop.dialable = false; // as the ranking left it
  const auto reachable = [&] {
    return std::array{rig.ranking.CanReach(kPeers[0]), rig.ranking.IsDialable(hop),
                      !rig.ranking.DialableHopIds().empty(), !rig.ranking.HopMultiaddr(kPeers[0]).empty()};
  };
  rig.dial.on_anothers_word = {kPeers[0]};
  EXPECT_EQ(reachable(), (std::array{false, false, false, false}));
  rig.dial.on_anothers_word.clear();
  rig.dial.dialable = {kPeers[0]};
  EXPECT_EQ(reachable(), (std::array{true, true, true, true}));
}

// A listing whose address does not say where the relay is (another peer's, two peers', nobody's): nothing is registered
// for the relay, which the circuit reach is asked for.
TEST(LiveHopPickTest, OnlyAnAddressOfTheRelayIsRegistered) {
  const std::string host = "/ip4/203.0.113.9/udp/4001/adp/2";
  const std::string its = "/p2p/" + std::string(kPeers[0]);
  const std::string others = "/p2p/" + std::string(kPeers[1]);
  for (const std::string& address :
       {host + others, host + others + its, host + its + others, host + "/p2p/", host + "/p2p/not a peer id", host}) {
    SCOPED_TRACE(address);
    Rig rig({});
    rig.deps.peer_has_media_relay = [](const std::string&) { return true; };
    rig.deps.list_directory_nodes = [&address] {
      mesh::MeshDirectoryNode node;
      node.peer_id = kPeers[0];
      node.multiaddrs = {address};
      node.media_relay = true;
      return std::vector<mesh::MeshDirectoryNode>{node};
    };
    LiveHopAsk ask;
    ask.session_id = "session:1";
    rig.pick.Walk(ask, rig.Hooks(), [](LiveHopPick::Result) {});
    EXPECT_TRUE(rig.dial.registered.empty());
    EXPECT_EQ(rig.reach.asked, (std::vector<std::string>{kPeers[0]}));
  }
}

TEST(LiveHopPickTest, AHopNotDialableIsReachedByCircuitFirst) {
  Rig rig({kPeers[0]});
  std::optional<LiveHopPick::Result> result;
  LiveHopAsk ask;
  ask.session_id = "session:1";
  rig.pick.Walk(ask, rig.Hooks(), [&](LiveHopPick::Result r) { result = std::move(r); });
  EXPECT_EQ(rig.dial.registered, (std::vector<std::string>{kPeers[0] + " " + SeedAddr(kPeers[0])}))
      << "a seed's published address is registered before the dial";
  EXPECT_EQ(rig.reach.asked, (std::vector<std::string>{kPeers[0]}));
  EXPECT_TRUE(rig.attached.empty()) << "no attach before the reach answers";

  ASSERT_TRUE(rig.reach.answer);
  rig.reach.answer();
  EXPECT_TRUE(rig.attached.empty()) << "the reach only reports: the pick goes on as its next event";
  rig.Drain();
  ASSERT_TRUE(result);
  ASSERT_TRUE(result->picked);
  EXPECT_EQ(result->picked->peer_id, kPeers[0]);
  EXPECT_TRUE(result->failures.empty());
}

TEST(LiveHopPickTest, AWalkThePathLeftBehindStopsWithoutAVerdict) {
  Rig rig;
  const std::vector<std::string> base = rig.Base();
  ASSERT_EQ(base.size(), 3U);
  rig.deps.circuit_reach = nullptr;
  rig.dial.dialable = {base[0], base[1], base[2]};
  rig.failing = {base[0]};
  std::optional<LiveHopPick::Result> result;
  LiveHopAsk ask;
  ask.session_id = "session:1";
  ask.expected_gen = rig.path.ClaimFlight();
  rig.pick.Walk(ask, rig.Hooks(), [&](LiveHopPick::Result r) { result = std::move(r); });
  (void)rig.path.ClaimFlight(); // a newer flight: the walk's generation is gone
  rig.Drain();

  ASSERT_TRUE(result);
  EXPECT_TRUE(result->stale);
  EXPECT_FALSE(result->picked);
  ASSERT_EQ(rig.attached.size(), 1U) << "the next hop is not tried for a path that moved on";
  EXPECT_EQ(rig.attached[0].peer_id, base[0]);
}

TEST(LiveHopPickTest, NoRelayEndsAtOnceWithNoFailures) {
  Rig rig({});
  std::optional<LiveHopPick::Result> result;
  rig.pick.Walk(LiveHopAsk{}, rig.Hooks(), [&](LiveHopPick::Result r) { result = std::move(r); });
  ASSERT_TRUE(result);
  EXPECT_FALSE(result->picked);
  EXPECT_FALSE(result->stale);
  EXPECT_TRUE(result->failures.empty());
  EXPECT_EQ(rig.walking, 0) << "the product's words for a walk are not said when there is none";
}

// What a product asks of the hops besides a pick, in peer ids (calls-through-live CT002).
TEST(LiveHopRankingTest, SaysWhichHopsCanBeReachedByPeerId) {
  Rig rig;
  const std::vector<std::string> base = rig.Base();
  ASSERT_EQ(base.size(), 3U);
  rig.dial.dialable = {base[0]};
  const std::vector<std::string> dialable = rig.ranking.DialableHopIds();
  EXPECT_NE(std::find(dialable.begin(), dialable.end(), base[0]), dialable.end());
  EXPECT_TRUE(rig.ranking.CanReach(base[1])) << "not dialled yet, but it has an address";
  EXPECT_FALSE(rig.ranking.CanReach(""));
  EXPECT_FALSE(rig.ranking.OnOurLan(base[0])) << "nobody said so";
  rig.deps.peer_lan_confirmed = [&](const std::string& peer) { return peer == base[0]; };
  EXPECT_TRUE(rig.ranking.OnOurLan(base[0]));
  EXPECT_FALSE(rig.ranking.OnOurLan(base[1]));

  LiveHopRanking unbound(rig.contacts); // before the mesh is up
  EXPECT_TRUE(unbound.DialableHopIds().empty());
  EXPECT_FALSE(unbound.CanReach(base[0]));
  EXPECT_FALSE(unbound.OnOurLan(base[0]));

  EXPECT_TRUE(IsPrivateHopMa("/ip4/192.168.1.4/udp/1/adp/2"));
  EXPECT_FALSE(IsPrivateHopMa("/ip4/203.0.113.4/udp/1/adp/2"));
  EXPECT_FALSE(IsPrivateHopMa(""));
}

// A relay that advertises itself and is held down by the mesh's reach record is tried after every other, a contact's
// device too: it costs a walk its whole quote timeout. It is still tried when there is no other.
TEST(LiveHopRankingTest, AHeldDownRelayThatAdvertisesItselfIsTheLastToTry) {
  const std::string seed = kPeers[0];
  const std::string down = kPeers[1];
  const std::string up = kPeers[2];
  Rig rig({seed});
  rig.deps.list_media_relay_peers = [down, up]() { return std::vector<std::string>{down, up}; };
  const auto ids = [&rig] {
    std::vector<std::string> out;
    for (const mesh::MeshHopCandidate& hop : rig.ranking.Ranked()) {
      out.push_back(hop.peer_id);
    }
    return out;
  };
  const std::vector<std::string> before = ids();
  ASSERT_EQ(before.size(), 3U);
  EXPECT_EQ(before[1], down) << "the order without a mark";
  rig.deps.reach_held_down = [down](const std::string& peer) { return peer == down; };
  EXPECT_EQ(ids(), (std::vector<std::string>{seed, up, down}));

  rig.deps.list_media_relay_peers = [down]() { return std::vector<std::string>{down}; };
  rig.deps.reach_held_down = [](const std::string&) { return true; };
  EXPECT_EQ(ids(), std::vector<std::string>{down}) << "a configured seed that is held down is no hop, as before";
}

// The same for listed relays, which go before a contact's device while they are up, by both rules at the end of the
// ranking: durable relays go first, and a device that states no node version counts as older than preferred.
TEST(LiveHopRankingTest, ListedRelaysHeldDownGoAfterAContactsDevice) {
  const std::string device = "12D3KooWContactsDevice";
  Rig rig(std::vector<std::string>{});
  rig.deps.list_directory_nodes = [] {
    std::vector<mesh::MeshDirectoryNode> out;
    for (const std::string& peer : kPeers) {
      mesh::MeshDirectoryNode node;
      node.peer_id = peer;
      node.multiaddrs = {SeedAddr(peer)};
      node.media_relay = true;
      node.node_version = "3.0.0";
      out.push_back(std::move(node));
    }
    return out;
  };
  rig.deps.preferred_min_node_version = "2.0.0";
  rig.deps.list_media_relay_peers = [device] {
    return std::vector<std::string>{device, kPeers[0], kPeers[1], kPeers[2]};
  };
  const auto ids = [&rig] {
    std::vector<std::string> out;
    for (const mesh::MeshHopCandidate& hop : rig.ranking.Ranked()) {
      out.push_back(hop.peer_id);
    }
    return out;
  };
  EXPECT_EQ(ids(), (std::vector<std::string>{kPeers[0], kPeers[1], kPeers[2], device})) << "all up";
  rig.deps.reach_held_down = [](const std::string& peer) {
    return std::find(kPeers.begin(), kPeers.end(), peer) != kPeers.end();
  };
  EXPECT_EQ(ids(), (std::vector<std::string>{device, kPeers[0], kPeers[1], kPeers[2]}));
}

// A relay that did not answer lately, while the mesh heard nobody outside, goes after those without that mark and before
// those held down. Each group keeps the ranking's order, and none is left out.
TEST(LiveHopRankingTest, ARelayThatDidNotAnswerGoesBetweenTheRestAndThoseHeldDown) {
  const std::string device = "12D3KooWContactsDevice";
  const std::string other = "12D3KooWAnotherDevice";
  Rig rig(std::vector<std::string>{kPeers[0]});
  rig.deps.list_media_relay_peers = [&] { return std::vector<std::string>{kPeers[1], kPeers[2], device, other}; };
  const auto ids = [&rig] {
    std::vector<std::string> out;
    for (const mesh::MeshHopCandidate& hop : rig.ranking.Ranked()) {
      out.push_back(hop.peer_id);
    }
    return out;
  };
  const std::vector<std::string> order = ids();
  ASSERT_EQ(order, (std::vector<std::string>{kPeers[0], kPeers[1], kPeers[2], device, other})) << "no marks";

  std::set<std::string> unanswered;
  std::set<std::string> down;
  rig.deps.reach_unanswered = [&](const std::string& peer) { return unanswered.contains(peer); };
  EXPECT_EQ(ids(), order) << "asked, and nobody has the mark";
  unanswered = {kPeers[0], kPeers[1], kPeers[2]};
  EXPECT_EQ(ids(), (std::vector<std::string>{device, other, kPeers[0], kPeers[1], kPeers[2]}))
      << "a configured seed too: it is moved, not dropped";
  EXPECT_EQ(rig.ranking.DialableHopIds().size(), order.size()) << "all of them are still tried";

  rig.deps.reach_held_down = [&](const std::string& peer) { return down.contains(peer); };
  EXPECT_EQ(ids(), (std::vector<std::string>{device, other, kPeers[0], kPeers[1], kPeers[2]})) << "none held down";
  down = {kPeers[1], device}; // kPeers[1] has both marks: held down says more
  EXPECT_EQ(ids(), (std::vector<std::string>{other, kPeers[0], kPeers[2], kPeers[1], device}));
  unanswered = std::set<std::string>(order.begin(), order.end());
  EXPECT_EQ(ids(), (std::vector<std::string>{kPeers[0], kPeers[2], other, kPeers[1], device}))
      << "every one unanswered: the ranking's order among those not held down";
}

// The scope of a call off one LAN asks public relays first. In a room without internet that must not bring back the ones
// that did not answer: the plan, and the walk without one, start at the room's relay.
TEST(LiveHopRankingTest, TheScopeKeepsARelayThatDidNotAnswerBehindTheRoomsOwn) {
  const std::string gone = kPeers[0];
  const std::string room = kPeers[1];
  Rig rig;
  rig.deps.effective_seeds = [&] {
    return std::vector<mesh::MeshSeed>{
        {room, "/ip4/10.1.0.10/udp/4001/adp/2/p2p/" + room, mesh::MeshSeedOrigin::Configured, true},
        {gone, SeedAddr(gone), mesh::MeshSeedOrigin::Configured, true}};
  };
  EXPECT_EQ(rig.Base(), (std::vector<std::string>{gone, room})) << "public first";
  rig.deps.reach_unanswered = [&](const std::string& peer) { return peer == gone; };
  EXPECT_EQ(rig.Base(), (std::vector<std::string>{room, gone}));

  live_testing::FakeMediaRelayClient relay;
  rig.deps.relay = &relay;
  LiveHopPlanning planning([](const LiveSessionId&) { return std::optional<LivePlannedHop>{}; }, rig.ranking);
  planning.SetMediaRelayDeps(&rig.deps);
  const std::optional<LivePlannedHop> plan = planning.Plan({"account:B", "account:C"}, "account:A");
  ASSERT_TRUE(plan);
  EXPECT_EQ(plan->peer_id, room);

  LiveHopAsk ask;
  ask.session_id = "session:1";
  EXPECT_EQ(rig.Order(ask), (std::vector<std::string>{room, gone}));
}

// V050 at the third join: a relay this device cannot dial is no adjustment, whoever else reached it. The pick would skip
// it and could end on the planned one, which someone in the call refused.
TEST(LiveHopPlanningTest, TheAdjustmentIsARelayThisDeviceCanDial) {
  const std::string planned = kPeers[0];
  const std::string other = kPeers[1];
  Rig rig({planned});
  rig.dial.no_address.insert(other);
  rig.deps.list_media_relay_peers = [other]() { return std::vector<std::string>{other}; };
  const auto ranked = rig.ranking.Ranked();
  ASSERT_TRUE(std::any_of(ranked.begin(), ranked.end(), [&](const auto& hop) { return hop.peer_id == other; }))
      << "ranked, and with no way to dial it";

  LiveHopPlanning planning([planned](const LiveSessionId&) { return LivePlannedHop{planned, SeedAddr(planned)}; },
                           rig.ranking);
  planning.SetMediaRelayDeps(&rig.deps);
  const auto refused = [&](std::vector<std::string> reached) {
    LiveHopReport report;
    report.planned_hop_ok = false;
    report.unreachable_hops = {planned};
    report.reachable_hops = std::move(reached);
    return report;
  };
  using Action = LiveHopPlanning::JoinOutcome::Action;
  planning.NoteAcceptReport("call:1", "b", refused({}));
  LiveHopReport reached;
  reached.planned_hop_ok = true;
  reached.reachable_hops = {planned, other};
  planning.NoteAcceptReport("call:1", "c", reached);
  EXPECT_EQ(planning.ResolveAtJoin("call:1", "c", {"b", "c"}).action, Action::RefuseJoiner) << "c alone reached it";
  planning.NoteAcceptReport("call:1", "b", refused({other}));
  EXPECT_EQ(planning.ResolveAtJoin("call:1", "c", {"b", "c"}).action, Action::RefuseJoiner) << "everyone else did";

  rig.dial.dialable.insert(other);
  const auto outcome = planning.ResolveAtJoin("call:1", "c", {"b", "c"});
  EXPECT_EQ(outcome.action, Action::Proceed);
  ASSERT_TRUE(outcome.adjusted_plan);
  EXPECT_EQ(outcome.adjusted_plan->peer_id, other);
}

// The link that confirms the LAN often comes up after the invite: a relay in the same room is then not known, and the
// group may form on it.
TEST(LiveHopPlanningTest, APrivateHopNotAskedIsUnreachableOnlyIfOffOurLanWhenWeAccept) {
  Rig rig({});
  live_testing::FakeMediaRelayClient relay;
  rig.deps.relay = &relay;
  rig.deps.local_advertise_multiaddrs = {"/ip4/10.1.0.3/tcp/4001/p2p/" + relay.local_peer_id};
  bool on_our_lan = false;
  rig.deps.peer_lan_confirmed = [&](const std::string&) { return on_our_lan; };
  LivePlannedHop planned{kPeers[0], "/ip4/10.1.0.10/tcp/4001/p2p/" + kPeers[0]};
  LiveHopPlanning planning([&](const LiveSessionId&) { return planned; }, rig.ranking);
  planning.SetMediaRelayDeps(&rig.deps);

  planning.ProbeInvite("call:1", "acct:inviter", /*inside_audience=*/true);
  EXPECT_EQ(relay.quote_calls, 0) << "off our LAN as far as we know: not asked";
  LiveHopReport report = planning.ReportForAccept("call:1");
  EXPECT_EQ(report.planned_hop_ok, std::optional<bool>(false)) << "still off it: the group need not come to us";
  EXPECT_EQ(report.unreachable_hops, std::vector<std::string>{planned.peer_id});

  on_our_lan = true;
  report = planning.ReportForAccept("call:1");
  EXPECT_EQ(report.planned_hop_ok, std::nullopt) << "nobody asked it: unknown, which rules nothing out";
  EXPECT_TRUE(report.unreachable_hops.empty());
  EXPECT_TRUE(report.reachable_hops.empty());
  EXPECT_EQ(relay.quote_calls, 0);

  on_our_lan = false; // confirmed only after the accept went out: that one said unreachable
  planning.ProbeInvite("call:3", "acct:inviter", /*inside_audience=*/true);
  report = planning.ReportForAccept("call:3");
  on_our_lan = true;
  EXPECT_EQ(report.planned_hop_ok, std::optional<bool>(false));

  planned.multiaddr = "/ip4/192.168.7.10/tcp/4001/p2p/" + planned.peer_id; // another LAN's address
  planning.ProbeInvite("call:2", "acct:inviter", /*inside_audience=*/true);
  EXPECT_EQ(planning.ReportForAccept("call:2").planned_hop_ok, std::optional<bool>(false));
}

// V035: a relay the person set on this device at a private address is dialed there, and only there, in our own subnet.
TEST(LiveHopRankingTest, AGuestDialsAPrivateRelayWhereItWasSetHereAndNowhereElse) {
  Rig rig({});
  const std::string at = "/udp/4001/adp/2/p2p/" + kPeers[0];
  const std::string set = "/ip4/10.1.0.10" + at;
  const std::string named = "/ip4/10.1.0.77" + at;
  const std::string other_lan = "/ip4/192.168.7.10" + at;
  const std::string open = "/ip4/203.0.113.4" + at;
  rig.deps.local_advertise_multiaddrs = {"/ip4/10.1.0.3/udp/4001/adp/2/p2p/" + kPeers[1]};
  using Ma = std::optional<std::string>;
  EXPECT_EQ(rig.ranking.GuestHopMa(kPeers[0], open), Ma(open));
  EXPECT_EQ(rig.ranking.GuestHopMa(kPeers[0], ""), Ma(rig.ranking.HopMultiaddr(kPeers[0]))) << "the address known here";
  EXPECT_EQ(rig.ranking.GuestHopMa("", ""), Ma("")) << "none known";
  EXPECT_EQ(rig.ranking.GuestHopMa(kPeers[0], named), std::nullopt) << "nobody here set it";

  rig.deps.effective_seeds = [&] {
    return std::vector<mesh::MeshSeed>{{kPeers[0], named, mesh::MeshSeedOrigin::Configured, true}};
  };
  EXPECT_EQ(rig.ranking.GuestHopMa(kPeers[0], named), std::nullopt) << "a seed's address may be a directory's";
  ASSERT_EQ(rig.ranking.HopMultiaddr(kPeers[0]), named);
  EXPECT_EQ(rig.ranking.GuestHopMa(kPeers[0], ""), std::nullopt) << "nor when it is the one known here";

  rig.deps.own_relays = [&] { return std::vector<std::string>{"/ip4/10.1.0.11/udp/4001/adp/2/p2p/" + kPeers[2], set}; };
  EXPECT_EQ(rig.ranking.GuestHopMa(kPeers[0], named), Ma(set)) << "not where the notice says";
  EXPECT_EQ(rig.ranking.GuestHopMa(kPeers[0], other_lan), Ma(set));
  EXPECT_EQ(rig.ranking.GuestHopMa(kPeers[0], open), Ma(open));
  EXPECT_EQ(rig.ranking.GuestHopMa(kPeers[1], named), std::nullopt) << "another relay";
  rig.deps.peer_lan_confirmed = [](const std::string&) { return true; };
  EXPECT_EQ(rig.ranking.GuestHopMa(kPeers[0], named), Ma(named)) << "confirmed on our LAN, as before";
  rig.deps.peer_lan_confirmed = nullptr;

  rig.deps.own_relays = [&] { return std::vector<std::string>{other_lan}; };
  EXPECT_EQ(rig.ranking.GuestHopMa(kPeers[0], named), std::nullopt) << "set, but not in our subnet";
  rig.deps.own_relays = [&] { return std::vector<std::string>{open}; };
  EXPECT_EQ(rig.ranking.GuestHopMa(kPeers[0], named), std::nullopt) << "set at a public address: not what was named";
  rig.deps.own_relays = [&] { return std::vector<std::string>{set}; };
  rig.deps.local_advertise_multiaddrs.push_back("/ip4/203.0.113.9/udp/4001/adp/2/p2p/" + kPeers[1]);
  EXPECT_EQ(rig.ranking.GuestHopMa(kPeers[0], named), std::nullopt) << "a device out on the internet dials no LAN";
}

// A loopback address is the computer's it is dialed on: a call message's, or a directory's, it is dialed only when the
// person set it here.
TEST(LiveHopRankingTest, AGuestDialsNoLoopbackAddressAnotherNames) {
  Rig rig({});
  const std::string at = "/udp/4001/adp/2/p2p/" + kPeers[0];
  const std::string set = "/ip4/10.1.0.10" + at;
  rig.deps.local_advertise_multiaddrs = {"/ip4/10.1.0.3/udp/4001/adp/2/p2p/" + kPeers[1]};
  rig.deps.peer_lan_confirmed = [](const std::string&) { return true; };
  using Ma = std::optional<std::string>;
  for (const std::string host : {"/ip4/127.0.0.1",
                                 "/ip4/127.0.1.1",
                                 "/ip4/0127.0.0.1",
                                 "/ip4/0.0.0.0",
                                 "/ip6/::1",
                                 "/ip6/::",
                                 "/ip6/[::1]",
                                 "/ip6/0:0:0:0:0:0:0:1",
                                 "/ip6/::ffff:127.0.0.1",
                                 "/ip6/::ffff:0.0.0.0",
                                 "/dns4/localhost",
                                 "/dns/LocalHost",
                                 "/dns/a.localhost",
                                 "/dns4/127.0.0.1",
                                 "/dns/127.1",
                                 "/dns4/2130706433",
                                 "/dns4/0x7f.0.0.1",
                                 "/dns6/0177.0.0.1",
                                 "/dns/0",
                                 "/dns4/192.168.1.5",
                                 "/dns4/0xc0a80105",
                                 "/dns/10.1"}) {
    rig.deps.own_relays = nullptr;
    EXPECT_EQ(rig.ranking.GuestHopMa(kPeers[0], host + at), std::nullopt) << host;
    rig.deps.effective_seeds = nullptr;
    rig.deps.list_directory_nodes = [&] {
      mesh::MeshDirectoryNode node;
      node.peer_id = kPeers[0];
      node.multiaddrs = {host + at};
      node.media_relay = true;
      return std::vector<mesh::MeshDirectoryNode>{std::move(node)};
    };
    ASSERT_EQ(rig.ranking.HopMultiaddr(kPeers[0]), host + at);
    EXPECT_EQ(rig.ranking.GuestHopMa(kPeers[0], ""), std::nullopt) << "named without one, a directory has " << host;
    rig.deps.own_relays = [&] { return std::vector<std::string>{set}; };
    EXPECT_EQ(rig.ranking.GuestHopMa(kPeers[0], host + at), Ma(set)) << "where the person set it";
  }
  for (const std::string host :
       {"/ip4/203.0.113.9", "/ip6/2001:db8::1", "/ip6/::ffff:203.0.113.9", "/dns4/relay.example.org",
        "/dns/localhost.example.org", "/dns4/7.example.org", "/dns/relay"}) {
    EXPECT_EQ(rig.ranking.GuestHopMa(kPeers[0], host + at), Ma(host + at)) << "another computer's";
  }
  const std::string here = "/ip4/127.0.0.1" + at;
  rig.deps.own_relays = [&] { return std::vector<std::string>{here}; };
  EXPECT_EQ(rig.ranking.GuestHopMa(kPeers[0], here), Ma(here)) << "set on this very computer";
  EXPECT_EQ(rig.ranking.GuestHopMa(kPeers[1], "/ip4/127.0.0.1/udp/4001/adp/2/p2p/" + kPeers[1]), std::nullopt)
      << "another relay";
}

// A private IPv4 address written as an IPv6 one is taken from nobody, on a LAN confirmed or not.
TEST(LiveHopRankingTest, AGuestDialsNoPrivateAddressWrittenAsIPv6) {
  Rig rig({});
  const std::string at = "/udp/4001/adp/2/p2p/" + kPeers[0];
  const std::string set = "/ip4/10.1.0.10" + at;
  rig.deps.local_advertise_multiaddrs = {"/ip4/10.1.0.3/udp/4001/adp/2/p2p/" + kPeers[1]};
  bool on_lan = false;
  rig.deps.peer_lan_confirmed = [&](const std::string&) { return on_lan; };
  using Ma = std::optional<std::string>;
  for (const std::string host :
       {"/ip6/::ffff:192.168.1.5", "/ip6/::ffff:10.1.0.10", "/ip6/::FFFF:ac10:1", "/ip6/[::ffff:10.1.0.10]"}) {
    for (const bool lan : {false, true}) {
      on_lan = lan;
      rig.deps.own_relays = nullptr;
      EXPECT_EQ(rig.ranking.GuestHopMa(kPeers[0], host + at), std::nullopt) << host << " lan=" << lan;
      rig.deps.own_relays = [&] { return std::vector<std::string>{host + at}; };
      EXPECT_EQ(rig.ranking.GuestHopMa(kPeers[0], host + at), std::nullopt) << "its subnet is not known: " << host;
      rig.deps.own_relays = [&] { return std::vector<std::string>{set}; };
      EXPECT_EQ(rig.ranking.GuestHopMa(kPeers[0], host + at), Ma(set)) << "where the person set it";
    }
  }
}

/** The contacts by account; the rest of the book is empty. */
class Accounts final : public IContactBook {
public:
  Roe<std::vector<Contact>> List() const override { return rows; }
  Roe<std::optional<Contact>> FindByIdentity(const std::string& identity,
                                             std::optional<core::ContactIdKind> /*kind*/) const override {
    const auto it = trust.find(identity);
    if (it == trust.end()) {
      return std::optional<Contact>{};
    }
    Contact contact;
    contact.trust = it->second;
    return std::optional<Contact>{contact};
  }
  Roe<Contact> Upsert(const Contact& /*contact*/) override { return Error("read only"); }

  std::map<std::string, TrustLevel> trust;
  std::vector<Contact> rows;
};

// Of two contacts' relays, the one on this device's subnet goes first, and the subnet is read at each ranking.
TEST(LiveHopRankingTest, TheRelayOnOurSubnetNowGoesFirst) {
  Rig rig({});
  Accounts accounts;
  for (const auto& [peer, host] : {std::pair{kPeers[0], "10.1.0.10"}, std::pair{kPeers[1], "10.2.0.10"}}) {
    Contact contact;
    contact.ids = {core::ContactId{.kind = core::ContactIdKind::PeerId, .value = peer, .primary = true}};
    accounts.rows.push_back(contact);
    rig.dial.address[peer] = "/ip4/" + std::string(host) + "/udp/4001/adp/2/p2p/" + peer;
    rig.dial.dialable.insert(peer);
  }
  LiveHopRanking ranking{accounts};
  std::string listen = "/ip4/10.1.0.3/udp/4001/adp/2/p2p/12D3KooWSelf";
  rig.deps.resolve_local_listen = [&listen] { return listen; };
  rig.deps.peer_has_media_relay = [](const std::string&) { return true; };
  rig.deps.local_listen_multiaddr = "/ip4/10.9.0.3/udp/4001/adp/2/p2p/12D3KooWSelf"; // not read
  ranking.SetMediaRelayDeps(&rig.deps);
  const auto first = [&ranking] {
    const auto ranked = ranking.Ranked();
    return ranked.size() == 2 ? ranked.front().peer_id : "ranked: " + std::to_string(ranked.size());
  };
  EXPECT_EQ(first(), kPeers[0]);
  listen = "/ip4/10.2.0.3/udp/4001/adp/2/p2p/12D3KooWSelf";
  EXPECT_EQ(first(), kPeers[1]);
}

/** One contact whose row names a relay at an address of its own; every relay carries media. */
class LiveHopContactAddressTest : public ::testing::Test {
protected:
  static std::string At(const char* host) { return "/ip4/" + std::string(host) + "/udp/4001/adp/2/p2p/" + kPeers[0]; }
  static mesh::MeshDirectoryNode Listed(const char* host) {
    mesh::MeshDirectoryNode node;
    node.peer_id = kPeers[0];
    node.multiaddrs = {At(host)};
    node.media_relay = true;
    return node;
  }
  void SetUp() override {
    Contact contact;
    contact.ids = {core::ContactId{.kind = core::ContactIdKind::Account, .value = "account:carol", .primary = true}};
    contact.remote.endpoints = {core::DirectoryDevice{.peer_id = kPeers[0], .multiaddrs = {At("198.51.100.9")}}};
    contact.multiaddrs = {At("198.51.100.9")};
    accounts_.rows.push_back(contact);
    rig_.deps.prefer_contacts = true;
    rig_.deps.peer_has_media_relay = [](const std::string&) { return true; };
    rig_.dial.no_address = {kPeers[0]};
    ranking_.SetMediaRelayDeps(&rig_.deps);
  }
  /** The one ranked hop's address. */
  std::string RankedAt() const {
    const auto ranked = ranking_.Ranked();
    EXPECT_EQ(ranked.size(), 1U);
    if (ranked.size() != 1) {
      return "(none)";
    }
    EXPECT_EQ(ranked.front().peer_id, kPeers[0]);
    EXPECT_EQ(ranked.front().affinity, mesh::MeshHopAffinity::Contact) << "the row gives the place";
    return ranked.front().multiaddr;
  }

  Rig rig_{{}};
  Accounts accounts_;
  LiveHopRanking ranking_{accounts_};
};

TEST_F(LiveHopContactAddressTest, TheDialRegistrySaysWhereTheRelayIs) {
  rig_.dial.no_address.clear();
  rig_.dial.address[kPeers[0]] = At("203.0.113.8");
  rig_.deps.list_directory_nodes = [] { return std::vector<mesh::MeshDirectoryNode>{Listed("203.0.113.5")}; };
  EXPECT_EQ(RankedAt(), At("203.0.113.8"));
}

TEST_F(LiveHopContactAddressTest, WithoutOneTheListingThatNamesTheRelayDoes) {
  rig_.deps.effective_seeds = [] { return live_testing::LiveTestMesh::SeedsOf({At("203.0.113.7")}); };
  EXPECT_EQ(RankedAt(), At("203.0.113.7")) << "a seed";
  rig_.deps.list_dht_nodes = [] { return std::vector<mesh::MeshDirectoryNode>{Listed("203.0.113.6")}; };
  EXPECT_EQ(RankedAt(), At("203.0.113.6")) << "the DHT";
  rig_.deps.list_directory_nodes = [] { return std::vector<mesh::MeshDirectoryNode>{Listed("203.0.113.5")}; };
  EXPECT_EQ(RankedAt(), At("203.0.113.5")) << "the directory";
}

TEST_F(LiveHopContactAddressTest, NamedByNobodyElseItHasNone) {
  EXPECT_EQ(RankedAt(), "");
}

TEST_F(LiveHopContactAddressTest, ASeedLeftOutSaysNothing) {
  rig_.deps.effective_seeds = [] { return live_testing::LiveTestMesh::SeedsOf({At("203.0.113.7")}); };
  rig_.deps.seed_dial_ok = [] { return false; };
  EXPECT_EQ(RankedAt(), "");
}

/** V071: a device at 10.1.0.3 whose person has nodes; two seeds beside them. */
struct OwnNodesRig {
  OwnNodesRig() {
    rig.ranking.SetMediaRelayDeps(nullptr);
    ranking.SetMediaRelayDeps(&rig.deps);
    rig.deps.local_advertise_multiaddrs = {"/ip4/10.1.0.3/udp/4001/adp/2/p2p/12D3KooWSelf"};
    rig.deps.own_nodes = [this] { return nodes; };
    rig.deps.peer_lan_confirmed = [this](const std::string& peer) { return on_lan.contains(peer); };
    rig.deps.reach_held_down = [this](const std::string& peer) { return held_down.contains(peer); };
    rig.deps.resolve_remote_listen_by_peer = [this] { return remotes; };
    rig.dial.no_address = {"own1", "own2", "own3", "own4", "own5"};
  }

  static LiveOwnNode Node(const std::string& peer, const std::vector<std::string>& hosts, const bool owned = true) {
    LiveOwnNode node;
    node.peer_id = peer;
    node.owned = owned;
    for (const std::string& host : hosts) {
      node.multiaddrs.push_back("/ip4/" + host + "/udp/4001/adp/2/p2p/" + peer);
    }
    return node;
  }

  std::vector<std::string> Order(const LiveHopScope scope, const bool lan_confirmed,
                                 const std::vector<std::string>& peers = {"account:B"}) const {
    std::vector<std::string> out;
    for (const mesh::MeshHopCandidate& hop : ranking.RankedFor(scope, false, "", lan_confirmed, peers)) {
      out.push_back(hop.peer_id);
    }
    return out;
  }

  Rig rig{{kPeers[0], kPeers[1]}};
  Accounts accounts;
  LiveHopRanking ranking{accounts};
  std::vector<LiveOwnNode> nodes;
  std::set<std::string> on_lan;
  std::set<std::string> held_down;
  std::unordered_map<std::string, std::vector<std::string>> remotes;
};

TEST(OwnNodesTest, FirstOnOneConfirmedNetworkElseAfterTheDurableRelays) {
  OwnNodesRig own;
  own.nodes = {OwnNodesRig::Node("own1", {"203.0.113.40"})};
  const std::vector<std::string> after = {kPeers[0], kPeers[1], "own1"};
  const std::vector<std::string> before = {"own1", kPeers[0], kPeers[1]};
  EXPECT_EQ(own.Order(LiveHopScope::Link, true), before);
  EXPECT_EQ(own.Order(LiveHopScope::Link, false), after) << "one network by its numbers only";
  EXPECT_EQ(own.Order(LiveHopScope::Site, true), after);
  EXPECT_EQ(own.Order(LiveHopScope::Wide, true), after);

  own.held_down = {"own1"};
  EXPECT_EQ(own.Order(LiveHopScope::Link, true), after) << "held down: last, whichever kind it is";
  own.held_down = {kPeers[0], kPeers[1]};
  own.rig.deps.list_media_relay_peers = [] { return std::vector<std::string>{kPeers[0], kPeers[1]}; };
  EXPECT_EQ(own.Order(LiveHopScope::Wide, false), before);
}

TEST(OwnNodesTest, OnlyTheOwnersOrderHasThem) {
  OwnNodesRig own;
  own.nodes = {OwnNodesRig::Node("own1", {"203.0.113.40"})};
  own.rig.deps.effective_seeds = nullptr;
  EXPECT_TRUE(own.ranking.Ranked().empty()) << "an invitee asks and names none of its own nodes";
  EXPECT_TRUE(own.ranking.DialableHopIds().empty());
  EXPECT_EQ(own.Order(LiveHopScope::Wide, false), std::vector<std::string>{"own1"});
  EXPECT_TRUE(own.ranking.IsOwnNode("own1"));
  EXPECT_FALSE(own.ranking.IsOwnNode(kPeers[0]));
  EXPECT_FALSE(own.ranking.IsOwnNode(""));
  own.rig.deps.own_nodes = nullptr;
  EXPECT_FALSE(own.ranking.IsOwnNode("own1"));
  EXPECT_TRUE(own.Order(LiveHopScope::Wide, false).empty());
}

// A node listed without an address is reached by its PeerId: where this device holds one for it, or by a circuit.
TEST(OwnNodesTest, ANodeWithoutAnAddressNeedsOneOfOurOwnOrACircuit) {
  OwnNodesRig own;
  own.nodes = {OwnNodesRig::Node("own1", {})};
  own.rig.deps.effective_seeds = nullptr;
  const auto dialable = [&own] {
    const auto hops = own.ranking.RankedFor(LiveHopScope::Wide, false, "", false, {"account:B"});
    return hops.size() == 1 && hops[0].dialable;
  };
  EXPECT_TRUE(dialable()) << "by a circuit";
  own.rig.deps.circuit_reach = nullptr;
  EXPECT_FALSE(dialable());
  own.rig.dial.on_anothers_word = {"own1"};
  EXPECT_FALSE(dialable()) << "at an address on another's word";
  own.rig.dial.dialable = {"own1"};
  EXPECT_TRUE(dialable());
}

TEST(OwnNodesTest, AtMostFourTheOwnedOnesFirstEachOnce) {
  OwnNodesRig own;
  own.rig.deps.effective_seeds = nullptr;
  own.nodes = {OwnNodesRig::Node("own1", {"203.0.113.41"}, false),
               OwnNodesRig::Node("own2", {"203.0.113.42"}, false),
               OwnNodesRig::Node("own3", {"203.0.113.43"}),
               OwnNodesRig::Node("own3", {"203.0.113.44"}),
               OwnNodesRig::Node("", {"203.0.113.45"}),
               OwnNodesRig::Node("own4", {"203.0.113.46"}),
               OwnNodesRig::Node("own5", {"203.0.113.47"}, false)};
  EXPECT_EQ(own.Order(LiveHopScope::Wide, false), (std::vector<std::string>{"own3", "own4", "own1", "own2"}));
  own.nodes.erase(own.nodes.begin()); // its registration ended: out at the next read
  EXPECT_EQ(own.Order(LiveHopScope::Wide, false), (std::vector<std::string>{"own3", "own4", "own2", "own5"}));
}

TEST(OwnNodesTest, UnderTrustedRelaysOnlyANodeCountsByItsProvedOwner) {
  OwnNodesRig own;
  own.rig.deps.effective_seeds = nullptr;
  own.rig.deps.trusted_relays_only = true;
  own.accounts.trust = {{"account:friend", TrustLevel::Friendly}, {"account:known", TrustLevel::Unknown}};
  LiveOwnNode friends = OwnNodesRig::Node("own2", {"203.0.113.42"}, false);
  friends.owner_account = "account:friend";
  LiveOwnNode known = OwnNodesRig::Node("own3", {"203.0.113.43"}, false);
  known.owner_account = "account:known";
  LiveOwnNode stranger = OwnNodesRig::Node("own4", {"203.0.113.44"}, false);
  stranger.owner_account = "account:nobody";
  const LiveOwnNode unproved = OwnNodesRig::Node("own5", {"203.0.113.45"}, false);
  own.nodes = {unproved, stranger, known, friends, OwnNodesRig::Node("own1", {"203.0.113.41"})};
  EXPECT_EQ(own.Order(LiveHopScope::Wide, false), (std::vector<std::string>{"own1", "own2"}));
  own.rig.deps.trusted_relays_only = false;
  EXPECT_EQ(own.Order(LiveHopScope::Wide, false).size(), 4u) << "any of them otherwise, four at most";
}

// Whose nodes are trusted as a Friendly contact's: the published list says it, and a contact's own row does not.
TEST(FriendlyDevicesTest, UnderTrustedRelaysOnlyTheListSaysWhoseNodesCarryACall) {
  OwnNodesRig own;
  own.rig.deps.effective_seeds = nullptr;
  own.rig.deps.trusted_relays_only = true;
  own.rig.deps.list_media_relay_peers = [] { return kPeers; };
  Contact row;
  row.trust = TrustLevel::Friendly;
  row.ids.push_back({core::ContactIdKind::PeerId, kPeers[0], true});
  own.accounts.rows = {row};
  EXPECT_TRUE(own.Order(LiveHopScope::Wide, false).empty()) << "no list: nobody's";

  std::unordered_set<std::string> friends = {kPeers[1], "account:friend"};
  own.rig.deps.friendly_devices = [&friends] { return friends; };
  EXPECT_EQ(own.Order(LiveHopScope::Wide, false), std::vector<std::string>{kPeers[1]}) << "the list, not the row";
  friends.clear();
  EXPECT_TRUE(own.Order(LiveHopScope::Wide, false).empty()) << "read again at each ranking";
  own.rig.deps.trusted_relays_only = false;
  EXPECT_EQ(own.Order(LiveHopScope::Wide, false).size(), kPeers.size());
}

TEST(FriendlyDevicesTest, AFriendsNodeIsNoOperatorsRepeat) {
  OwnNodesRig own;
  own.rig.deps.effective_seeds = nullptr;
  own.rig.deps.list_media_relay_peers = [] { return kPeers; };
  own.rig.deps.list_directory_nodes = [] {
    std::vector<mesh::MeshDirectoryNode> nodes;
    for (size_t i = 0; i < kPeers.size(); ++i) {
      mesh::MeshDirectoryNode node;
      node.peer_id = kPeers[i];
      node.media_relay = true;
      node.multiaddrs = {SeedAddr(kPeers[i])};
      node.account_id = i < 2 ? "account:operator" : "account:other";
      nodes.push_back(std::move(node));
    }
    return nodes;
  };
  const std::vector<std::string> repeat_last = own.Order(LiveHopScope::Wide, false);
  ASSERT_EQ(repeat_last.size(), 3u);
  const std::string repeat = repeat_last.back(); // the operator's second node goes after the others
  ASSERT_NE(repeat, kPeers[2]);
  own.rig.deps.friendly_devices = [&repeat] { return std::unordered_set<std::string>{repeat}; };
  EXPECT_NE(own.Order(LiveHopScope::Wide, false).back(), repeat);
}

TEST(OwnNodesTest, PrivateAddressesAloneServeTheNetworkTheyAreOn) {
  OwnNodesRig own;
  own.rig.deps.effective_seeds = nullptr;
  own.nodes = {OwnNodesRig::Node("own1", {"10.1.0.10"})};
  const std::vector<std::string> in = {"own1"};
  EXPECT_EQ(own.Order(LiveHopScope::Wide, false), in)
      << "in our own subnet, without a link; the other's address is unknown: not another network";
  EXPECT_EQ(own.ranking.HopMultiaddr("own1"), own.nodes[0].multiaddrs[0]);
  own.remotes["account:B"] = {"/ip4/10.1.0.44/udp/4001/adp/2/p2p/b"};
  EXPECT_EQ(own.Order(LiveHopScope::Link, true), in);
  own.remotes["account:B"] = {"/ip4/192.168.7.4/udp/4001/adp/2/p2p/b"};
  EXPECT_TRUE(own.Order(LiveHopScope::Site, false).empty()) << "someone is elsewhere";
  EXPECT_EQ(own.Order(LiveHopScope::Wide, false, {"account:C"}), in) << "who is not in the call counts for nothing";
  own.nodes = {OwnNodesRig::Node("own1", {"10.1.0.10", "203.0.113.40"})};
  EXPECT_EQ(own.Order(LiveHopScope::Site, false), in) << "it has a public address too";
  EXPECT_EQ(own.ranking.HopMultiaddr("own1"), own.nodes[0].multiaddrs[1]);
}

TEST(OwnNodesTest, InAnotherSubnetAPrivateNodeNeedsALink) {
  OwnNodesRig own;
  own.rig.deps.effective_seeds = nullptr;
  own.nodes = {OwnNodesRig::Node("own1", {"10.1.7.10"})};
  EXPECT_TRUE(own.Order(LiveHopScope::Wide, false).empty());
  EXPECT_EQ(own.ranking.HopMultiaddr("own1"), "");
  own.on_lan = {"own1"};
  EXPECT_EQ(own.Order(LiveHopScope::Wide, false), std::vector<std::string>{"own1"});
  EXPECT_EQ(own.ranking.HopMultiaddr("own1"), "") << "reached by its PeerId, on the link we have";
  own.remotes["account:B"] = {"/ip4/192.168.7.4/udp/4001/adp/2/p2p/b"};
  EXPECT_TRUE(own.Order(LiveHopScope::Site, false).empty()) << "someone is elsewhere";
}

TEST(OwnNodesTest, ANodeOnThisComputerIsNamedAtItsNetworksAddress) {
  OwnNodesRig own;
  own.rig.deps.effective_seeds = nullptr;
  own.nodes = {OwnNodesRig::Node("own1", {"127.0.0.1", "10.1.0.3"})};
  EXPECT_EQ(own.Order(LiveHopScope::Wide, false), std::vector<std::string>{"own1"});
  EXPECT_EQ(own.ranking.HopMultiaddr("own1"), own.nodes[0].multiaddrs[1]);
  own.remotes["account:B"] = {"/ip4/192.168.7.4/udp/4001/adp/2/p2p/b"};
  EXPECT_TRUE(own.Order(LiveHopScope::Site, false).empty()) << "loopback makes it no public node";
  own.remotes.clear();
  own.nodes = {OwnNodesRig::Node("own1", {"127.0.0.1"})};
  own.on_lan = {"own1"};
  EXPECT_TRUE(own.Order(LiveHopScope::Wide, false).empty()) << "nobody else can dial it";
  for (const std::string host :
       {"/ip6/::1", "/ip4/127.0.1.1", "/dns4/localhost", "/dns4/10.1.0.10", "/ip6/::ffff:10.1.0.10"}) {
    own.nodes[0].multiaddrs = {host + "/udp/4001/adp/2/p2p/own1"};
    EXPECT_TRUE(own.Order(LiveHopScope::Wide, false).empty()) << host;
  }
}

TEST(OwnNodesTest, ANodeThatIsADurableRelayTooKeepsTheBetterPlace) {
  OwnNodesRig own;
  own.nodes = {OwnNodesRig::Node(kPeers[1], {"203.0.113.40"}), OwnNodesRig::Node("own1", {"203.0.113.41"})};
  EXPECT_EQ(own.Order(LiveHopScope::Wide, false), (std::vector<std::string>{kPeers[0], kPeers[1], "own1"}));
  EXPECT_EQ(own.Order(LiveHopScope::Link, true), (std::vector<std::string>{kPeers[1], "own1", kPeers[0]}));
}

TEST(OwnNodesTest, ANodeWhoseLoadRefusesNewCallsIsOut) {
  OwnNodesRig own;
  own.rig.deps.effective_seeds = nullptr;
  own.nodes = {OwnNodesRig::Node("own1", {"203.0.113.40"})};
  for (const auto load : {mesh::ServiceLoad::Full, mesh::ServiceLoad::Draining}) {
    own.rig.deps.hop_load = [load](const std::string&) { return load; };
    EXPECT_TRUE(own.Order(LiveHopScope::Wide, false).empty());
  }
  for (const auto load : {mesh::ServiceLoad::Unknown, mesh::ServiceLoad::Open, mesh::ServiceLoad::Busy}) {
    own.rig.deps.hop_load = [load](const std::string&) { return load; };
    EXPECT_EQ(own.Order(LiveHopScope::Wide, false).size(), 1u);
  }
}

// V071 § 3: a guest that has the node in its own list dials it at its own record's address, not the notice's.
TEST(OwnNodesTest, AGuestDialsItsOwnRecordsAddress) {
  OwnNodesRig own;
  own.nodes = {OwnNodesRig::Node("own1", {"203.0.113.40", "10.1.0.10"}, false)};
  const std::string named = "/ip4/10.1.0.77/udp/4001/adp/2/p2p/own1";
  using Ma = std::optional<std::string>;
  EXPECT_EQ(own.ranking.GuestHopMa("own1", named), Ma(own.nodes[0].multiaddrs[1]));
  EXPECT_EQ(own.ranking.GuestHopMa("own2", "/ip4/10.1.0.77/udp/4001/adp/2/p2p/own2"), std::nullopt);
  own.nodes = {OwnNodesRig::Node("own1", {"192.168.7.10"}, false)};
  EXPECT_EQ(own.ranking.GuestHopMa("own1", named), std::nullopt) << "not in our subnet";
  own.nodes.clear();
  EXPECT_EQ(own.ranking.GuestHopMa("own1", named), std::nullopt) << "the registration ended";
}

/**
 * V071 § 4: the group's owner from the ring on. The person has nodes; the relays answer a quote when the test says; the
 * attach of each takes the time the test gives it. The clock is the test's.
 */
struct RingRig : OwnNodesRig {
  RingRig() {
    rig.deps.relay = &relay;
    rig.deps.circuit_reach = nullptr;
    relay.hold_quotes = true;
    for (const std::string& peer : {kPeers[0], kPeers[1], kPeers[2]}) {
      rig.dial.dialable.insert(peer);
    }
    for (const char* peer : {"own1", "own2", "own3", "own4", "own5"}) {
      rig.dial.dialable.insert(peer);
    }
    planning.SetMediaRelayDeps(&rig.deps);
    planning.SetOutbox(OutboxTo<LiveHopPlanningEvent>([this](LiveHopPlanningEvent& event) { planning.Handle(event); }));
    pick.SetOutbox(OutboxTo<LiveHopPickEvent>([this](LiveHopPickEvent& event) { pick.Handle(event); }));
  }

  template <typename Event>
  OwnerOutbox<Event> OutboxTo(std::function<void(Event&)> handle) {
    typename OwnerOutbox<Event>::Sink sink;
    const auto later = [this, handle](const std::chrono::milliseconds delay, Event event) -> OwnerExecutor::TimerId {
      due.emplace(now_ms + delay.count(), [handle, event = std::move(event)]() mutable { handle(event); });
      return 1;
    };
    sink.emit = [later](Event event) { (void)later({}, std::move(event)); };
    sink.after = later;
    return OwnerOutbox<Event>(std::move(sink));
  }

  /** The time goes on by `ms`, with all that falls due. */
  void Run(const int64_t ms = 0) {
    const int64_t until = now_ms + ms;
    while (!due.empty() && due.begin()->first <= until) {
      now_ms = due.begin()->first;
      auto step = due.extract(due.begin());
      step.mapped()();
    }
    now_ms = until;
  }

  void Ring() {
    plan = planning.Plan(invitees, "account:A");
    ASSERT_TRUE(plan);
    planning.AskWhileRinging("call:1", invitees, "account:A");
    Run();
  }
  void Answer(const std::string& hop, const bool ok = true) {
    ok ? (void)relay.refusing_hops.erase(hop) : (void)relay.refusing_hops.insert(hop);
    EXPECT_TRUE(relay.AnswerQuote(hop)) << hop << " was not asked";
    Run();
  }
  std::vector<std::string> Asked() const {
    std::vector<std::string> out;
    for (const auto& [hop, answer] : relay.held_quotes) {
      out.push_back(hop);
    }
    return out;
  }

  void Pick() {
    LiveHopAsk ask;
    ask.session_id = "call:1";
    ask.peer_identities = invitees;
    ask.planned_hop = plan;
    ask.expected_gen = gen;
    LiveHopPick::Hooks hooks;
    hooks.attach = [this](const LiveHopTry& hop, std::function<void(Roe<void>)> done) {
      tries.push_back(hop);
      tried_at.push_back(now_ms);
      const bool fails = failing.contains(hop.peer_id);
      due.emplace(now_ms + attach_ms, [fails, done = std::move(done)]() {
        done(fails ? Roe<void>(Error("attach refused")) : Roe<void>());
      });
    };
    pick.Walk(ask, std::move(hooks), [this](LiveHopPick::Result r) { result = std::move(r); });
    Run();
  }
  std::vector<std::string> Tried() const {
    std::vector<std::string> out;
    for (const LiveHopTry& hop : tries) {
      out.push_back(hop.peer_id);
    }
    return out;
  }

  std::vector<std::string> invitees = {"account:B", "account:C"};
  live_testing::FakeMediaRelayClient relay;
  std::optional<LivePlannedHop> plan;
  LiveHopPlanning planning{[this](const LiveSessionId&) { return plan; }, ranking};
  LiveHopPick pick{rig.deps, ranking, planning.Questions(), rig.path};
  std::multimap<int64_t, std::function<void()>> due;
  int64_t now_ms = 0;
  uint64_t gen = 0;
  int64_t attach_ms = 0;
  std::set<std::string> failing;
  std::vector<LiveHopTry> tries;
  std::vector<int64_t> tried_at;
  std::optional<LiveHopPick::Result> result;
};

using Names = std::vector<std::string>;

/** Four nodes in public reach; own4 and own5 are registered, own5 is one too many. */
std::vector<LiveOwnNode> FiveNodes() {
  return {OwnNodesRig::Node("own5", {"203.0.113.45"}, false), OwnNodesRig::Node("own1", {"203.0.113.41"}),
          OwnNodesRig::Node("own2", {"203.0.113.42"}), OwnNodesRig::Node("own3", {"203.0.113.43"}),
          OwnNodesRig::Node("own4", {"203.0.113.44"})};
}

TEST(AskWhileRingingTest, ThePlannedOneTheNextTwoAndFourOfTheirOwnAtOnceForAQuoteOnly) {
  RingRig ring;
  std::vector<std::string> seeds = kPeers;
  seeds.push_back("12D3KooWAkMs8sVwGMMFhkRkyFqmXcYnDGJ8mvc1GUoD7hG8TmPc");
  ring.rig.deps.effective_seeds = [&] {
    std::vector<mesh::MeshSeed> out;
    for (const std::string& peer : seeds) {
      out.push_back({peer, SeedAddr(peer), mesh::MeshSeedOrigin::Configured, true});
    }
    return out;
  };
  ring.nodes = FiveNodes();
  const Names order = ring.Order(LiveHopScope::Wide, false, ring.invitees);
  ASSERT_EQ(order.size(), 8u) << "four seeds, four of the five nodes";
  ring.Ring();
  EXPECT_EQ(ring.plan->peer_id, order[0]);
  Names expected = {order[0], order[1], order[2], "own1", "own2", "own3", "own4"};
  std::sort(expected.begin(), expected.end());
  EXPECT_EQ(ring.Asked(), expected);
  ring.Answer("own1");
  EXPECT_EQ(ring.relay.last_quote_session, "call:1");
  EXPECT_EQ(ring.relay.attach_calls, 0) << "no seat is taken";
}

TEST(AskWhileRingingTest, NobodyIsAskedForAPairAndNoRelayThatIsNotTrusted) {
  RingRig ring;
  ring.planning.AskWhileRinging("call:1", {"account:B"}, "account:A"); // no plan: a pair
  EXPECT_TRUE(ring.Asked().empty());

  ring.rig.deps.trusted_relays_only = true;
  ring.rig.deps.effective_seeds = [] {
    return std::vector<mesh::MeshSeed>{{kPeers[0], SeedAddr(kPeers[0]), mesh::MeshSeedOrigin::Configured, false},
                                       {kPeers[1], SeedAddr(kPeers[1]), mesh::MeshSeedOrigin::Configured, true}};
  };
  ring.accounts.trust = {{"account:friend", TrustLevel::Friendly}};
  LiveOwnNode friends = OwnNodesRig::Node("own2", {"203.0.113.42"}, false);
  friends.owner_account = "account:friend";
  ring.nodes = {OwnNodesRig::Node("own1", {"203.0.113.41"}), friends,
                OwnNodesRig::Node("own3", {"203.0.113.43"}, false)};
  ring.Ring();
  Names expected = {kPeers[1], "own1", "own2"};
  std::sort(expected.begin(), expected.end());
  EXPECT_EQ(ring.Asked(), expected);
}

TEST(AskWhileRingingTest, ThisDevicesOwnHostingIsNotAsked) {
  RingRig ring;
  ring.rig.deps.prefer_local_as_hop = true;
  ring.rig.deps.serves_media_relay = [] { return true; };
  ring.rig.deps.local_advertise_multiaddrs = {"/ip4/10.1.0.3/udp/4001/adp/2/p2p/" + ring.relay.local_peer_id};
  ring.remotes = {{"account:B", {"/ip4/10.1.0.4/udp/4001/adp/2/p2p/b"}},
                  {"account:C", {"/ip4/10.1.0.5/udp/4001/adp/2/p2p/c"}}};
  ring.on_lan = {"account:B", "account:C"};
  ring.nodes = {OwnNodesRig::Node("own1", {"203.0.113.41"})};
  ring.Ring();
  ASSERT_EQ(ring.plan->peer_id, ring.relay.local_peer_id) << "one network: its own hosting first";
  Names expected = {kPeers[0], kPeers[1], "own1"};
  std::sort(expected.begin(), expected.end());
  EXPECT_EQ(ring.Asked(), expected);
  ring.Pick();
  EXPECT_EQ(ring.Tried(), Names{ring.relay.local_peer_id}) << "and it waits for nobody's answer";
}

// A question of the owner's that failed, before the join or during the walk: that relay is tried after all the rest.
TEST(OwnersQuestionTest, ARelayWhoseQuestionFailedIsTriedLast) {
  RingRig ring;
  ring.nodes = {OwnNodesRig::Node("own1", {"203.0.113.41"})};
  ring.Ring();
  const std::string planned = ring.plan->peer_id;
  const std::string second = planned == kPeers[0] ? kPeers[1] : kPeers[0];
  ring.Answer(planned, false);
  ring.Answer(second);
  ring.Answer("own1");
  ring.failing = {planned, second, "own1"};
  ring.Pick();
  EXPECT_EQ(ring.Tried(), (Names{second, "own1", planned})) << "the planned one too, and it is not left out";
  ASSERT_TRUE(ring.result);
  EXPECT_FALSE(ring.result->picked);
  EXPECT_EQ(ring.result->failures.size(), 3u);

  RingRig during;
  during.nodes = ring.nodes;
  during.Ring();
  during.Pick(); // the third answered at once: the planned one's question is open
  EXPECT_TRUE(during.tries.empty()) << "it gets the rest of its time";
  during.Run(1'000);
  during.Answer(planned, false);
  EXPECT_TRUE(during.tries.empty()) << "then the next one's turn, open too";
  during.Answer(second);
  EXPECT_EQ(during.Tried(), Names{second});
  EXPECT_EQ(during.tried_at, std::vector<int64_t>{1'000});
  ASSERT_TRUE(during.result && during.result->picked);
  EXPECT_EQ(during.result->passed_over, Names{planned}) << "the walk did not come to it, and it failed all the same";
  EXPECT_TRUE(ring.result->passed_over.empty()) << "all were tried";
}

// A walk that stops because another take replaced it gives no verdict and takes no answer from the pick that follows.
TEST(OwnersQuestionTest, AStaleWalkLeavesTheAnswersToThePickThatReplacedIt) {
  RingRig ring;
  ring.nodes = {OwnNodesRig::Node("own1", {"203.0.113.41"})};
  ring.Ring();
  const std::string planned = ring.plan->peer_id;
  const std::string second = planned == kPeers[0] ? kPeers[1] : kPeers[0];
  ring.gen = ring.rig.path.ClaimFlight();
  ring.Pick(); // it waits for the planned one's answer
  ring.Run(1'000);
  ring.gen = ring.rig.path.ClaimFlight();
  ring.Answer(planned, false); // it wakes, finds itself replaced and stops
  ASSERT_TRUE(ring.result);
  EXPECT_TRUE(ring.result->stale);
  EXPECT_TRUE(ring.tries.empty());
  EXPECT_TRUE(ring.result->passed_over.empty()) << "no verdict";

  ring.result.reset();
  ring.Pick();
  EXPECT_TRUE(ring.tries.empty()) << "the second's question is still open: it is not asked anew";
  ring.Run(500);
  ring.Answer(second);
  EXPECT_EQ(ring.Tried(), Names{second}) << "the planned one failed before, and goes last";
  EXPECT_EQ(ring.tried_at, std::vector<int64_t>{1'500});
  ASSERT_TRUE(ring.result && ring.result->picked);
  EXPECT_EQ(ring.result->passed_over, Names{planned});
}

TEST(OwnersQuestionTest, AnOpenQuestionEndsFiveSecondsAfterTheRingBegan) {
  RingRig ring;
  ring.nodes = FiveNodes();
  ring.Ring();
  ring.Run(2'000);
  ring.Pick();
  ring.Run(2'999);
  EXPECT_TRUE(ring.tries.empty());
  const std::string planned = ring.plan->peer_id;
  ring.failing = {kPeers[0], kPeers[1], "own1", "own2", "own3", "own4"};
  ring.Run(1); // nobody answered: each is tried, in the order it had
  ASSERT_EQ(ring.tries.size(), 6u);
  EXPECT_EQ(ring.tries[0].peer_id, planned);
  EXPECT_EQ(ring.tried_at.front(), 5'000);
  EXPECT_TRUE(ring.result);
}

// Four of the person's nodes that never answer: the pick is past them when the ring is five seconds old.
TEST(OwnNodesTurnTest, SilentNodesHoldThePickUntilTheirTimeIsOverAndNoLonger) {
  for (const int64_t rang_ms : {0, 6'000}) {
    RingRig ring;
    ring.rig.deps.effective_seeds = nullptr;
    ring.rig.deps.list_media_relay_peers = [] { return Names{kPeers[2]}; }; // a contact's device, after them
    ring.nodes = FiveNodes();
    ring.Ring();
    ring.Answer(kPeers[2]);
    ring.Run(rang_ms);
    ring.Pick();
    ring.Run(5'000);
    ASSERT_FALSE(ring.tries.empty());
    EXPECT_EQ(ring.tries[0].peer_id, kPeers[2]);
    EXPECT_EQ(ring.tried_at[0], std::max<int64_t>(rang_ms, 5'000));
  }
}

TEST(OwnNodesTurnTest, TheFirstInOrderThatAnswersWellKeepsItsTurn) {
  RingRig ring;
  ring.rig.deps.effective_seeds = nullptr;
  ring.nodes = FiveNodes();
  ring.Ring();
  ring.Pick();
  ring.Run(300);
  ring.Answer("own2"); // nearer, and second in the order
  EXPECT_TRUE(ring.tries.empty());
  ring.Run(1'600);
  ring.Answer("own1");
  ASSERT_EQ(ring.Tried(), Names{"own1"});
  EXPECT_EQ(ring.tried_at[0], 1'900);
  ASSERT_TRUE(ring.result && ring.result->picked);

  RingRig refused;
  refused.rig.deps.effective_seeds = nullptr;
  refused.nodes = FiveNodes();
  refused.Ring();
  refused.Pick();
  refused.Answer("own2");
  refused.Answer("own1", false); // its list of members lags, or it is full
  EXPECT_EQ(refused.Tried(), Names{"own2"}) << "passed over at once";
}

TEST(OwnNodesTurnTest, OneAttachIsTheirTurnAndItEndsWithinThirteenSeconds) {
  RingRig ring;
  ring.rig.deps.effective_seeds = nullptr;
  ring.rig.deps.list_media_relay_peers = [] { return Names{kPeers[2]}; };
  ring.nodes = FiveNodes();
  ring.Ring();
  ring.Answer(kPeers[2]);
  ring.Pick();
  ring.Answer("own2");
  ring.attach_ms = 8'000;
  ring.failing = {"own2"};
  ring.Run(5'000); // own1 said nothing in its time
  ASSERT_EQ(ring.Tried(), Names{"own2"});
  EXPECT_EQ(ring.tries[0].within, std::chrono::milliseconds(8'000)) << "its quote and its attach together";
  ring.Run(8'000);
  EXPECT_EQ(ring.Tried(), (Names{"own2", kPeers[2]}));
  EXPECT_EQ(ring.tried_at[1], 13'000);
  EXPECT_EQ(ring.tries[1].within.count(), 0) << "the usual times";

  RingRig all;
  all.nodes = FiveNodes();
  all.Ring();
  for (const std::string& hop : all.Asked()) {
    all.Answer(hop, hop != "own3");
  }
  all.failing = {kPeers[0], kPeers[1], "own1", "own2", "own3", "own4"};
  all.Pick();
  const std::string planned = all.plan->peer_id;
  const std::string second = planned == kPeers[0] ? kPeers[1] : kPeers[0];
  EXPECT_EQ(all.Tried(), (Names{planned, second, "own1", "own2", "own4", "own3"}))
      << "the ones not tried in their turn come after the rest, and who refused comes last";
  ASSERT_EQ(all.tries.size(), 6u);
  EXPECT_GT(all.tries[2].within.count(), 0);
  EXPECT_EQ(all.tries[3].within.count(), 0) << "their turn is over: the usual times, and a way to it if it has none";
}

TEST(OwnNodesTurnTest, OnesNotAskedWhileItRangAreAskedTogetherAtTheirTurn) {
  RingRig ring;
  ring.nodes = FiveNodes();
  ring.failing = {kPeers[0], kPeers[1]};
  ring.Pick(); // the owner now is not who placed the call
  EXPECT_EQ(ring.Tried().size(), 2u) << "a relay not asked is tried as ever";
  EXPECT_EQ(ring.Asked(), (Names{"own1", "own2", "own3", "own4"}));
  ring.Run(4'999);
  EXPECT_EQ(ring.tries.size(), 2u);
  ring.failing.insert("own1");
  ring.Run(1);
  ASSERT_TRUE(ring.result && ring.result->picked) << "all four are silent: each is tried after the rest";
  EXPECT_EQ(ring.tries.size(), 4u);
  EXPECT_EQ(ring.result->picked->peer_id, "own2");

  ring.tries.clear();
  ring.relay.held_quotes.clear();
  ring.Pick();
  EXPECT_EQ(ring.Asked(), (Names{"own1", "own2", "own3", "own4"})) << "a later pick asks anew";
}

TEST(OwnNodesTurnTest, ANodeThatAsksWhatTheCallerDoesNotTakeOrLostItsLinkIsPassedOver) {
  RingRig ring;
  ring.rig.deps.effective_seeds = nullptr;
  ring.nodes = FiveNodes();
  ring.rig.policy.quote_gate = [](const LiveRelayQuote& quote) -> Roe<void> {
    return quote.rate > 0 ? Roe<void>(Error("paid")) : Roe<void>();
  };
  ring.Ring();
  ring.relay.quote_rate = std::numeric_limits<double>::max();
  ring.Answer("own1");
  ring.relay.quote_rate = 0;
  ring.Answer("own2");
  ring.Answer("own3");
  ring.rig.dial.dialable.erase("own2");
  ring.rig.dial.on_anothers_word = {"own2"}; // no way of this device's own
  ring.Pick();
  EXPECT_EQ(ring.Tried(), Names{"own3"}) << "own1 asks for a price, own2's link has gone";
  ASSERT_FALSE(ring.tries.empty());
  EXPECT_GT(ring.tries[0].within.count(), 0) << "in their turn";
}

TEST(OwnNodesTurnTest, TheUploadANodeAllowsNeitherChoosesNorBarsIt) {
  for (const int64_t up_bps : {int64_t{0}, std::numeric_limits<int64_t>::max()}) {
    RingRig ring;
    ring.rig.deps.effective_seeds = nullptr;
    ring.nodes = FiveNodes();
    ring.Ring();
    ring.relay.quote_up_bps = up_bps;
    ring.Answer("own1");
    ring.relay.quote_up_bps = 64'000;
    ring.Answer("own2");
    ring.Pick();
    EXPECT_EQ(ring.Tried(), Names{"own1"}) << up_bps;
  }
}

TEST(OwnersQuestionTest, AWaitingWalkEndsWhenThePathMovedOnOrTheMediaStopped) {
  RingRig ring;
  ring.Ring();
  ring.gen = ring.rig.path.ClaimFlight();
  ring.Pick();
  EXPECT_FALSE(ring.result);
  (void)ring.rig.path.ClaimFlight();
  ring.planning.Forget("call:1");
  ring.Run();
  ASSERT_TRUE(ring.result);
  EXPECT_TRUE(ring.result->stale);
  EXPECT_TRUE(ring.tries.empty());
  EXPECT_TRUE(ring.relay.AnswerQuote(ring.plan->peer_id));
  ring.Run();
  EXPECT_EQ(ring.planning.Questions().Of("call:1", ring.plan->peer_id), LiveHopAnswer::NotAsked)
      << "an answer to a call that ended is nobody's";
}

TEST(OwnersQuestionTest, WhoWaitsForACallThatAskedNothingIsWokenAtOnce) {
  RingRig ring;
  int woken = 0;
  ring.planning.Questions().WhenOneEnds("call:never", [&woken] { ++woken; });
  EXPECT_EQ(woken, 1);
}

TEST(OwnersQuestionTest, AnAnswerAfterItsTimeDecidesNothing) {
  RingRig ring;
  ring.Ring();
  const std::string planned = ring.plan->peer_id;
  ring.Run(5'000);
  EXPECT_EQ(ring.planning.Questions().Of("call:1", planned), LiveHopAnswer::Failed);
  ring.Answer(planned);
  EXPECT_EQ(ring.planning.Questions().Of("call:1", planned), LiveHopAnswer::Failed);
}

TEST(OwnersQuestionTest, WhatCannotBeAnsweredIsNotAskedAndNoPickWaitsForIt) {
  RingRig ring;
  ring.rig.deps.effective_seeds = nullptr;
  ring.nodes = FiveNodes();
  ring.planning.SetOutbox({}); // nobody hears the answers
  ring.Ring();
  EXPECT_TRUE(ring.Asked().empty());
  ring.Pick();
  EXPECT_EQ(ring.Tried(), Names{"own1"});
}

TEST(OwnersQuestionTest, TheCallsKeptAreBoundedTheOldestGoes) {
  RingRig ring;
  for (const char* call : {"call:9", "call:5", "call:7", "call:6"}) {
    ring.planning.Questions().Ask(call, {{kPeers[0], ""}});
  }
  ring.planning.Questions().Ask("call:1", {{kPeers[0], ""}});
  EXPECT_EQ(ring.planning.Questions().Of("call:9", kPeers[0]), LiveHopAnswer::NotAsked);
  for (const char* call : {"call:5", "call:7", "call:6", "call:1"}) {
    EXPECT_EQ(ring.planning.Questions().Of(call, kPeers[0]), LiveHopAnswer::Open) << call;
  }
}

// V050 at the third join, with the owner's questions and nodes: its own failure refuses nobody, and one of its nodes
// can be the group's relay when the planned one is out of someone's reach.
TEST(OwnNodesJoinTest, TheOwnersNodesAreAmongTheAlternativesAndItsOwnFailureRefusesNobody) {
  using Action = LiveHopPlanning::JoinOutcome::Action;
  RingRig ring;
  ring.nodes = FiveNodes();
  ring.Ring();
  const std::string planned = ring.plan->peer_id;
  const std::string second = planned == kPeers[0] ? kPeers[1] : kPeers[0];
  ring.Answer(planned, false);
  auto outcome = ring.planning.ResolveAtJoin("call:1", "account:C", ring.invitees);
  EXPECT_EQ(outcome.action, Action::Proceed);
  EXPECT_FALSE(outcome.adjusted_plan) << "nobody else refused it: the pick tries it last";

  ring.planning.Forget("call:1");
  ring.Ring();
  ring.Answer("own1", false);
  LiveHopReport report;
  report.planned_hop_ok = false;
  report.unreachable_hops = {planned, second};
  ring.planning.NoteAcceptReport("call:1", "account:C", report);
  outcome = ring.planning.ResolveAtJoin("call:1", "account:C", ring.invitees);
  EXPECT_EQ(outcome.action, Action::Proceed);
  ASSERT_TRUE(outcome.adjusted_plan);
  EXPECT_EQ(outcome.adjusted_plan->peer_id, "own2") << "own1 did not answer us: it is the last of them";
}

// V071 § 3: the call is planned on a node of the owner's that a guest cannot use.
TEST(OwnNodesJoinTest, AGuestWhoCannotUseTheOwnersNodeMovesTheCallOnlyToAKnownRelay) {
  using Action = LiveHopPlanning::JoinOutcome::Action;
  const std::string device = kPeers[2]; // a contact's, which nobody has reached
  RingRig ring;
  ring.rig.deps.effective_seeds = nullptr;
  ring.rig.deps.list_media_relay_peers = [device] { return Names{device}; };
  ring.nodes = {OwnNodesRig::Node("own1", {"203.0.113.41"}), OwnNodesRig::Node("own2", {"203.0.113.42"})};
  ring.Ring();
  ASSERT_EQ(ring.plan->peer_id, "own1");
  LiveHopReport cannot;
  cannot.planned_hop_ok = false;
  cannot.unreachable_hops = {"own1"};
  LiveHopReport can;
  can.planned_hop_ok = true;
  can.reachable_hops = {"own1"};
  ring.planning.NoteAcceptReport("call:1", "account:B", can);
  ring.planning.NoteAcceptReport("call:1", "account:C", cannot);
  auto outcome = ring.planning.ResolveAtJoin("call:1", "account:C", ring.invitees);
  EXPECT_EQ(outcome.action, Action::RefuseJoiner) << "neither the other node nor a device nobody has reached";
  EXPECT_TRUE(outcome.joiner_cannot_use_own_node);

  ring.planning.NoteAcceptReport("call:1", "account:B", cannot);
  ring.planning.NoteAcceptReport("call:1", "account:C", can);
  outcome = ring.planning.ResolveAtJoin("call:1", "account:C", ring.invitees);
  EXPECT_EQ(outcome.action, Action::Proceed);
  EXPECT_FALSE(outcome.adjusted_plan) << "it is not the joiner who cannot: B is refused at its attach";

  ring.planning.Forget("call:1");
  ring.Ring();
  ring.planning.NoteAcceptReport("call:1", "account:B", cannot);
  can.reachable_hops = {"own1", device};
  ring.planning.NoteAcceptReport("call:1", "account:C", can);
  outcome = ring.planning.ResolveAtJoin("call:1", "account:C", ring.invitees);
  ASSERT_TRUE(outcome.adjusted_plan) << "a participant has reached it";
  EXPECT_EQ(outcome.adjusted_plan->peer_id, device);

  RingRig seeded; // with a durable relay, unknown to the guest
  seeded.on_lan = {"account:B", "account:C"};
  seeded.remotes = {{"account:B", {"/ip4/10.1.0.4/udp/4001/adp/2/p2p/b"}},
                    {"account:C", {"/ip4/10.1.0.5/udp/4001/adp/2/p2p/c"}}};
  seeded.nodes = ring.nodes;
  seeded.Ring();
  ASSERT_EQ(seeded.plan->peer_id, "own1");
  seeded.planning.NoteAcceptReport("call:1", "account:C", cannot);
  outcome = seeded.planning.ResolveAtJoin("call:1", "account:C", seeded.invitees);
  ASSERT_TRUE(outcome.adjusted_plan);
  EXPECT_TRUE(outcome.adjusted_plan->peer_id == kPeers[0] || outcome.adjusted_plan->peer_id == kPeers[1]);
}

TEST(OwnNodesJoinTest, AGuestWhoFailedOnTheOwnersNodeMovesTheGroupOnlyToAKnownRelay) {
  const std::string device = kPeers[2];
  RingRig ring;
  ring.rig.deps.list_media_relay_peers = [device] { return Names{device}; };
  ring.nodes = {OwnNodesRig::Node("own1", {"203.0.113.41"})};
  const auto usable = [&](const std::string& failed_hop) {
    return ring.planning.UsableForMove(
        "call:1", "account:C", {"account:B"}, {device, kPeers[0]}, [](const std::string&) { return false; },
        failed_hop);
  };
  EXPECT_EQ(usable("own1"), Names{kPeers[0]});
  EXPECT_EQ(usable(kPeers[1]), (Names{device, kPeers[0]})) << "off any other relay, as ever";
  LiveHopReport report;
  report.reachable_hops = {device};
  ring.planning.NoteAcceptReport("call:1", "account:B", report);
  EXPECT_EQ(usable("own1"), (Names{device, kPeers[0]}));
}

// The invitee asks such a relay at that address, so its accept says what it found.
TEST(LiveHopPlanningTest, APrivatePlannedHopSetOnThisDeviceIsAskedWhereItWasSet) {
  Rig rig({});
  live_testing::FakeMediaRelayClient relay;
  rig.deps.relay = &relay;
  rig.deps.local_advertise_multiaddrs = {"/ip4/10.1.0.3/udp/4001/adp/2/p2p/" + relay.local_peer_id};
  const std::string set = "/ip4/10.1.0.10/udp/4001/adp/2/p2p/" + kPeers[0];
  rig.deps.own_relays = [&] { return std::vector<std::string>{set}; };
  rig.dial.dialable = {kPeers[0]};
  const LivePlannedHop planned{kPeers[0], "/ip4/10.1.0.77/udp/4001/adp/2/p2p/" + kPeers[0]};
  LiveHopPlanning planning([&](const LiveSessionId&) { return planned; }, rig.ranking);
  planning.SetMediaRelayDeps(&rig.deps);
  planning.ProbeInvite("call:1", "acct:inviter", /*inside_audience=*/true);
  EXPECT_EQ(relay.quote_calls, 1);
  EXPECT_EQ(rig.dial.registered, std::vector<std::string>{kPeers[0] + " " + set});
  EXPECT_EQ(planning.ReportForAccept("call:1").planned_hop_ok, std::nullopt) << "asked, no answer yet";
}

// An address is this device's own when something here has it for that relay, however it is written; else it is the word
// of whoever stated it.
TEST(LiveHopRankingTest, AnAddressIsOursWhenThisDeviceHasItForTheRelay) {
  Rig rig({});
  const std::string& relay = kPeers[0];
  const auto at = [&](const std::string& host, const std::string& peer = kPeers[0]) {
    return host + "/udp/4001/adp/2/p2p/" + peer;
  };
  const std::string six = at("/ip6/2001:db8::9");
  const std::string six_in_full = at("/ip6/2001:0db8:0:0:0:0:0:0009");
  rig.dial.no_address = {relay};
  EXPECT_FALSE(rig.ranking.HoldsAddress(relay, six));
  const auto holds = [&] {
    return std::vector<bool>{rig.ranking.HoldsAddress(relay, six), rig.ranking.HoldsAddress(relay, six_in_full),
                             rig.ranking.HoldsAddress(relay, at("/ip6/2001:db8::a")),
                             rig.ranking.HoldsAddress(kPeers[1], six)};
  };
  const std::vector<bool> itself_in_any_spelling = {true, true, false, false};

  rig.dial.no_address.clear();
  rig.dial.address[relay] = six;
  EXPECT_EQ(holds(), itself_in_any_spelling) << "the dial book";
  rig.dial.no_address = {relay, kPeers[1]};

  mesh::MeshDirectoryNode node;
  node.peer_id = relay;
  node.multiaddrs = {at("/ip4/203.0.113.7"), six};
  rig.deps.list_directory_nodes = [&] { return std::vector<mesh::MeshDirectoryNode>{node}; };
  EXPECT_EQ(holds(), itself_in_any_spelling) << "a listing, at any of its addresses";
  rig.deps.list_directory_nodes = nullptr;
  rig.deps.list_dht_nodes = [&] { return std::vector<mesh::MeshDirectoryNode>{node}; };
  EXPECT_EQ(holds(), itself_in_any_spelling) << "the DHT's";
  rig.deps.list_dht_nodes = nullptr;

  rig.deps.effective_seeds = [&] {
    return std::vector<mesh::MeshSeed>{{relay, six, mesh::MeshSeedOrigin::Configured, true}};
  };
  EXPECT_EQ(holds(), itself_in_any_spelling) << "a seed";
  rig.deps.effective_seeds = nullptr;

  rig.deps.own_relays = [&] { return std::vector<std::string>{six}; };
  EXPECT_EQ(holds(), itself_in_any_spelling) << "a relay set here";
  rig.deps.own_relays = nullptr;

  LiveOwnNode own;
  own.peer_id = relay;
  own.multiaddrs = {six};
  rig.deps.own_nodes = [&] { return std::vector<LiveOwnNode>{own}; };
  EXPECT_EQ(holds(), itself_in_any_spelling) << "a node of theirs";

  own.multiaddrs = {at("/dns4/node.example")};
  EXPECT_TRUE(rig.ranking.HoldsAddress(relay, at("/dns4/node.example")));
  EXPECT_FALSE(rig.ranking.HoldsAddress(relay, at("/dns4/other.example")));
  EXPECT_FALSE(rig.ranking.HoldsAddress(relay, six));
  EXPECT_FALSE(rig.ranking.HoldsAddress(relay, ""));
}

// The planned hop's address is the inviter's word: booked behind, at most 8 at once for one inviter. Past that the hop is
// asked without it; another inviter's is booked, and a place is free again once its quote has ended.
TEST(LiveHopPlanningTest, AnInvitersStatedAddressesAreBookedEightAtATime) {
  Rig rig({});
  live_testing::FakeMediaRelayClient relay;
  relay.hold_quotes = true;
  rig.deps.relay = &relay;
  rig.dial.no_address = {kPeers[0], kPeers[1]};
  rig.dial.dialable = {kPeers[0], kPeers[1]};
  std::vector<std::function<void()>> quotes;
  LivePlannedHop planned;
  LiveHopPlanning planning([&](const LiveSessionId&) { return planned; }, rig.ranking);
  planning.SetMediaRelayDeps(&rig.deps);
  const auto ring = [&](const int n, const std::string& inviter) {
    planned = {kPeers[0], "/ip4/203.0.113." + std::to_string(n) + "/udp/4001/adp/2/p2p/" + kPeers[0]};
    planning.ProbeInvite("call:" + std::to_string(n), inviter, /*inside_audience=*/true);
    quotes.push_back(std::move(relay.held_quotes[kPeers[0]]));
    relay.held_quotes.clear();
  };
  for (int n = 1; n <= 9; ++n) {
    ring(n, "acct:b");
  }
  EXPECT_EQ(quotes.size(), 9u) << "each is asked";
  EXPECT_EQ(rig.dial.booked.size(), LiveHopPlanning::kStatedAddressesPerInviter);
  ring(10, "acct:c");
  ASSERT_EQ(rig.dial.booked.size(), LiveHopPlanning::kStatedAddressesPerInviter + 1);
  EXPECT_EQ(rig.dial.booked.back(), kPeers[0] + " /ip4/203.0.113.10/udp/4001/adp/2/p2p/" + kPeers[0]);

  quotes.erase(quotes.begin());
  ring(11, "acct:b");
  EXPECT_EQ(rig.dial.booked.size(), LiveHopPlanning::kStatedAddressesPerInviter + 2);
  EXPECT_TRUE(rig.dial.registered.empty());
}

// The eight places are for IP addresses: a hostname takes none, and is registered with all of them taken.
TEST(LiveHopPlanningTest, AHostnameAnInviterNamesIsRegistered) {
  Rig rig({});
  live_testing::FakeMediaRelayClient relay;
  relay.hold_quotes = true;
  rig.deps.relay = &relay;
  rig.dial.no_address = {kPeers[0]};
  rig.dial.dialable = {kPeers[0]};
  LivePlannedHop planned;
  LiveHopPlanning planning([&](const LiveSessionId&) { return planned; }, rig.ranking);
  planning.SetMediaRelayDeps(&rig.deps);
  std::vector<std::function<void()>> quotes;
  const auto ring = [&](const std::string& call, const std::string& host) {
    planned = {kPeers[0], host + "/udp/4001/adp/2/p2p/" + kPeers[0]};
    planning.ProbeInvite(call, "acct:b", /*inside_audience=*/true);
    quotes.push_back(std::move(relay.held_quotes[kPeers[0]]));
    relay.held_quotes.clear();
  };
  ring("call:name", "/dns4/node.example");
  for (int n = 1; n <= 8; ++n) {
    ring("call:" + std::to_string(n), "/ip4/203.0.113." + std::to_string(n));
  }
  EXPECT_EQ(rig.dial.booked.size(), LiveHopPlanning::kStatedAddressesPerInviter);
  ring("call:again", "/dns4/node.example");
  EXPECT_EQ(rig.dial.booked.size(), LiveHopPlanning::kStatedAddressesPerInviter);
  const std::string named = kPeers[0] + " /dns4/node.example/udp/4001/adp/2/p2p/" + kPeers[0];
  EXPECT_EQ(rig.dial.registered, (std::vector<std::string>{named, named}));
}

// An address this device has for the planned hop is its own word, whoever names it.
TEST(LiveHopPlanningTest, APlannedHopAtOurOwnAddressOfItIsRegistered) {
  Rig rig({kPeers[0]});
  live_testing::FakeMediaRelayClient relay;
  rig.deps.relay = &relay;
  const LivePlannedHop planned{kPeers[0], SeedAddr(kPeers[0])};
  LiveHopPlanning planning([&](const LiveSessionId&) { return planned; }, rig.ranking);
  planning.SetMediaRelayDeps(&rig.deps);
  planning.ProbeInvite("call:1", "acct:b", /*inside_audience=*/true);
  EXPECT_TRUE(rig.dial.booked.empty());
  EXPECT_EQ(rig.dial.registered, std::vector<std::string>{kPeers[0] + " " + SeedAddr(kPeers[0])});
}

// What this device asks while a caller outside the audience rings does not depend on what the invite names.
TEST(LiveHopPlanningTest, ACallerOutsideTheAudienceDoesNotChooseWhatWeAskWhileItRings) {
  const std::string stated = "/ip4/203.0.113.99/udp/4001/adp/2/p2p/";
  struct Rung {
    std::vector<std::string> registered;
    std::vector<std::string> booked;
    LiveHopReport report;
  };
  const auto expect_as = [](const Rung& rung, const Rung& other) {
    EXPECT_EQ(rung.registered, other.registered);
    EXPECT_EQ(rung.booked, other.booked);
    EXPECT_EQ(rung.report.planned_hop_ok, other.report.planned_hop_ok);
    EXPECT_EQ(rung.report.unreachable_hops, other.report.unreachable_hops);
    EXPECT_EQ(rung.report.reachable_hops, other.report.reachable_hops);
  };
  // Rings with `planned` at a device whose own relays are `ours`, each of them answering.
  const auto ring = [&](const std::vector<std::string>& ours, const LivePlannedHop& planned, const bool inside) {
    Rig rig(ours);
    live_testing::FakeMediaRelayClient relay;
    rig.deps.relay = &relay;
    rig.deps.local_advertise_multiaddrs = {"/ip4/10.1.0.3/udp/4001/adp/2/p2p/" + relay.local_peer_id};
    rig.dial.no_address = {kPeers.begin(), kPeers.end()};
    rig.dial.dialable = {kPeers.begin(), kPeers.end()};
    LiveHopPlanning planning([&](const LiveSessionId&) { return planned; }, rig.ranking);
    planning.SetMediaRelayDeps(&rig.deps);
    planning.ProbeInvite("call:1", "acct:b", inside);
    return Rung{rig.dial.registered, rig.dial.booked, planning.ReportForAccept("call:1")};
  };
  const auto at_ours = [](const std::string& peer) { return peer + " " + SeedAddr(peer); };

  // A relay this device does not know: nothing is asked of it, and our answer does not say so.
  const LivePlannedHop unknown{kPeers[2], stated + kPeers[2]};
  const Rung stranger = ring({kPeers[0], kPeers[1]}, unknown, /*inside=*/false);
  EXPECT_EQ(std::set<std::string>(stranger.registered.begin(), stranger.registered.end()),
            (std::set<std::string>{at_ours(kPeers[0]), at_ours(kPeers[1])}));
  EXPECT_TRUE(stranger.booked.empty());
  EXPECT_EQ(stranger.report.planned_hop_ok, std::nullopt);
  EXPECT_TRUE(stranger.report.unreachable_hops.empty());
  EXPECT_EQ(ring({kPeers[0], kPeers[1]}, unknown, /*inside=*/true).booked,
            std::vector<std::string>{kPeers[2] + " " + unknown.multiaddr})
      << "one inside it is asked about";

  // A hostname, and no address at all: the same.
  for (const std::string& named : {"/dns4/node.example/udp/4001/adp/2/p2p/" + kPeers[2], std::string()}) {
    expect_as(ring({kPeers[0], kPeers[1]}, {kPeers[2], named}, /*inside=*/false), stranger);
  }

  // One of ours: asked as one of ours, at our address of it, and the answer then has what it said.
  for (const std::string& named : {kPeers[0], kPeers[1]}) {
    const Rung known = ring({kPeers[0], kPeers[1]}, {named, stated + named}, /*inside=*/false);
    EXPECT_EQ(known.registered, stranger.registered);
    EXPECT_TRUE(known.booked.empty());
  }

  // A private address off our LAN: our answer says it is out of reach, from the address alone.
  const Rung off_lan =
      ring({kPeers[0], kPeers[1]}, {kPeers[2], "/ip4/192.168.7.10/udp/4001/adp/2/p2p/" + kPeers[2]}, false);
  EXPECT_EQ(off_lan.registered, stranger.registered);
  EXPECT_EQ(off_lan.report.planned_hop_ok, std::optional<bool>(false));
  const Rung ours_off_lan =
      ring({kPeers[0], kPeers[1]}, {kPeers[0], "/ip4/192.168.7.10/udp/4001/adp/2/p2p/" + kPeers[0]}, false);
  EXPECT_EQ(ours_off_lan.registered, stranger.registered);
  EXPECT_EQ(ours_off_lan.report.planned_hop_ok, std::nullopt) << "asked at our address of it, no answer yet";
}

// A relay of ours that is not among those asked anyway is not asked because such a caller names it.
TEST(LiveHopPlanningTest, NamingARelayOfOursDoesNotAddItToThoseAsked) {
  Rig rig(kPeers);
  live_testing::FakeMediaRelayClient relay;
  rig.deps.relay = &relay;
  rig.dial.dialable = {kPeers.begin(), kPeers.end()};
  const auto ranked = rig.ranking.Ranked();
  ASSERT_EQ(ranked.size(), 3u);
  const LivePlannedHop planned{ranked.back().peer_id, SeedAddr(ranked.back().peer_id)};
  LiveHopPlanning planning([&](const LiveSessionId&) { return planned; }, rig.ranking);
  planning.SetMediaRelayDeps(&rig.deps);

  planning.ProbeInvite("call:1", "acct:b", /*inside_audience=*/false);
  EXPECT_EQ(relay.quote_calls, 2);
  EXPECT_EQ(rig.dial.registered, (std::vector<std::string>{ranked[0].peer_id + " " + ranked[0].multiaddr,
                                                           ranked[1].peer_id + " " + ranked[1].multiaddr}));
  EXPECT_EQ(planning.ReportForAccept("call:1").planned_hop_ok, std::nullopt);

  planning.ProbeInvite("call:2", "acct:b", /*inside_audience=*/true);
  EXPECT_EQ(relay.quote_calls, 5) << "one inside it: the named one and two others";
}

/** A planner on its own: what members said of their relays, and where the group may move for one of them. */
struct MoveRig {
  Rig rig;
  LiveHopPlanning planning{[](const LiveSessionId&) { return std::optional<LivePlannedHop>{}; }, rig.ranking};
  std::string group_on = "X";

  std::vector<std::string> For(const std::string& guest, const std::vector<std::string>& others,
                               const std::vector<std::string>& hops = {"X", "Y", "Z"}) const {
    return planning.UsableForMove("call:1", guest, others, hops,
                                  [this](const std::string& hop) { return hop == group_on; });
  }
};

using HopList = std::vector<std::string>;

// A hop someone failed on is out for as long as they are in the call: each failure takes one away, so the moves end.
TEST(LiveHopPlanningTest, AFailedAttachRulesTheHopOutWhileTheMemberIsInTheCall) {
  MoveRig on;
  on.planning.NoteAttachFailed("call:1", "d", "X");
  EXPECT_EQ(on.For("d", {"b", "c"}), (HopList{"Y", "Z"})) << "not back to it for d itself";
  on.group_on = "Y";
  on.planning.NoteAttachFailed("call:1", "b", "Y");
  EXPECT_EQ(on.For("b", {"c", "d"}), HopList{"Z"}) << "nor to d's X";
  on.planning.NoteAttachFailed("call:1", "c", "Z");
  EXPECT_TRUE(on.For("b", {"c", "d"}).empty());
  EXPECT_EQ(on.For("b", {"c"}), HopList{"X"}) << "d left, or was refused: its word limits nobody";
  EXPECT_EQ(on.For("b", {}), (HopList{"X", "Z"})) << "alone with the owner";
  EXPECT_EQ(LiveHopPlanning([](const LiveSessionId&) { return std::optional<LivePlannedHop>{}; }, on.rig.ranking)
                .UsableForMove("call:1", "b", {"c", "d"}, {"X"}, [](const std::string&) { return false; }),
            HopList{"X"})
      << "nothing noted: unknown stays";

  on.planning.NoteAcceptReport("call:1", "d", {});
  EXPECT_TRUE(on.For("b", {"c", "d"}).empty()) << "d's accept again: no new stay";
  on.planning.NoteNewStay("call:1", "d");
  EXPECT_EQ(on.For("b", {"c", "d"}), HopList{"X"}) << "d left and came back: its earlier failure is forgotten";
  on.planning.Forget("call:1");
  EXPECT_EQ(on.For("b", {"c", "d"}), (HopList{"X", "Y", "Z"})) << "the call's media is over";
}

// A report about the hop the group has left comes late: the member is told where the group is, though someone else has
// failed there. No one moves for that.
TEST(LiveHopPlanningTest, TheHopTheGroupIsOnNeedsNoMove) {
  MoveRig on;
  on.group_on = "Y";
  on.planning.NoteAttachFailed("call:1", "d", "X");
  on.planning.NoteAttachFailed("call:1", "b", "Y");
  EXPECT_EQ(on.For("d", {"b", "c"}, {"Y"}), HopList{"Y"});
  on.planning.NoteAttachFailed("call:1", "d", "Y");
  EXPECT_TRUE(on.For("d", {"b", "c"}, {"Y"}).empty()) << "d failed there itself";
}

// A member names a relay that this device cannot take itself: the group would leave the relay it is on for nothing.
TEST(LiveHopPlanningTest, NoMoveToARelayTheOwnerCannotTake) {
  MoveRig on;
  on.rig.deps.reach_held_down = [](const std::string& peer) { return peer == "Y"; };
  on.planning.SetMediaRelayDeps(&on.rig.deps);
  EXPECT_EQ(on.For("d", {"b", "c"}), (HopList{"X", "Z"})) << "the mesh holds Y down";
  on.planning.NoteMissedByUs("call:1", "Z");
  EXPECT_EQ(on.For("d", {"b", "c"}), HopList{"X"}) << "a move of ours missed Z";
  EXPECT_EQ(on.For("b", {}), HopList{"X"}) << "for anyone who names it";
  on.group_on = "Y";
  EXPECT_EQ(on.For("d", {"b", "c"}), (HopList{"X", "Y"})) << "the group is on Y: no move";
  on.planning.NoteNewStay("call:1", "d");
  EXPECT_EQ(on.For("d", {"b", "c"}, {"Z"}), HopList{}) << "ours, whoever comes back";
  on.planning.Forget("call:1");
  EXPECT_EQ(on.For("d", {"b", "c"}, {"Z"}), HopList{"Z"}) << "the call's media is over";
  for (int i = 0; i < 16; ++i) {
    on.planning.NoteMissedByUs("call:1", "hop:" + std::to_string(i));
  }
  EXPECT_EQ(on.For("d", {"b", "c"}), HopList{"Y"}) << "too many missed: no more moves for a named relay";
}

TEST(LiveHopPlanningTest, AMemberThatNamesTooManyFailuresIsMovedForNoMore) {
  MoveRig on;
  for (int i = 0; i < 15; ++i) {
    on.planning.NoteAttachFailed("call:1", "d", "hop:" + std::to_string(i));
  }
  EXPECT_EQ(on.For("d", {"b"}), (HopList{"X", "Y", "Z"}));
  on.planning.NoteAttachFailed("call:1", "d", "hop:15");
  EXPECT_TRUE(on.For("d", {"b"}).empty());
}

} // namespace
} // namespace pp::live
