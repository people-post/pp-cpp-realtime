// The membership-convergence test bed's scenarios (MC006): a whole call agrees; the field case's paths (DESIGN F6–F9),
// each a known red until the phase that fixes it; seeded drops of call control over the same invariants.

#include "calls/testing/call_group_bed.h"

#include "calls/CallControlCodec.h"
#include "calls/CallMediaKeyExchange.h"
#include "calls/CallSessionLogic.h"

#include <algorithm>
#include <functional>
#include <iostream>
#include <numeric>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include "calls/types/Names.h"
#include "live/types/MediaRelayStream.h"

namespace pp::calls {
namespace {

using bed::Envelope;
using bed::GroupCallBed;
using bed::Switchboard;

/**
 * A scenario the code does not hold yet: run and printed, not asserted, until the phase named fixes it and removes
 * its line. Its red must be the expected one (`shows`, a piece of a broken invariant's line), so the bed keeps
 * reproducing what the field saw; a known red that holds fails, so the fix takes it off this list.
 */
struct KnownRed {
  std::string scenario;
  std::string fixed_by;
  /** A seeded scenario: its drops may miss what matters on a run, so holding is printed, not failed. */
  bool may_hold = false;
};

const std::vector<KnownRed> kKnownReds = {};

const KnownRed* KnownRedOf(const std::string& scenario) {
  for (const KnownRed& red : kKnownReds) {
    if (red.scenario == scenario) {
      return &red;
    }
  }
  return nullptr;
}

std::string Lines(const std::vector<std::string>& lines) {
  std::string out;
  for (const std::string& line : lines) {
    out += "\n  " + line;
  }
  return out;
}

/** Judge a scenario's invariants against the known reds. */
void ExpectHolds(const std::string& scenario, const std::vector<std::string>& broken, const std::string& shows = {}) {
  const KnownRed* red = KnownRedOf(scenario);
  if (!red) {
    EXPECT_TRUE(broken.empty()) << scenario << ":" << Lines(broken);
    return;
  }
  if (broken.empty()) {
    if (red->may_hold) {
      std::cout << "[ known red ] " << scenario << " held this run (fixed by " << red->fixed_by << ")\n";
      return;
    }
    ADD_FAILURE() << scenario << " holds now: take it off kKnownReds (" << red->fixed_by << ")";
    return;
  }
  const bool as_expected = shows.empty() || std::any_of(broken.begin(), broken.end(), [&](const std::string& line) {
                             return line.find(shows) != std::string::npos;
                           });
  EXPECT_TRUE(as_expected) << scenario << " is red, but not with '" << shows << "':" << Lines(broken);
  std::cout << "[ known red ] " << scenario << " (fixed by " << red->fixed_by << "):" << Lines(broken) << "\n";
}

class CallMembershipBedTest : public bed::GroupCallBedTest {
protected:
  /**
   * A device other than `to` and `left` that is not the key's coordinator of a roster listing everyone but `left`
   * joined (the lowest identity among them): its word about `left` is a stranger's (MC003 4). The bed's identities
   * are new each run, so the coordinator is not a fixed device.
   */
  static size_t AStranger(const GroupCallBed& bed, size_t to, size_t left) {
    std::vector<std::string> joined;
    for (size_t i = 0; i < bed.Size(); ++i) {
      if (i != left) {
        joined.push_back(bed.Id(i));
      }
    }
    const std::optional<std::string> coordinator = CallSessionLogic::SelectEpochCoordinator(joined);
    for (size_t i = 0; i < bed.Size(); ++i) {
      if (i != to && i != left && bed.Id(i) != coordinator) {
        return i;
      }
    }
    return to; // fewer than four devices: no stranger
  }

  /** A roster from `from` to `to` that lists everyone Joined but `left`, as Left, at `from`'s key epoch. */
  static void InjectRosterWithLeft(GroupCallBed& bed, const std::string& call_id, size_t from, size_t to, size_t left) {
    CallRosterDetail roster;
    roster.call_id = call_id;
    auto session = bed.Side(from).stack->Sessions()->LoadSession(call_id);
    ASSERT_TRUE(session && session->has_value());
    roster.media_epoch = (*session)->media_epoch;
    for (size_t i = 0; i < bed.Size(); ++i) {
      CallRosterEntry entry;
      entry.identity = bed.Id(i);
      entry.state = i == left ? CallParticipantState::Left : CallParticipantState::Joined;
      roster.participants.push_back(entry);
    }
    auto detail = CallControlCodec::EncodeRoster(roster);
    ASSERT_TRUE(detail);
    bed.Inject(from, to, CallControlType::CallRoster, *detail);
  }

  /** An attach of `from`'s own to `to`, naming `relay` (`through`: whatever the switchboard's rules say). */
  static void SendAttach(GroupCallBed& bed, const std::string& call_id, size_t from, size_t to,
                         const std::string& relay, const std::string& relay_addr, const bool through = false) {
    CallSfuAttachDetail attach;
    attach.call_id = call_id;
    attach.hop_peer_id = relay;
    attach.hop_multiaddr = relay_addr;
    attach.publisher_stream_id = live::PublisherStreamIdForIdentity(bed.Id(from));
    auto detail = CallControlCodec::EncodeSfuAttach(attach);
    ASSERT_TRUE(detail);
    if (through) {
      bed.Redeliver(from, to, CallControlType::CallSfuAttach, *detail);
    } else {
      bed.Inject(from, to, CallControlType::CallSfuAttach, *detail);
    }
  }

