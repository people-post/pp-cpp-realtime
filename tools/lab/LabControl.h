#pragma once

// The lab's stand-in delivery of call control (CL002): one message as the JSON of a file in the peer's inbox folder. The
// form is an older lab node's too (the version runs, README): fields are added, never renamed. It is a chat message's, a
// system one whose payload names the control's type and holds its detail.

#include "calls/CallControl.h"
#include "common/Value.h"

#include <functional>
#include <optional>
#include <string>

namespace pp::calls {

/**
 * `control` from this device's account `sender` and its PeerId `device`, as its file says it: a message with an id and a
 * time of its own.
 */
pp::common::Object LabControlFile(const CallControl& control, const std::string& sender, const std::string& device);

/**
 * What a file says; none when it is no call control this build knows (as a device drops it), or has no detail. An older
 * node's file names no device: `device_of` says the one its account runs on (the lab introduced them).
 */
std::optional<InboundCallControl> ReadLabControlFile(
    const pp::common::Object& file, const std::function<std::string(const std::string& account)>& device_of);

} // namespace pp::calls
