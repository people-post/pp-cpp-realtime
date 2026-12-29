// What a call's control says, byte for byte (calls/testing/CallControlRows.h), written and read, and what is refused. The
// message that carries it is its carrier's.
#include "calls/CallControlCodec.h"
#include "calls/testing/CallControlRows.h"

#include <gtest/gtest.h>

#include <limits>
#include <string>
#include "calls/types/Names.h"

namespace pp::calls {
namespace {

using namespace control_rows;

constexpr Type kLast = Type::CallGroupRelay;

TEST(CallControlBytesTest, EveryDetailIsWrittenAsItWas) {
  for (const Row& row : Rows()) {
    EXPECT_EQ(row.written, row.bytes) << CallControlTypeToWire(row.type);
  }
}

TEST(CallControlBytesTest, AndReadAsItWasWritten) {
  for (const Row& row : Rows()) {
    EXPECT_EQ(row.again(row.bytes), row.bytes) << CallControlTypeToWire(row.type);
  }
}

TEST(CallControlBytesTest, EveryTypeHasARowAndItsWireName) {
  std::string names;
  for (int type = 0; type <= static_cast<int>(kLast); ++type) {
    const std::string name = CallControlTypeToWire(static_cast<Type>(type));
    names += name + " ";
    EXPECT_EQ(CallControlTypeFromWire(name), static_cast<Type>(type));
    size_t rows = 0;
    for (const Row& row : Rows()) {
      rows += static_cast<int>(row.type) == type ? 1 : 0;
    }
    EXPECT_GE(rows, 1u) << name;
  }
  EXPECT_EQ(names,
            "call_invite call_accept call_decline call_leave call_roster call_media_key call_ended call_summary "
            "call_sfu_attach call_sfu_attach_failed call_hop_refuse call_video_refresh call_circuit_r1 "
            "call_punch_offer call_punch_answer call_caps_update call_join_request call_answered_elsewhere "
            "call_connect_give_up call_remove call_group_relay ");
}

TEST(CallControlBytesTest, ADetailThatDoesNotParseOrNamesNoCallIsRefused) {
  for (const Row& row : Rows()) {
    const std::string name = CallControlTypeToWire(row.type);
    for (const char* bytes : {"", "{", "[]", "7", "{}", R"({"call_id":7})", R"({"identity":"account:bob"})"}) {
      EXPECT_EQ(row.again(bytes), "") << name << " took " << bytes;
    }
  }
}

TEST(CallControlBytesTest, WhatEachTypeCannotDoWithoutIsRefused) {
  EXPECT_FALSE(Codec::DecodeSfuAttach(R"({"call_id":"call:1"})")) << "the relay";
  EXPECT_FALSE(Codec::DecodeCircuitR1(R"({"call_id":"call:1"})")) << "the relay";
  EXPECT_FALSE(Codec::DecodeRemove(R"({"call_id":"call:1"})")) << "who";
  EXPECT_FALSE(Codec::DecodePunch(R"({"call_id":"call:1","epoch_id":"e","window_ms":1})")) << "the addresses";
  EXPECT_FALSE(Codec::DecodePunch(R"({"call_id":"call:1","addrs":["a"]})")) << "the epoch";
  EXPECT_FALSE(Codec::DecodeGroupRelay(R"({"call_id":"call:1","relay":"r","owner":"o"})")) << "the number";
  EXPECT_FALSE(Codec::DecodeAnsweredElsewhere(R"({"call_id":""})"));
}

// A number its field has no room for is never read as the one its last bits say.
TEST(CallControlBytesTest, AnEpochOrStreamAbove32BitsIsRefused) {
  const auto epoch = [](const std::string& number) { return R"({"call_id":"call:1","media_epoch":)" + number + "}"; };
  const auto stream = [](const std::string& number) {
    return R"({"call_id":"call:1","hop_peer_id":"R","publisher_stream_id":)" + number + "}";
  };
  for (const uint32_t fits : {0U, 1U, 4294967295U}) {
    const std::string number = std::to_string(fits);
    EXPECT_EQ(Codec::DecodeInvite(epoch(number))->media_epoch, fits);
    EXPECT_EQ(Codec::DecodeRoster(epoch(number))->media_epoch, fits);
    EXPECT_EQ(Codec::DecodeMediaKey(epoch(number))->media_epoch, fits);
    EXPECT_EQ(Codec::DecodeSfuAttach(stream(number))->publisher_stream_id, fits);
  }
  for (const char* over : {"4294967296", "4294967297", "9223372036854775807"}) {
    EXPECT_FALSE(Codec::DecodeInvite(epoch(over))) << over;
    EXPECT_FALSE(Codec::DecodeRoster(epoch(over))) << over;
    EXPECT_FALSE(Codec::DecodeMediaKey(epoch(over))) << over;
    EXPECT_FALSE(Codec::DecodeSfuAttach(stream(over))) << over;
  }
}

TEST(CallControlBytesTest, ALargeWindowOrCapsVersionStaysLarge) {
  EXPECT_EQ(
      Codec::DecodePunch(R"({"call_id":"call:1","epoch_id":"e","addrs":["a"],"window_ms":4294967297})")->window_ms,
      std::numeric_limits<int>::max());
  EXPECT_EQ(Codec::DecodePunch(R"({"call_id":"call:1","epoch_id":"e","addrs":["a"],"window_ms":-5})")->window_ms, 0);
  const auto accept =
      Codec::DecodeAccept(R"({"call_id":"call:1","identity":"b","caps":{"v":4294967297,"media_relay":true}})");
  ASSERT_TRUE(accept);
  EXPECT_FALSE(accept->caps.media_relay) << "a version this build does not know, not version 1";
}

} // namespace
} // namespace pp::calls