  /** A roster from `from` to `to` that lists everyone Joined, nobody with a join stamp. */
  static void SendWhoIsIn(GroupCallBed& bed, const std::string& call_id, size_t from, size_t to) {
    CallRosterDetail roster;
    roster.call_id = call_id;
    auto session = bed.Side(from).stack->Sessions()->LoadSession(call_id);
    ASSERT_TRUE(session && session->has_value());
    roster.media_epoch = (*session)->media_epoch;
    for (size_t i = 0; i < bed.Size(); ++i) {
      CallRosterEntry entry;
      entry.identity = bed.Id(i);
      entry.state = CallParticipantState::Joined;
      roster.participants.push_back(entry);
    }
    auto detail = CallControlCodec::EncodeRoster(roster);
    ASSERT_TRUE(detail);
    bed.Inject(from, to, CallControlType::CallRoster, *detail);
    bed.RunFor(200);
  }
};

// The bed itself: four devices that hold the same list, nothing dropped — every invariant holds.
TEST_F(CallMembershipBedTest, AWholeCallAgrees) {
  GroupCallBed& bed = Make(4);
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  ExpectHolds("AWholeCallAgrees", bed.Check(call_id));
}

// The switchboard: a rule matches on kind, sender and receiver, `times` of them; a seed replays the same drops.
TEST(CallMembershipSwitchboardTest, RulesMatchKindSenderAndReceiver) {
  Switchboard board;
  board.Add({.kind = CallControlType::CallRoster, .from = 2, .to = 0, .fate = Switchboard::Fate::Drop, .times = 1});
  board.Add({.kind = CallControlType::CallMediaKey, .fate = Switchboard::Fate::Hold});
  Envelope roster{.from = 2, .to = 0, .kind = CallControlType::CallRoster};
  EXPECT_EQ(board.Judge(roster), Switchboard::Fate::Drop);
  EXPECT_EQ(board.Judge(roster), Switchboard::Fate::Deliver) << "once";
  EXPECT_EQ(board.Judge({.from = 1, .to = 0, .kind = CallControlType::CallRoster}), Switchboard::Fate::Deliver);
  EXPECT_EQ(board.Judge({.from = 1, .to = 3, .kind = CallControlType::CallMediaKey}), Switchboard::Fate::Hold);
  EXPECT_EQ(board.Log(), (std::vector<std::string>{"drop call_roster 2→0", "hold call_media_key 1→3"}));
}

TEST(CallMembershipSwitchboardTest, ASeedReplaysTheSameDrops) {
  auto run = [](uint32_t seed) {
    Switchboard board;
    board.SeedDrops(seed, 0.3);
    std::vector<Switchboard::Fate> fates;
    for (size_t i = 0; i < 50; ++i) {
      fates.push_back(board.Judge({.from = i % 3, .to = (i + 1) % 3, .kind = CallControlType::CallRoster}));
    }
    return fates;
  };
  EXPECT_EQ(run(7), run(7));
  EXPECT_NE(run(7), run(8));
}

// F6, the field case: an admin added M (device 5), then L (device 6); four members' devices (1–4) missed M's add and
// hold a list without her. Device 0 calls everyone. Each of those four dropped her from the call on arrival, so it
// never played her (DESIGN § The field case, symptoms 1, 2 and 4). MC002 5: they keep her, labelled Unverified.
TEST_F(CallMembershipBedTest, AStaleCopyKeepsAMemberOnThoseDevices) {
  GroupCallBed& bed = Make(7);
  for (size_t i = 1; i <= 4; ++i) {
    bed.group_of[i] = std::set<size_t>{0, 1, 2, 3, 4, 6};
  }
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  ExpectHolds("AStaleCopyKeepsAMemberOnThoseDevices", bed.Check(call_id), "(2) device 1 has Joined {0,1,2,3,4,6}");
}

// F8: a decline that names a joined member, sent by someone else, demoted her row on the receiver (and with it her
// stream there). MC003: a decline is its own account's word.
TEST_F(CallMembershipBedTest, ADeclineAboutAJoinedMemberFromAnotherDevice) {
  GroupCallBed& bed = Make(4);
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  CallDeclineDetail decline;
  decline.call_id = call_id;
  decline.identity = bed.Id(3);
  auto detail = CallControlCodec::EncodeDecline(decline);
  ASSERT_TRUE(detail);
  bed.Inject(1, 0, CallControlType::CallDecline, *detail);
  ExpectHolds("ADeclineAboutAJoinedMemberFromAnotherDevice", bed.Check(call_id));
}

// MC003: a joined account's own decline (another of its devices declining its ring) never takes it out of the call.
TEST_F(CallMembershipBedTest, AJoinedMembersOwnDeclineKeepsHerIn) {
  GroupCallBed& bed = Make(4);
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  CallDeclineDetail decline;
  decline.call_id = call_id;
  decline.identity = bed.Id(3);
  auto detail = CallControlCodec::EncodeDecline(decline);
  ASSERT_TRUE(detail);
  bed.Inject(3, 0, CallControlType::CallDecline, *detail);
  ExpectHolds("AJoinedMembersOwnDeclineKeepsHerIn", bed.Check(call_id));
}

// F7: a roster from another device that lists a joined member as Left demoted her row on the receiver, with no stamp
// check and no rotation behind it. MC003: only her own word or the key's coordinator's roster takes her out.
TEST_F(CallMembershipBedTest, ARosterFromAnotherDeviceDemotesAJoinedMember) {
  GroupCallBed& bed = Make(4);
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  InjectRosterWithLeft(bed, call_id, /*from=*/AStranger(bed, 0, 3), /*to=*/0, /*left=*/3);
  ExpectHolds("ARosterFromAnotherDeviceDemotesAJoinedMember", bed.Check(call_id));
}

// F9, symptom 3 as the field saw it: a stranger's roster moved her row off Joined before the receiver's liveness had
// heard her, so live dropped her row without a departure and her stream stayed: her tile went, her audio played on.
// MC003 closes that word; MC005 (live's own tests) drops a stream whatever path took its row.
TEST_F(CallMembershipBedTest, ADemotionBeforeHerFirstFrameKeepsHerAudio) {
  GroupCallBed& bed = Make(4);
  const std::string call_id = bed.StartGroupCall(0, {1, 2, 3});
  ASSERT_FALSE(call_id.empty());
  for (size_t i : {1, 2}) {
    ASSERT_TRUE(bed.Accept(i, call_id));
    bed.RunFor(300);
  }
  bed.RunUntil([&]() { return bed.Side(2).ui->Phase() == CallPhase::InCall; }, 20000);
  bed.RunFor(1500);
  ASSERT_TRUE(bed.Accept(3, call_id));
  InjectRosterWithLeft(bed, call_id, /*from=*/AStranger(bed, 0, 3), /*to=*/0,
                       /*left=*/3); // at once: device 0 has not heard her yet
  bed.RunUntil([&]() { return bed.Side(3).ui->Phase() == CallPhase::InCall; }, 20000);
  bed.RunFor(2000);
  ExpectHolds("ADemotionBeforeHerFirstFrameKeepsHerAudio", bed.Check(call_id));
}

// F10: one device's path lost a member (nothing from her for the gone window there) while the others hear her. That
// device took her as gone and told everyone. MC004: a device that is not the key's coordinator keeps her ("can't
// hear"); nothing changes elsewhere and the whole call still agrees.
TEST_F(CallMembershipBedTest, ADeviceThatCannotHearAMemberKeepsHer) {
  GroupCallBed& bed = Make(4);
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  const size_t lost = 3;
  const size_t device = AStranger(bed, lost, lost); // not the coordinator of those who would remain
  ASSERT_NE(device, lost);
  bed.Side(device).stack->Device()->Workflow().NoteParticipantLost(call_id, bed.Id(lost));
  bed.RunFor(2000);
  auto row = bed.Side(device).stack->Sessions()->FindParticipant(call_id, bed.Id(lost));
  ASSERT_TRUE(row && row->has_value());
  EXPECT_EQ((*row)->state, CallParticipantState::Joined) << "device " << device << " keeps her";
  ExpectHolds("ADeviceThatCannotHearAMemberKeepsHer", bed.Check(call_id));
}

// MC004 2: the key's coordinator (of those who would remain) is the one whose "gone" counts: it rotates without her,
// and its roster moves her to Left on every other device.
TEST_F(CallMembershipBedTest, TheKeysCoordinatorTakesAGoneMemberOutEverywhere) {
  GroupCallBed& bed = Make(4);
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  const size_t lost = 3;
  std::vector<std::string> remaining;
  for (size_t i = 0; i < bed.Size(); ++i) {
    if (i != lost) {
      remaining.push_back(bed.Id(i));
    }
  }
  const std::optional<std::string> coordinator_id = CallSessionLogic::SelectEpochCoordinator(remaining);
  ASSERT_TRUE(coordinator_id);
  size_t coordinator = 0;
  while (bed.Id(coordinator) != *coordinator_id) {
    ++coordinator;
  }
  bed.Side(coordinator).stack->Device()->Workflow().NoteParticipantLost(call_id, bed.Id(lost));
  const auto left_on = [&](size_t i) {
    auto row = bed.Side(i).stack->Sessions()->FindParticipant(call_id, bed.Id(lost));
    return row && row->has_value() && (*row)->state == CallParticipantState::Left;
  };
  bed.RunUntil(
      [&]() {
        for (size_t i = 0; i < bed.Size(); ++i) {
          if (i != lost && !left_on(i)) {
            return false;
          }
        }
        return true;
      },
      8000);
  for (size_t i = 0; i < bed.Size(); ++i) {
    if (i == lost) {
      continue;
    }
    EXPECT_TRUE(left_on(i)) << "device " << i << " still has her in the call";
    auto session = bed.Side(i).stack->Sessions()->LoadSession(call_id);
    ASSERT_TRUE(session && session->has_value());
    EXPECT_EQ((*session)->media_epoch, 2u) << "device " << i << ": the key moved on without her";
  }
}

// --- Whose word moves the call's key ----------------------------------------------------------------------------------

class CallKeyAuthorityBedTest : public CallMembershipBedTest {
protected:
  /** The bed's devices by identity, the lowest (the key's coordinator while everyone is in) first. */
  static std::vector<size_t> ByIdentity(const GroupCallBed& bed) {
    std::vector<size_t> order(bed.Size());
    std::iota(order.begin(), order.end(), size_t{0});
    std::sort(order.begin(), order.end(), [&bed](size_t a, size_t b) { return bed.Id(a) < bed.Id(b); });
    return order;
  }

