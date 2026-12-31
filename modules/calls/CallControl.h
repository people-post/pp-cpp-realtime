#pragma once

#include "calls/CallTypes.h"

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include "calls/types/Names.h"

namespace pp::calls {

/**
 * One message of a call's control, or a call's line in a chat (`CallSummary`), as calls write and read it: what it is and its
 * detail (CallControlCodec). What carries it is not calls' to know: whoever delivers it makes a message of it, and that
 * message's bytes are the wire's.
 */
struct CallControl {
  CallControlType type = CallControlType::CallInvite;
  /** The detail's JSON, as CallControlCodec writes it for `type`. */
  std::string detail_json;
  /** Plain words, shown where nothing draws the message itself. */
  std::string words;
  /** The account it is from: this device's own on one that goes out, its verified sender's on one that came. */
  std::string from;
  bool operator==(const CallControl&) const = default;
};

/**
 * The device a control came from, by its mesh PeerId. What whoever delivers a control (the host) says with it:
 *
 * - it is the device whose key signed the message the control came in, checked by the host; never what the message says
 *   of itself;
 * - that device's mesh runs under the same PeerId: the call dials it by this one, and knows its links by it.
 *
 * A host for which that does not hold has no direct path in its calls. There is no default: a host says which device,
 * or its code does not build; one said to be empty is refused (CallSessionManager::ApplyInboundControl).
 */
class CallSenderDevice {
public:
  explicit CallSenderDevice(std::string peer_id) : peer_id_(std::move(peer_id)) {}
  const std::string& PeerId() const { return peer_id_; }

private:
  std::string peer_id_;
};

/** One that came: from someone the carrier knows it is from, from which of their devices, and when. */
struct InboundCallControl {
  CallControl control;
  /** The only PeerId a call takes for its sender's device: one the control states beside it is not read. */
  CallSenderDevice from_device;
  /** The carrier's id for it, for the log. */
  std::string id;
  /** When its sender says it was sent (Unix ms); 0: not said. */
  int64_t sent_at_ms = 0;
  /** The relay's times: when it took the message, and its clock when it handed it over. None: no relay said. */
  std::optional<int64_t> relay_created_at_ms;
  std::optional<int64_t> relay_server_time_ms;
};

} // namespace pp::calls
