// The punch signals as a call's control: whose device the candidates are booked under, and whose answer counts.
#include "calls/hub/CallReachSignals.h"

#include "calls/CallControlCodec.h"
#include "calls/testing/FakeCallMessages.h"
#include "calls/testing/InMemoryCallStores.h"

#include <gtest/gtest.h>

#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include "calls/types/Names.h"

namespace pp::calls {
namespace {

using Addresses = std::vector<std::string>;

class FakeAccount final : public ILocalAccount {
public:
  Roe<std::string> GetAccountId() const override { return std::string("account:me"); }
  Roe<int64_t> InitiationFloor() const override { return int64_t{0}; }
};

/** A call with account:peer, whose device is 12D3KooWPeer; the network is a list of bursts. */
class CallReachSignalsTest : public ::testing::Test {
protected:
  void SetUp() override {
    delivery_.send_control = [this](const std::string& peer, const CallControl& control, bool) -> Roe<void> {
      sent_.emplace_back(peer, control);
      return {};
    };
    CallReachSignals::CallPorts call;
    call.active_call_id = [] { return std::optional<std::string>("call:1"); };
    call.pair_participant = [this](const std::string&) { return std::optional<std::string>(participant_); };
    call.is_participants_device = [](const std::string&, const std::string&, const std::string& peer_id) {
      return peer_id == "12D3KooWPeer";
    };
    call.local_peer_id = [] { return std::string("12D3KooWMe"); };
    call.register_listen = [this](const std::string& key, const Addresses& addrs) {
      registered_.emplace_back(key, addrs);
    };
    signals_.SetCallPorts(std::move(call));
    CallReachSignals::MeshPorts mesh;
    mesh.local_punch_addrs = [] { return Addresses{"/ip4/192.0.2.1/udp/4001"}; };
    mesh.punch_burst = [this](const Addresses& addrs, int, std::function<void(Roe<void>)> done) {
      bursts_.push_back(addrs);
      done({});
    };
    signals_.SetMeshPorts(std::move(mesh));
  }

  /** A punch that states 12D3KooWOther, and an address of that device beside the sender's own. */
  static std::string PunchStatingAnother(const std::string& epoch_id) {
    CallPunchDetail punch;
    punch.call_id = "call:1";
    punch.epoch_id = epoch_id;
    punch.peer_id = "12D3KooWOther";
    punch.addrs = {"/ip4/198.51.100.9/udp/1/p2p/12D3KooWOther", kOwn[0], kOwn[1]};
    return CallControlCodec::EncodePunch(punch).value();
  }
  static InboundCallControl From(const CallControlType type, const std::string& detail, const std::string& account) {
    return ControlFrom(type, detail, account, CallSenderDevice("12D3KooWPeer"));
  }
  /** Our offer to the pair's participant; its epoch. */
  std::string Offer(std::optional<bool>& done) {
    signals_.RequestSignalingPunch("12D3KooWPeer", {"/ip4/192.0.2.1/udp/4001"},
                                   [&done](Roe<void> r) { done = static_cast<bool>(r); });
    auto punch = CallControlCodec::DecodePunch(sent_.back().second.detail_json);
    return punch ? punch->epoch_id : std::string();
  }

  inline static const Addresses kOwn{"/ip4/198.51.100.7/udp/1/p2p/12D3KooWPeer", "/ip4/198.51.100.8/udp/1"};
  using Registered = std::vector<std::pair<std::string, Addresses>>;

  std::string participant_ = "account:peer";
  std::vector<std::pair<std::string, CallControl>> sent_;
  Registered registered_;
  std::vector<Addresses> bursts_;
  FakeCallLines lines_;
  FakeAccount account_;
  InMemoryCallSessionStore sessions_;
  CallDeliveryPorts delivery_;
  CallControlClient client_{lines_, account_, sessions_, delivery_};
  CallReachSignals signals_{client_};
};

TEST_F(CallReachSignalsTest, AnOffersCandidatesAreItsSendersDevicesAlone) {
  ASSERT_TRUE(signals_.HandleInboundPunchOffer(
      From(CallControlType::CallPunchOffer, PunchStatingAnother("e1"), "account:peer")));
  EXPECT_EQ(registered_, (Registered{{"12D3KooWPeer", kOwn}}));
  EXPECT_EQ(bursts_, (std::vector<Addresses>{kOwn})) << "the offer is taken: we burst at its own candidates";
  ASSERT_EQ(sent_.size(), 1u);
  EXPECT_EQ(sent_[0].second.type, CallControlType::CallPunchAnswer) << "and answered";
}

TEST_F(CallReachSignalsTest, AnAnswersCandidatesAreItsSendersDevicesAlone) {
  std::optional<bool> done;
  const std::string epoch = Offer(done);
  ASSERT_TRUE(signals_.HandleInboundPunchAnswer(
      From(CallControlType::CallPunchAnswer, PunchStatingAnother(epoch), "account:peer")));
  EXPECT_EQ(registered_, (Registered{{"12D3KooWPeer", kOwn}}));
  EXPECT_EQ(bursts_, (std::vector<Addresses>{kOwn}));
  EXPECT_EQ(done, std::optional<bool>(true)) << "the answer is taken: the punch ends with its burst";
}

// With no offer gone out there is nothing to answer, whoever the answer says it is from.
TEST_F(CallReachSignalsTest, AnAnswerIsRefusedWhileNoOfferHasGoneOut) {
  for (const std::string from : {"account:peer", ""}) {
    EXPECT_FALSE(signals_.HandleInboundPunchAnswer(
        From(CallControlType::CallPunchAnswer, PunchStatingAnother("an-epoch"), from)))
        << "from='" << from << "'";
  }
  EXPECT_TRUE(registered_.empty());
  EXPECT_TRUE(bursts_.empty());
}

// The epoch alone does not make an answer ours: it comes from the participant the offer went to.
TEST_F(CallReachSignalsTest, OnlyTheOneTheOfferWentToAnswersIt) {
  std::optional<bool> done;
  const std::string epoch = Offer(done);
  ASSERT_EQ(sent_.back().first, "account:peer");
  participant_ = "account:carol"; // whoever the pair is with by now
  EXPECT_TRUE(signals_.HandleInboundPunchAnswer(
      From(CallControlType::CallPunchAnswer, PunchStatingAnother(epoch), "account:carol")));
  EXPECT_TRUE(registered_.empty());
  EXPECT_TRUE(bursts_.empty());
  EXPECT_FALSE(done.has_value()) << "the punch waits on";

  EXPECT_TRUE(signals_.HandleInboundPunchAnswer(
      From(CallControlType::CallPunchAnswer, PunchStatingAnother("another-epoch"), "account:peer")));
  EXPECT_TRUE(bursts_.empty());

  ASSERT_TRUE(signals_.HandleInboundPunchAnswer(
      From(CallControlType::CallPunchAnswer, PunchStatingAnother(epoch), "account:peer")));
  EXPECT_EQ(bursts_, (std::vector<Addresses>{kOwn}));
  EXPECT_EQ(done, std::optional<bool>(true));
}

} // namespace
} // namespace pp::calls