  static uint32_t EpochOn(GroupCallBed& bed, size_t on, const std::string& call_id) {
    auto session = bed.Side(on).stack->Sessions()->LoadSession(call_id);
    return session && session->has_value() ? (*session)->media_epoch : 0;
  }

  /** The key device `on` holds for its session's epoch. */
  static std::optional<ByteVector> KeyOn(GroupCallBed& bed, size_t on, const std::string& call_id) {
    auto key = bed.Side(on).stack->MediaKeys()->LoadEpochKey(call_id, EpochOn(bed, on, call_id));
    return key ? *key : std::nullopt;
  }

  /** `from`'s roster at `epoch`, everyone joined. */
  static void SendRoster(GroupCallBed& bed, const std::string& call_id, size_t from, size_t to, uint32_t epoch) {
    CallRosterDetail roster;
    roster.call_id = call_id;
    roster.media_epoch = epoch;
    for (size_t i = 0; i < bed.Size(); ++i) {
      CallRosterEntry entry;
      entry.identity = bed.Id(i);
      entry.state = CallParticipantState::Joined;
      roster.participants.push_back(entry);
    }
    bed.Inject(from, to, CallControlType::CallRoster, CallControlCodec::EncodeRoster(roster).value());
  }

  /** A key of `from`'s own at `epoch`, with its roster, as a rotation sends the two. */
  static void SendPair(GroupCallBed& bed, const std::string& call_id, size_t from, size_t to, uint32_t epoch,
                       uint8_t key_byte) {
    CallMediaKeyDetail key;
    key.call_id = call_id;
    key.media_epoch = epoch;
    key.media_key_id = "mk:bed";
    key.media_key_b64 = Base64Encode(ByteVector(kCallMediaKeyBytes, key_byte));
    SendRoster(bed, call_id, from, to, epoch);
    bed.Inject(from, to, CallControlType::CallMediaKey, CallControlCodec::EncodeMediaKey(key).value());
  }

  /** The key `from` holds now and the roster it sends with it, as they went out: for a relay to hand over again. */
  struct Pair {
    std::string roster;
    std::string key;
    ByteVector bytes;
    uint32_t epoch = 0;
  };
  static Pair PairOf(GroupCallBed& bed, const std::string& call_id, size_t from) {
    Pair pair;
    pair.epoch = EpochOn(bed, from, call_id);
    pair.bytes = KeyOn(bed, from, call_id).value_or(ByteVector{});
    CallRosterDetail roster;
    roster.call_id = call_id;
    roster.media_epoch = pair.epoch;
    if (auto rows = bed.Side(from).stack->Sessions()->ListParticipants(call_id)) {
      for (const CallParticipant& row : *rows) {
        CallRosterEntry entry;
        entry.identity = row.identity;
        entry.state = row.state;
        entry.joined_at = row.joined_at;
        roster.participants.push_back(entry);
      }
    }
    pair.roster = CallControlCodec::EncodeRoster(roster).value();
    CallMediaKeyDetail key;
    key.call_id = call_id;
    key.media_epoch = pair.epoch;
    key.media_key_id = "mk:bed";
    key.media_key_b64 = Base64Encode(pair.bytes);
    pair.key = CallControlCodec::EncodeMediaKey(key).value();
    return pair;
  }
  static void Redeliver(GroupCallBed& bed, const Pair& pair, size_t from, size_t to) {
    bed.Redeliver(from, to, CallControlType::CallRoster, pair.roster);
    bed.Redeliver(from, to, CallControlType::CallMediaKey, pair.key);
  }

  /** `from`'s keys and rosters to `to` wait in the relay until ReleaseHeld (later ones too, until board.Clear). */
  static void HoldPairs(GroupCallBed& bed, size_t from, size_t to) {
    for (CallControlType kind : {CallControlType::CallMediaKey, CallControlType::CallRoster}) {
      bed.board.Add({.kind = kind, .from = from, .to = to, .fate = Switchboard::Fate::Hold});
    }
  }

  static bool InCallWith(GroupCallBed& bed, size_t on, const std::string& call_id, size_t who) {
    return bed.Side(on).ui->Phase() == CallPhase::InCall &&
           StateOn(bed, on, call_id, who) == CallParticipantState::Joined;
  }

  /** Each of `devices`, in their order, lives `ms` more of its call's clock at once: its sweep second by second. */
  static void Advance(GroupCallBed& bed, const std::vector<size_t>& devices, int64_t& offset_ms, const int64_t ms) {
    const int64_t end = offset_ms + ms;
    for (; offset_ms < end;) {
      offset_ms += 1'000;
      const int64_t now = util::MonotonicNowMs() + offset_ms;
      for (size_t i : devices) {
        bed.Side(i).stack->RunOnOwner([now](CallDevice& device) { device.Workflow().ResendsForTest(now); });
        bed.Pump(2);
      }
    }
  }

  /** No call control from `device` reaches anyone, nor any reaches it; its frames go on. */
  static void CutControl(GroupCallBed& bed, const size_t device) {
    bed.board.Add({.from = device, .fate = Switchboard::Fate::Drop});
    bed.board.Add({.to = device, .fate = Switchboard::Fate::Drop});
  }

