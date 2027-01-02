#pragma once

#include "calls/CallTypes.h"

#include "common/Error.h"

#include <optional>
#include <string>
#include <vector>
#include "calls/types/Names.h"

namespace pp::calls {

/**
 * The calls this device keeps, read-only (V055): what every part of calls but the session workflow — the
 * rows' one writer — sees of the store.
 */
class ICallSessionReader {
public:
  virtual ~ICallSessionReader() = default;

  virtual Roe<std::optional<CallSession>> LoadSession(const std::string& call_id) const = 0;
  virtual Roe<std::vector<CallSession>> ListActiveSessions() const = 0;
  /** A group's calls in any state, newest first (at most `limit`). */
  virtual Roe<std::vector<CallSession>> ListSessionsForGroup(const std::string& group_id, size_t limit = 20) const = 0;
  /** Every call in any state, newest first (at most `limit`): the phone Home's Calls widget. */
  virtual Roe<std::vector<CallSession>> ListRecentSessions(size_t limit) const = 0;
  /**
   * Every ended call of a group (`origin_group_id`) whose end (`ended_at`, or `created_at` where a row has none) is
   * later than `after_ms`, in any order: whose keys stay for now. A store that does not say fails, and no key goes.
   */
  virtual Roe<std::vector<CallSession>> ListGroupCallsEndedAfter(int64_t /*after_ms*/) const {
    return Error("This store does not list group calls by their end");
  }

  virtual Roe<std::vector<CallParticipant>> ListParticipants(const std::string& call_id) const = 0;
  virtual Roe<std::optional<CallParticipant>> FindParticipant(const std::string& call_id,
                                                              const std::string& identity) const = 0;
  virtual Roe<size_t> CountJoined(const std::string& call_id) const = 0;

  virtual Roe<std::optional<PendingCallInvite>> LoadPendingInvite(const std::string& call_id,
                                                                  const std::string& invitee_identity) const = 0;
  virtual Roe<std::vector<PendingCallInvite>> ListPendingInvitesForInvitee(
      const std::string& invitee_identity) const = 0;
};

} // namespace pp::calls
