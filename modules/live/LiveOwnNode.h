#pragma once

#include <string>
#include <vector>

namespace pp::live {

/**
 * A node this person owns or is registered at (V071), from the app's own records of the claim and the registration:
 * never from a call message, an advertisement or another peer's word. One whose registration ended is not listed.
 */
struct LiveOwnNode {
  std::string peer_id;
  /**
   * Where the records say it is, best first, each with /p2p/ and its PeerId; may be empty (reached by circuit). A
   * loopback one is never named to others: this device alone dials it, as a guest. With none but those the node is no
   * candidate.
   */
  std::vector<std::string> multiaddrs;
  /** The person's own; false: they are registered at it. */
  bool owned = false;
  /**
   * Registered at: the account that owns it, only when that is proved from both sides (the relay's certificate names
   * the account, and the account's signed card lists the relay). Empty: not proved.
   */
  std::string owner_account;
};

} // namespace pp::live