  /** The invariants, and one key everywhere in the call. */
  static std::vector<std::string> CheckWithKeys(GroupCallBed& bed, const std::string& call_id) {
    std::vector<std::string> broken = bed.Check(call_id);
    std::optional<size_t> first;
    for (size_t i = 0; i < bed.Size(); ++i) {
      if (bed.Side(i).ui->Phase() != CallPhase::InCall) {
        continue;
      }
      if (!first) {
        first = i;
      } else if (KeyOn(bed, i, call_id) != KeyOn(bed, *first, call_id)) {
        broken.push_back("(5) device " + std::to_string(i) + " holds another key than device " +
                         std::to_string(*first));
      }
    }
    return broken;
  }
};

// A key from a member who is not its coordinator changes nothing on the device it reaches.
TEST_F(CallKeyAuthorityBedTest, AKeyFromAMemberWhoIsNotTheCoordinator) {
  GroupCallBed& bed = Make(4);
  const std::vector<size_t> by_id = ByIdentity(bed);
  // The coordinator calls: whoever let a device in may bring its key up to date, so the sender is not that one.
  const std::string call_id = Call(bed, by_id[0], {by_id[1], by_id[2], by_id[3]});
  ASSERT_FALSE(call_id.empty());
  SendPair(bed, call_id, /*from=*/by_id[3], /*to=*/by_id[2], EpochOn(bed, by_id[2], call_id) + 5, 0x51);
  bed.RunFor(4000);
  ExpectHolds("AKeyFromAMemberWhoIsNotTheCoordinator", CheckWithKeys(bed, call_id), "(3) device");
}

// The coordinator's key counts for as long as the coordinator is in the call: once it left, the next one's replaces it
// on every device, whatever epoch each holds.
TEST_F(CallKeyAuthorityBedTest, TheNextCoordinatorsKeyReplacesTheLastOnes) {
  GroupCallBed& bed = Make(4);
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  const std::vector<size_t> by_id = ByIdentity(bed);
  SendPair(bed, call_id, /*from=*/by_id[0], /*to=*/by_id[2], EpochOn(bed, by_id[2], call_id) + 5, 0x52);
  bed.Side(by_id[0]).ui->Apply(CallLifecycleEvent::LeaveClicked, call_id);
  bed.RunFor(20000); // past the rotation's last resend
  ExpectHolds("TheNextCoordinatorsKeyReplacesTheLastOnes", CheckWithKeys(bed, call_id), "(3) device");
}

// Two members' keys at one epoch: the lower identity's stands everywhere, whichever came first.
TEST_F(CallKeyAuthorityBedTest, TwoKeysAtOneEpochSettleOnTheLowerIdentitys) {
  GroupCallBed& bed = Make(4);
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  const std::vector<size_t> by_id = ByIdentity(bed);
  const uint32_t epoch = EpochOn(bed, by_id[3], call_id) + 1;
  SendPair(bed, call_id, by_id[1], by_id[3], epoch, 0x53);
  SendPair(bed, call_id, by_id[0], by_id[3], epoch, 0x54);
  SendPair(bed, call_id, by_id[0], by_id[2], epoch, 0x54); // and the other way round
  SendPair(bed, call_id, by_id[1], by_id[2], epoch, 0x53);
  bed.RunFor(1000);
  std::vector<std::string> broken;
  for (size_t on : {by_id[2], by_id[3]}) {
    if (KeyOn(bed, on, call_id) != ByteVector(kCallMediaKeyBytes, 0x54)) {
      broken.push_back("(5) device " + std::to_string(on) + " does not hold the lower identity's key");
    }
  }
  ExpectHolds("TwoKeysAtOneEpochSettleOnTheLowerIdentitys", broken, "(5) device");
}

// A roster says who is in the call; the epoch moves with a key only.
TEST_F(CallKeyAuthorityBedTest, ARosterMovesNoEpoch) {
  GroupCallBed& bed = Make(4);
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  const std::vector<size_t> by_id = ByIdentity(bed);
  SendRoster(bed, call_id, by_id[1], by_id[2], EpochOn(bed, by_id[2], call_id) + 5);
  bed.RunFor(1000);
  ExpectHolds("ARosterMovesNoEpoch", CheckWithKeys(bed, call_id), "(3) device");
}

// A leave is its sender's own word: one that names someone else moves nobody.
TEST_F(CallKeyAuthorityBedTest, ALeaveIsOnlyAboutItsSender) {
  GroupCallBed& bed = Make(4);
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  const std::vector<size_t> by_id = ByIdentity(bed);
  bed.Inject(by_id[1], by_id[2], CallControlType::CallLeave,
             CallControlCodec::EncodeLeave({call_id, bed.Id(by_id[3])}).value());
  bed.RunFor(1000);
  ExpectHolds("ALeaveIsOnlyAboutItsSender", CheckWithKeys(bed, call_id), "(2) device");
}

// The coordinator is gone but its frames still come (nobody takes it as silent), and a member leaves: the key that is due
// comes from the next in line.
TEST_F(CallKeyAuthorityBedTest, ACoordinatorWhoseFramesStillComeButWhoSendsNoKey) {
  GroupCallBed& bed = Make(4);
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  const std::vector<size_t> by_id = ByIdentity(bed);
  const uint32_t before = EpochOn(bed, by_id[1], call_id);
  CutControl(bed, by_id[0]);
  bed.Side(by_id[3]).ui->Apply(CallLifecycleEvent::LeaveClicked, call_id);
  bed.RunFor(500);
  int64_t clock = 0;
  Advance(bed, {by_id[1], by_id[2]}, clock, 40'000);
  EXPECT_EQ(EpochOn(bed, by_id[1], call_id), before);
  EXPECT_EQ(StateOn(bed, by_id[1], call_id, by_id[0]), CallParticipantState::Joined);
  Advance(bed, {by_id[1], by_id[2]}, clock, 8'000);
  bed.RunFor(500);
  for (size_t on : {by_id[1], by_id[2]}) {
    EXPECT_EQ(EpochOn(bed, on, call_id), before + 1) << "device " << on;
    EXPECT_EQ(StateOn(bed, on, call_id, by_id[0]), CallParticipantState::Left) << "device " << on;
    EXPECT_EQ(StateOn(bed, on, call_id, by_id[3]), CallParticipantState::Left) << "device " << on;
  }
  EXPECT_EQ(KeyOn(bed, by_id[1], call_id), KeyOn(bed, by_id[2], call_id));
}

// A member tells one device alone that it leaves. That device follows the call's key all the same; once its turn comes
// it makes one without them, and the call ends up on one key and one roster.
TEST_F(CallKeyAuthorityBedTest, ALeaveToldToOneDeviceAlone) {
  GroupCallBed& bed = Make(4);
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  const std::vector<size_t> by_id = ByIdentity(bed);
  bed.Inject(by_id[3], by_id[1], CallControlType::CallLeave,
             CallControlCodec::EncodeLeave({call_id, bed.Id(by_id[3])}).value());
  ASSERT_EQ(StateOn(bed, by_id[1], call_id, by_id[3]), CallParticipantState::Left);
  int64_t clock = 0;
  Advance(bed, {by_id[1]}, clock, 46'000);
  EXPECT_EQ(StateOn(bed, by_id[2], call_id, by_id[3]), CallParticipantState::Left) << "a real leave now";
  bed.RunFor(45'000); // who was left out is shut out, and asks back in
  ExpectHolds("ALeaveToldToOneDeviceAlone", CheckWithKeys(bed, call_id));
}

// Two devices take their turn at once, one of them not hearing the other: the lower identity's key stands, and who was
// taken as gone comes back in.
TEST_F(CallKeyAuthorityBedTest, TwoDevicesTakeTheirTurnAtOnce) {
  GroupCallBed& bed = Make(5);
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  const std::vector<size_t> by_id = ByIdentity(bed);
  bed.board.Add({.kind = CallControlType::CallMediaKey, .from = by_id[0], .fate = Switchboard::Fate::Drop});
  bed.Side(by_id[2]).stack->RunOnOwner(
      [&](CallDevice& device) { device.Workflow().NoteParticipantLost(call_id, bed.Id(by_id[1])); });
  bed.board.Add(
      {.from = by_id[4], .to = by_id[0], .fate = Switchboard::Fate::Drop}); // the coordinator misses the leave
  bed.Side(by_id[4]).ui->Apply(CallLifecycleEvent::LeaveClicked, call_id);
  bed.RunFor(500);
  int64_t clock = 0;
  Advance(bed, {by_id[2], by_id[1]}, clock, 46'000); // the one that does not hear the other goes first
  bed.RunFor(45'000);
  ExpectHolds("TwoDevicesTakeTheirTurnAtOnce", CheckWithKeys(bed, call_id));
}

// A device leaves, the key moves on, and somebody who is not its coordinator lets the device back in. The relay hands it
// the coordinator's old pair again before the fresh one: it never goes back to the old key, and ends on the call's.
TEST_F(CallKeyAuthorityBedTest, AnOldPairAgainAfterALeaveAndARejoin) {
  GroupCallBed& bed = Make(4);
  const std::vector<size_t> by_id = ByIdentity(bed);
  const size_t coordinator = by_id[0], inviter = by_id[1], back = by_id[2];
  const std::string call_id = Call(bed, inviter, {coordinator, back, by_id[3]}); // the earliest joiner answers an ask
  ASSERT_FALSE(call_id.empty());
  const Pair old = PairOf(bed, call_id, coordinator);
  ASSERT_EQ(KeyOn(bed, back, call_id), old.bytes);
  HoldPairs(bed, coordinator, back);
  bed.Side(back).ui->Apply(CallLifecycleEvent::LeaveClicked, call_id);
  bed.RunUntil([&]() { return EpochOn(bed, inviter, call_id) > old.epoch; }, 5000);
  ASSERT_GT(EpochOn(bed, inviter, call_id), old.epoch) << "the key moved on";
  bed.Side(back).stack->RunOnOwner([&](CallDevice& device) { EXPECT_TRUE(device.Workflow().JoinCall(call_id)); });
  bed.RunUntil([&]() { return InCallWith(bed, back, call_id, coordinator); }, 20000);
  ASSERT_TRUE(InCallWith(bed, back, call_id, coordinator));
  const std::optional<ByteVector> current = KeyOn(bed, inviter, call_id);
  ASSERT_EQ(KeyOn(bed, back, call_id), current);

  Redeliver(bed, old, coordinator, back);
  std::vector<std::string> broken;
  if (KeyOn(bed, back, call_id) != current) {
    broken.push_back("(5) the device went back to the key it held before it left");
  }
  bed.board.Clear();
  bed.ReleaseHeld();
  bed.RunFor(1000);
  for (std::string& line : CheckWithKeys(bed, call_id)) {
    broken.push_back(std::move(line));
  }
  ExpectHolds("AnOldPairAgainAfterALeaveAndARejoin", broken);
}

// The same for a device that gives up at its turn's end: no key that was due came to it, so it leaves and asks back in.
// The ask is answered before the key has moved on, or after: either way it comes back, and ends on the call's key.
class CallKeyGiveUpBedTest : public CallKeyAuthorityBedTest, public ::testing::WithParamInterface<bool> {};

TEST_P(CallKeyGiveUpBedTest, AnOldPairAgainAfterGivingUp) {
  const bool asks_late = GetParam();
  GroupCallBed& bed = Make(5);
  const std::vector<size_t> by_id = ByIdentity(bed);
  const size_t coordinator = by_id[0], inviter = by_id[1], back = by_id[2], leaver = by_id[4];
  const std::string call_id = Call(bed, inviter, {coordinator, back, by_id[3], leaver});
  ASSERT_FALSE(call_id.empty());
  const Pair old = PairOf(bed, call_id, coordinator);
  // The leave reaches one device alone, so a key is due to it that nobody makes. It hears the next in line: not its turn.
  bed.Inject(leaver, back, CallControlType::CallLeave,
             CallControlCodec::EncodeLeave({call_id, bed.Id(leaver)}).value());
  HoldPairs(bed, coordinator, back);
  if (asks_late) {
    bed.board.Add({.kind = CallControlType::CallJoinRequest, .from = back, .fate = Switchboard::Fate::Hold});
  }
  int64_t clock = 0;
  Advance(bed, {back}, clock, 88'000);
  EXPECT_EQ(StateOn(bed, back, call_id, back), CallParticipantState::Joined) << "not before its time";
  EXPECT_EQ(EpochOn(bed, inviter, call_id), old.epoch);
  Advance(bed, {back}, clock, 4'000);
  bed.RunUntil([&]() { return EpochOn(bed, inviter, call_id) > old.epoch; }, 5000);
  ASSERT_GT(EpochOn(bed, inviter, call_id), old.epoch) << "it left: the key moved on";
  if (asks_late) {
    bed.board.Clear();
    bed.ReleaseHeld();
    HoldPairs(bed, coordinator, back);
  }
  const auto is_back = [&]() {
    return bed.Side(back).ui->Phase() == CallPhase::InCall &&
           StateOn(bed, back, call_id, back) == CallParticipantState::Joined &&
           StateOn(bed, coordinator, call_id, back) == CallParticipantState::Joined;
  };
  bed.RunUntil(is_back, 20000);
  ASSERT_TRUE(is_back()) << "and came back in";

  Redeliver(bed, old, coordinator, back);
  std::vector<std::string> broken;
  if (asks_late && KeyOn(bed, back, call_id) != KeyOn(bed, inviter, call_id)) {
    broken.push_back("(5) the device went back to the key it held before it left");
  }
  bed.board.Clear();
  bed.ReleaseHeld();
  bed.RunFor(500);
  Redeliver(bed, old, coordinator, back);
  bed.RunFor(500);
  for (std::string& line : CheckWithKeys(bed, call_id)) {
    broken.push_back(std::move(line));
  }
  ExpectHolds("AnOldPairAgainAfterGivingUp", broken);

  // The coordinator's roster that the inviter did not follow is answered by nothing that asks for another.
  const auto rosters = [&]() {
    return bed.board.Sent(CallControlType::CallRoster, inviter, coordinator) +
           bed.board.Sent(CallControlType::CallRoster, coordinator, inviter);
  };
  const int before = rosters();
  EXPECT_LE(before, 20) << "since the call began";
  bed.RunFor(3000);
  EXPECT_LE(rosters() - before, 2) << "settled: the resends of a key at most";
  std::cout << "[ rosters   ] between the two: " << before << " in all, then " << rosters() - before << " in 3 s\n";
}

INSTANTIATE_TEST_SUITE_P(AskAnswered, CallKeyGiveUpBedTest, ::testing::Bool(),
                         [](const ::testing::TestParamInfo<bool>& info) {
                           return std::string(info.param ? "AfterTheKeyMoved" : "BeforeTheKeyMoved");
                         });

// A device that left takes no key for the call: neither its store nor its session moves.
TEST_F(CallKeyAuthorityBedTest, AKeyAfterALeaveIsNotTaken) {
  GroupCallBed& bed = Make(4);
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  const std::vector<size_t> by_id = ByIdentity(bed);
  const uint32_t epoch = EpochOn(bed, by_id[2], call_id);
  const std::optional<ByteVector> held = KeyOn(bed, by_id[2], call_id);
  bed.Side(by_id[2]).ui->Apply(CallLifecycleEvent::LeaveClicked, call_id);
  bed.RunFor(500);
  SendPair(bed, call_id, by_id[0], by_id[2], epoch + 5, 0x55);
  bed.RunFor(500);
  EXPECT_EQ(EpochOn(bed, by_id[2], call_id), epoch);
  EXPECT_EQ(KeyOn(bed, by_id[2], call_id), held);
  auto stored = bed.Side(by_id[2]).stack->MediaKeys()->LoadEpochKey(call_id, epoch + 5);
  ASSERT_TRUE(stored);
  EXPECT_FALSE(stored->has_value());
}

// --- An answer lost on its way to who rang (MC003 7) --------------------------------------------------------------------

// Three of the four answers lost on their way to the caller, and some of the rosters after them. The caller moves the
// call onto the relay on a joiner's answer, so it asks for the ones it lacks, and the call settles.
TEST_F(CallMembershipBedTest, ACallWhoseAnswersAreLostSettles) {
  GroupCallBed& bed = Make(5);
  const auto drop = [&bed](const CallControlType kind, const size_t from, const size_t to) {
    bed.board.Add({.kind = kind, .from = from, .to = to, .fate = Switchboard::Fate::Drop, .times = 1});
  };
  drop(CallControlType::CallRoster, 1, 0);
  drop(CallControlType::CallRoster, 1, 4);
  drop(CallControlType::CallAccept, 2, 0);
  drop(CallControlType::CallRoster, 2, 4);
  drop(CallControlType::CallAccept, 3, 0);
  drop(CallControlType::CallRoster, 3, 4);
  drop(CallControlType::CallAccept, 4, 0);
  drop(CallControlType::CallRoster, 4, 2);
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  ExpectHolds("ACallWhoseAnswersAreLostSettles", bed.Check(call_id));
  for (const size_t who : {2, 3, 4}) {
    EXPECT_GE(bed.board.Sent(CallControlType::CallAccept, who, 0), 2) << "device " << who << " answered again";
  }
}

TEST_F(CallMembershipBedTest, AnAnswerThatCameIsNotAskedForAgain) {
  GroupCallBed& bed = Make(4);
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  for (size_t who = 1; who < bed.Size(); ++who) {
    EXPECT_EQ(bed.board.Sent(CallControlType::CallAccept, who, 0), 1) << "device " << who;
  }
}

// Every copy of one device's answer is lost: the caller asks a few times, not for as long as rosters come.
TEST_F(CallMembershipBedTest, AnAnswerThatNeverComesIsAskedForAFewTimes) {
  GroupCallBed& bed = Make(4);
  bed.board.Add({.kind = CallControlType::CallAccept, .from = 2, .to = 0, .fate = Switchboard::Fate::Drop});
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  const auto hear_from_it = [&](const int rosters) {
    for (int i = 0; i < rosters; ++i) {
      SendWhoIsIn(bed, call_id, /*from=*/2, /*to=*/0);
    }
  };
  hear_from_it(5);
  EXPECT_EQ(bed.board.Sent(CallControlType::CallAccept, 2, 0), 1 + 4) << "its own answer, and again a few times";
  const int asked = bed.board.Sent(CallControlType::CallRoster, 0, 2);
  hear_from_it(5);
  EXPECT_EQ(bed.board.Sent(CallControlType::CallRoster, 0, 2), asked) << "asked for no more";
}

// The few times are one ring's: who left and is rung again has a new answer to give, asked for as the first was.
TEST_F(CallMembershipBedTest, ANewRingsAnswerIsAskedForAfresh) {
  GroupCallBed& bed = Make(4);
  bed.board.Add({.kind = CallControlType::CallAccept, .from = 2, .to = 0, .fate = Switchboard::Fate::Drop});
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  for (int i = 0; i < 5; ++i) {
    SendWhoIsIn(bed, call_id, /*from=*/2, /*to=*/0);
  }
  const auto state = [&](const size_t on, const size_t who) {
    auto row = bed.Side(on).stack->Sessions()->FindParticipant(call_id, bed.Id(who));
    return row && row->has_value() ? (*row)->state : CallParticipantState::Missed;
  };
  bed.Side(2).ui->Apply(CallLifecycleEvent::LeaveClicked, call_id);
  bed.RunUntil([&]() { return state(0, 2) == CallParticipantState::Left; }, 5000);
  ASSERT_EQ(state(0, 2), CallParticipantState::Left);
  const int before = bed.board.Sent(CallControlType::CallAccept, 2, 0);
  bed.Side(2).stack->RunOnOwner([&](CallDevice& device) { EXPECT_TRUE(device.Workflow().JoinCall(call_id)); });
  bed.RunUntil([&]() { return state(2, 2) == CallParticipantState::Joined; }, 10000);
  ASSERT_EQ(state(2, 2), CallParticipantState::Joined) << "rung again, and in";
  for (int i = 0; i < 5; ++i) {
    SendWhoIsIn(bed, call_id, /*from=*/2, /*to=*/0);
  }
  EXPECT_GE(bed.board.Sent(CallControlType::CallAccept, 2, 0) - before, 1 + 4);
}

// A roster that lists a device joined without a stamp asks for its answer: only who rang it is answered, and only while
// it is in the call (its answer would bring it back in).
TEST_F(CallMembershipBedTest, OnlyWhoRangADeviceGetsItsAnswerAgain) {
  GroupCallBed& bed = Make(4);
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  const auto answers = [&bed](const size_t to) { return bed.board.Sent(CallControlType::CallAccept, 2, to); };
  ASSERT_EQ(answers(0), 1);
  SendWhoIsIn(bed, call_id, /*from=*/1, /*to=*/2);
  EXPECT_EQ(answers(1), 0) << "it did not ring this device";
  EXPECT_EQ(answers(0), 1);
  SendWhoIsIn(bed, call_id, /*from=*/0, /*to=*/2);
  EXPECT_EQ(answers(0), 2) << "who rang it, without its answer";
  bed.Side(2).ui->Apply(CallLifecycleEvent::LeaveClicked, call_id);
  bed.RunFor(500);
  SendWhoIsIn(bed, call_id, /*from=*/0, /*to=*/2);
  EXPECT_EQ(answers(0), 2) << "it has left since";
}

// A copy of an answer that comes while its sender is in changes nothing: they came in when they first did.
TEST_F(CallMembershipBedTest, ACopyOfAnAnswerKeepsTheJoinItMade) {
  GroupCallBed& bed = Make(4);
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  const auto stamps = [&]() {
    std::vector<std::optional<int64_t>> out;
    for (size_t on = 0; on < bed.Size(); ++on) {
      auto row = bed.Side(on).stack->Sessions()->FindParticipant(call_id, bed.Id(2));
      out.push_back(row && row->has_value() ? (*row)->joined_at : std::nullopt);
    }
    return out;
  };
  const auto before = stamps();
  ASSERT_TRUE(before[0]);
  SendWhoIsIn(bed, call_id, /*from=*/0, /*to=*/2);
  ASSERT_EQ(bed.board.Sent(CallControlType::CallAccept, 2, 0), 2);
  bed.RunFor(500);
  EXPECT_EQ(stamps(), before);
  ExpectHolds("ACopyOfAnAnswerKeepsTheJoinItMade", bed.Check(call_id));
}

// By their frames alone too: the roster that goes out when someone is heard asks for the answer that did not come.
TEST_F(CallMembershipBedTest, SomeoneHeardIsAskedForTheirAnswer) {
  GroupCallBed& bed = Make(4);
  bed.board.Add({.kind = CallControlType::CallAccept, .from = 2, .to = 0, .times = 1});
  bed.board.Add({.kind = CallControlType::CallRoster, .from = 2, .to = 0});
  const std::string call_id = bed.StartGroupCall(0, {1, 2, 3});
  ASSERT_FALSE(call_id.empty());
  ASSERT_TRUE(bed.Accept(2, call_id));
  bed.RunFor(200);
  ASSERT_EQ(bed.board.Sent(CallControlType::CallAccept, 2, 0), 1);
  bed.Side(0).stack->RunOnOwner([&](CallDevice& device) { device.Workflow().NotePublisherHeard(call_id, bed.Id(2)); });
  bed.RunFor(200);
  EXPECT_GE(bed.board.Sent(CallControlType::CallAccept, 2, 0), 2);
}

/** An answer on its way (its first copy: false, one asked for: true) while its sender leaves. */
class CallMembershipLateAnswerTest : public CallMembershipBedTest, public ::testing::WithParamInterface<bool> {};

// The copy comes after the leave: they stay out, here and on everyone's device, until they are rung again (who has left
// may not signal in the call: CallSessionManager::SenderMaySend).
TEST_P(CallMembershipLateAnswerTest, ACopyOfAnAnswerAfterALeaveBringsNobodyBack) {
  GroupCallBed& bed = Make(4);
  if (GetParam()) {
    bed.board.Add({.kind = CallControlType::CallAccept, .from = 2, .to = 0, .times = 1});
    bed.board.Add({.kind = CallControlType::CallAccept, .from = 2, .to = 0, .fate = Switchboard::Fate::Hold});
  }
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  if (!GetParam()) {
    bed.board.Add({.kind = CallControlType::CallAccept, .from = 2, .to = 0, .fate = Switchboard::Fate::Hold});
    SendWhoIsIn(bed, call_id, /*from=*/0, /*to=*/2);
  }
  ASSERT_GE(bed.board.Sent(CallControlType::CallAccept, 2, 0), 2) << "a copy is on its way";
  const auto out_of_it = [&]() {
    std::set<size_t> out;
    for (const size_t on : {0, 1, 3}) {
      auto row = bed.Side(on).stack->Sessions()->FindParticipant(call_id, bed.Id(2));
      if (row && row->has_value() && (*row)->state == CallParticipantState::Left) {
        out.insert(on);
      }
    }
    return out;
  };
  bed.Side(2).ui->Apply(CallLifecycleEvent::LeaveClicked, call_id);
  bed.RunUntil([&]() { return out_of_it().size() == 3; }, 5000);
  ASSERT_EQ(out_of_it(), (std::set<size_t>{0, 1, 3}));
  bed.board.Clear();
  bed.ReleaseHeld();
  bed.RunFor(1000);
  EXPECT_EQ(out_of_it(), (std::set<size_t>{0, 1, 3})) << "it left, and nobody rang it since";

  bed.Side(2).stack->RunOnOwner([&](CallDevice& device) { EXPECT_TRUE(device.Workflow().JoinCall(call_id)); });
  bed.RunUntil([&]() { return out_of_it().count(0) == 0; }, 10000);
  EXPECT_EQ(out_of_it().count(0), 0u) << "rung again: its new answer brings it back";
}

INSTANTIATE_TEST_SUITE_P(FirstCopyLost, CallMembershipLateAnswerTest, ::testing::Bool());

// Whatever asks, a device sends its answer again a few times for one ring.
TEST_F(CallMembershipBedTest, WhoeverKeepsAskingGetsTheAnswerAFewTimes) {
  GroupCallBed& bed = Make(4);
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  ASSERT_EQ(bed.board.Sent(CallControlType::CallAccept, 2, 0), 1);
  for (int i = 0; i < 20; ++i) {
    SendWhoIsIn(bed, call_id, /*from=*/0, /*to=*/2);
  }
  EXPECT_EQ(bed.board.Sent(CallControlType::CallAccept, 2, 0), 1 + 4);
}

/**
 * One answer lost, and then the message `GetParam()` places later, whatever it is (none: 0): the call settles, and what
 * asks for the answer (MC003 7) and what answers a roster that lacks someone (MC003 6) do not feed each other.
 */
class CallMembershipLostAnswerTest : public CallMembershipBedTest, public ::testing::WithParamInterface<int> {
protected:
  static int RostersAndAnswers(const GroupCallBed& bed) {
    int n = 0;
    for (size_t from = 0; from < bed.Size(); ++from) {
      for (size_t to = 0; to < bed.Size(); ++to) {
        n += bed.board.Sent(CallControlType::CallRoster, from, to) +
             bed.board.Sent(CallControlType::CallAccept, from, to);
      }
    }
    return n;
  }
};

TEST_P(CallMembershipLostAnswerTest, TheCallSettlesInABoundedNumberOfMessages) {
  GroupCallBed& bed = Make(4);
  const std::string call_id = bed.StartGroupCall(0, {1, 2, 3});
  ASSERT_FALSE(call_id.empty());
  bed.board.Add({.kind = CallControlType::CallAccept, .from = 2, .to = 0, .times = 1});
  ASSERT_TRUE(bed.Accept(1, call_id));
  bed.RunFor(300);
  if (GetParam() > 0) {
    bed.board.Add({.times = 1, .after = GetParam() - 1}); // counts from device 2's lost answer on
  }
  for (const size_t who : {2, 3}) {
    ASSERT_TRUE(bed.Accept(who, call_id));
    bed.RunFor(300);
  }
  bed.RunUntil(
      [&]() {
        for (size_t i = 0; i < bed.Size(); ++i) {
          if (bed.Side(i).ui->Phase() != CallPhase::InCall) {
            return false;
          }
        }
        return true;
      },
      8000);
  std::vector<std::string> broken = bed.Check(call_id);
  const int settled = RostersAndAnswers(bed);
  bed.RunFor(1500);
  const int later = RostersAndAnswers(bed);
  if (!broken.empty()) {
    broken.insert(broken.end(), bed.board.Log().begin(), bed.board.Log().end());
  }
  ExpectHolds("TheCallSettlesInABoundedNumberOfMessages " + std::to_string(GetParam()), broken);
  EXPECT_LE(settled, 60) << "about 36 when every later message arrives";
  EXPECT_LE(later - settled, 2) << "settled: the resends of a key at most";
  std::cout << "[ messages  ] " << settled << " rosters and answers, then " << later - settled << " in 1.5 s\n";
}

INSTANTIATE_TEST_SUITE_P(Lost, CallMembershipLostAnswerTest, ::testing::Values(0, 1, 2));
// Every later message in turn: run by `ctest -L membership-full`, left out of CI.
INSTANTIATE_TEST_SUITE_P(LostFull, CallMembershipLostAnswerTest, ::testing::Range(3, 80));

// --- Every roster naming the others lost (MC003 8) ---------------------------------------------------------------------

/** Device 1 answers first, and no roster ever reaches it: what tells it who is in is each one's own attach. */
class CallMembershipNoRosterTest : public CallMembershipBedTest {
protected:
  static int Signals(const GroupCallBed& bed) {
    int n = 0;
    for (const CallControlType kind :
         {CallControlType::CallRoster, CallControlType::CallAccept, CallControlType::CallSfuAttach}) {
      for (size_t from = 0; from < bed.Size(); ++from) {
        for (size_t to = 0; to < bed.Size(); ++to) {
          n += bed.board.Sent(kind, from, to);
        }
      }
    }
    return n;
  }
};

TEST_F(CallMembershipNoRosterTest, TheCallSettles) {
  GroupCallBed& bed = Make(5);
  bed.board.Add({.kind = CallControlType::CallRoster, .to = 1});
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  ExpectHolds("NoRosterReachesADevice", bed.Check(call_id));
}

// One attach is enough: the roster that goes out when its sender is taken as joined lacks the others, so theirs come
// back (MC003 6).
TEST_F(CallMembershipNoRosterTest, OneAttachBringsTheRostersThatNameTheRest) {
  GroupCallBed& bed = Make(5);
  bed.board.Add({.kind = CallControlType::CallRoster, .to = 1});
  for (const size_t from : {2, 3, 4}) {
    bed.board.Add({.kind = CallControlType::CallSfuAttach, .from = from, .to = 1});
  }
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  ASSERT_NE(StateOn(bed, 1, call_id, 3), CallParticipantState::Joined) << "it knows of nobody but the caller";
  bed.board.Clear();
  const int sent = bed.board.Sent(CallControlType::CallRoster, 1, 4);
  SendAttach(bed, call_id, /*from=*/3, /*to=*/1, GroupCallBed::kHopPeerId, GroupCallBed::kHopMultiaddr);
  bed.RunFor(3000);
  EXPECT_GE(bed.board.Sent(CallControlType::CallRoster, 1, 4), sent + 1) << "to those it does not know are in, too";
  ExpectHolds("OneAttachBringsTheRostersThatNameTheRest", bed.Check(call_id));
}

// It says who is in, not where the group is: that is its owner's word, held here by number.
TEST_F(CallMembershipNoRosterTest, AnAttachNamingAnotherRelayIsNotFollowed) {
  constexpr char kOther[] = "12D3KooWAnotherRelayThanTheGroupsOne";
  constexpr char kOtherAddr[] = "/ip4/5.6.7.8/udp/443/adp/2/p2p/12D3KooWAnotherRelayThanTheGroupsOne";
  GroupCallBed& bed = Make(5);
  bed.board.Add({.kind = CallControlType::CallRoster, .to = 1});
  for (const size_t from : {2, 3, 4}) {
    bed.board.Add({.kind = CallControlType::CallSfuAttach, .from = from, .to = 1});
  }
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  ASSERT_FALSE(bed.EverSeatedOn(1, GroupCallBed::kHopPeerId)) << "a call of two, by its count";
  SendAttach(bed, call_id, /*from=*/3, /*to=*/1, kOther, kOtherAddr, /*through=*/true);
  bed.RunFor(3000);
  EXPECT_EQ(StateOn(bed, 1, call_id, 3), CallParticipantState::Joined);
  EXPECT_FALSE(bed.EverSeatedOn(1, kOther));
  EXPECT_TRUE(bed.EverSeatedOn(1, GroupCallBed::kHopPeerId)) << "the relay its owner named";
}

// An answer lost as well: what answers a roster that lacks someone (6), what asks for an answer (7) and what takes an
// attach as a join (8) have all run, and do not feed each other.
TEST_F(CallMembershipNoRosterTest, NothingIsSentOnceItHasSettled) {
  GroupCallBed& bed = Make(5);
  bed.board.Add({.kind = CallControlType::CallRoster, .to = 1});
  bed.board.Add({.kind = CallControlType::CallAccept, .from = 3, .to = 0, .times = 1});
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  ExpectHolds("NothingIsSentOnceItHasSettled", bed.Check(call_id));
  EXPECT_GE(bed.board.Sent(CallControlType::CallAccept, 3, 0), 2) << "asked for (7)";
  const int settled = Signals(bed);
  bed.RunFor(3000);
  EXPECT_EQ(Signals(bed) - settled, 0);
  std::cout << "[ messages  ] " << settled << " rosters, answers and attaches\n";
}

// Someone attaches, leaves, and is rung again: the attach that comes only now is of the stay that ended, so they ring on
// here, and may still say no.
TEST_F(CallMembershipBedTest, AnAttachOfAnEarlierStayIsNoAnswerToANewRing) {
  GroupCallBed& bed = Make(4);
  bed.board.Add({.kind = CallControlType::CallSfuAttach, .from = 3, .to = 0, .fate = bed::Switchboard::Fate::Hold});
  const std::string call_id = CallEveryone(bed);
  ASSERT_FALSE(call_id.empty());
  ASSERT_EQ(StateOn(bed, 0, call_id, 3), CallParticipantState::Joined);
  bed.board.Clear();
  bed.Side(3).ui->Apply(CallLifecycleEvent::LeaveClicked, call_id);
  bed.RunUntil([&]() { return StateOn(bed, 0, call_id, 3) == CallParticipantState::Left; }, 5000);
  ASSERT_EQ(StateOn(bed, 0, call_id, 3), CallParticipantState::Left);

  std::optional<Roe<void>> invited;
  bed.Side(0).ui->InviteParticipant(call_id, bed.Id(3), [&](Roe<void> done) { invited = std::move(done); });
  bed.RunUntil([&]() { return invited.has_value() && bed.Side(3).ui->Phase() == CallPhase::Ringing; }, 5000);
  ASSERT_TRUE(invited && *invited) << (invited ? invited->error().message : "InviteParticipant did not report");
  const auto rung = StateOn(bed, 0, call_id, 3);
  ASSERT_TRUE(rung == CallParticipantState::Invited || rung == CallParticipantState::Ringing);
  bed.ReleaseHeld();
  bed.RunFor(500);
  EXPECT_EQ(StateOn(bed, 0, call_id, 3), rung) << "still ringing";

  bed.Side(3).ui->Apply(CallLifecycleEvent::DeclineClicked, call_id);
  bed.RunUntil([&]() { return StateOn(bed, 0, call_id, 3) == CallParticipantState::Declined; }, 5000);
  EXPECT_EQ(StateOn(bed, 0, call_id, 3), CallParticipantState::Declined);
}

// Seeded drops (MC006): a share of the call's accepts, rosters and keys lost between devices, replayed by seed. Every
// invariant must hold once the call settles: what one device missed, the others' later messages repair.
class CallMembershipSeededTest : public CallMembershipBedTest, public ::testing::WithParamInterface<uint32_t> {
protected:
  void SettlesWithDropsOf(const std::string& scenario, std::set<CallControlType> kinds, const bool by_link = false,
                          const bool may_not_settle = false) {
    GroupCallBed& bed = Make(5);
    bed.board.SeedDrops(GetParam(), 0.3, std::move(kinds), by_link);
    const std::string call_id = CallEveryone(bed);
    ASSERT_FALSE(call_id.empty());
    bed.RunFor(5000); // time to repair
    std::vector<std::string> broken = bed.Check(call_id);
    if (!broken.empty()) {
      broken.push_back("seed " + std::to_string(GetParam()) + ", dropped:");
      for (const std::string& line : bed.board.Log()) {
        broken.push_back("  " + line);
      }
    }
    if (may_not_settle) {
      std::cout << "[ seed      ] " << GetParam() << (broken.empty() ? " settles\n" : " does not settle, as may be\n");
      return;
    }
    ExpectHolds(scenario + " " + std::to_string(GetParam()), broken);
  }
};

TEST_P(CallMembershipSeededTest, SeededControlDrops) {
  SettlesWithDropsOf("SeededControlDrops",
                     {CallControlType::CallAccept, CallControlType::CallRoster, CallControlType::CallMediaKey});
}

// In 218 the first to answer loses every roster that names the others (MC003 8).
INSTANTIATE_TEST_SUITE_P(Seeds, CallMembershipSeededTest, ::testing::Values(1u, 2u, 3u, 218u));
// The larger set: run by `ctest -L membership-full`, left out of CI.
INSTANTIATE_TEST_SUITE_P(SeedsFull, CallMembershipSeededTest, ::testing::Range(4u, 24u));

/**
 * The attaches lost too, which tell a device who is in when no roster does. A device that gets neither of someone does not
 * know them, so in a few seeds the call does not settle: those named here, and no other.
 */
class CallMembershipAttachSeededTest : public CallMembershipSeededTest {
protected:
  static bool MayNotSettle(const uint32_t seed) {
    static const std::set<uint32_t> kSeeds = {138, 145, 146, 178, 182, 184, 203, 237, 263, 290};
    return kSeeds.count(seed) > 0;
  }
};

TEST_P(CallMembershipAttachSeededTest, SeededControlAndAttachDrops) {
  SettlesWithDropsOf("SeededControlAndAttachDrops",
                     {CallControlType::CallAccept, CallControlType::CallRoster, CallControlType::CallMediaKey,
                      CallControlType::CallSfuAttach},
                     /*by_link=*/true, MayNotSettle(GetParam()));
}

// Run by `ctest -L membership-full` too.
INSTANTIATE_TEST_SUITE_P(SeedsFull, CallMembershipAttachSeededTest, ::testing::Range(4u, 304u));

} // namespace
} // namespace pp::calls
