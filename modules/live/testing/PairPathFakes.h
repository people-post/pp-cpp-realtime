#pragma once

#include "live/types/ILiveTransport.h"
#include "live/testing/InboundHelloFake.h"
#include "mesh/reach/MeshReachPorts.h"

#include <atomic>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>
#include "live/types/Names.h"

namespace pp::live::live_testing {

// Fakes for a pair path's tests (live's LivePairPath, calls' doorway): a dial registry whose links the test says, a
// circuit reach that brings the link back, and a pair transport whose bundles open (or fail, or hang) as the test says.

class FakePairDial final : public mesh::IDialRegistry {
public:
  Roe<void> RegisterEndpoint(const std::string& /*peer*/, const std::string& /*ma*/) override { return {}; }
  bool IsDialable(const std::string& /*peer*/) const override { return dialable; }
  /** A dial of ours: counted, and it does not get through. */
  void EnsureAssociation(const std::string& peer_key, mesh::DialCb on_done) override {
    ++ensure_calls;
    IDialRegistry::EnsureAssociation(peer_key, std::move(on_done));
  }
  bool IsConnected(const std::string& peer_key) const override {
    std::lock_guard lock(mu);
    return connected.count(peer_key) > 0;
  }
  bool IsConnectedRelayed(const std::string& peer_key) const override {
    std::lock_guard lock(mu);
    return relayed.count(peer_key) > 0;
  }
  bool IsConnectedDirect(const std::string& peer_key) const override {
    std::lock_guard lock(mu);
    return connected.count(peer_key) > 0 && relayed.count(peer_key) == 0;
  }
  std::optional<std::string> PreferredMultiaddr(const std::string& /*peer*/) const override { return std::nullopt; }
  void ClearDialBackoff(const std::string& /*peer*/) override {}
  void AbortInflightDial(const std::string& /*peer*/) override { ++abort_calls; }
  void DropLink(const std::string& peer_key) override {
    std::lock_guard lock(mu);
    ++drop_calls;
    connected.erase(peer_key);
    relayed.erase(peer_key);
  }
  void ClearPeerCircuitHop(const std::string& /*peer*/) override {}

  mutable std::mutex mu;
  std::unordered_set<std::string> connected;
  /** Of `connected`, those over a relay. */
  std::unordered_set<std::string> relayed;
  int drop_calls = 0;
  int abort_calls = 0;
  /** An address is known for every peer. */
  bool dialable = false;
  std::atomic<int> ensure_calls{0};
};

/** Punch/circuit that re-establishes the link, so a fresh-link redial can succeed. */
class FakePairCircuitReach final : public mesh::ICircuitHopReach {
public:
  explicit FakePairCircuitReach(FakePairDial& dial) : dial_(dial) {}
  mesh::CircuitReachRoe TryEnsureHopReachable(const std::string& /*hop*/) override { return {}; }
  mesh::CircuitReachRoe TryEnsurePeerReachable(const std::string& /*peer*/) override { return {}; }
  void TryEnsurePeerReachableAsync(const std::string& peer_key, mesh::CircuitReachDone on_done,
                                   bool /*allow_circuit*/) override {
    ++reach_calls;
    {
      std::lock_guard lock(dial_.mu);
      dial_.connected.insert(peer_key);
    }
    on_done({});
  }
  void TryEnsureRelayedAsync(const std::string& peer_key, mesh::CircuitReachDone on_done,
                             mesh::CircuitStandbyPriority /*priority*/) override {
    ++relayed_calls;
    {
      std::lock_guard lock(dial_.mu);
      dial_.connected.insert(peer_key);
      dial_.relayed.insert(peer_key);
    }
    on_done({});
  }

  /** Reaches that may punch, and those over a relay only. */
  std::atomic<int> reach_calls{0};
  std::atomic<int> relayed_calls{0};

private:
  FakePairDial& dial_;
};

class FakePairTransport final : public ILiveTransport {
public:
  void Start() override {}
  void Stop() override {}
  void SetInboundHandler(LiveInboundHandler handler) override { inbound.Set(std::move(handler)); }
  void ClearInboundHandler() override { inbound.Clear(); }
  /** Deliver a hello the way the transport's IO hop does and wait for the owner's answer. */
  bool DeliverHello(LivePairConnectParams& params, LivePairCallbacks& cbs) {
    return inbound.DeliverAndWait(params, cbs);
  }
  bool IsActive() const override { return active; }
  LivePairConnectParams ActiveParams() const override { return active_params; }
  LivePairSessionPhase Phase() const override {
    return active ? LivePairSessionPhase::MediaReady : LivePairSessionPhase::Idle;
  }
  void Detach(const std::string& /*session_id*/) override {
    active = false;
    ++detach_calls;
  }
  void DetachAll() override { Detach({}); }
  /** Decided here, as the Amp transport decides on its IO strand: a leg live by now stays. */
  void DetachUnlessActive(const std::string& session_id) override {
    ++detach_unless_active_calls;
    if (hello_admitted_before_detach) {
      active = true; // the peer's hello, admitted on the transport's strand just before the detach runs there
    }
    if (!active) {
      Detach(session_id);
    }
  }
  void ConnectAsync(const LivePairConnectParams& params, LivePairCallbacks /*cbs*/,
                    std::function<void(LiveTransportRoe)> on_done, int /*timeout_ms*/) override {
    ++connect_calls;
    if (hang_first_n > 0) {
      --hang_first_n;
      pending = std::move(on_done);
      return;
    }
    if (fail_first_n > 0) {
      --fail_first_n;
      if (before_fail) {
        before_fail();
      }
      on_done(LiveTransportFailure::Of(fail_code, fail_message));
      if (after_fail) {
        after_fail(connect_calls);
      }
      return;
    }
    active = true;
    active_params = params;
    on_done({});
  }
  LiveTransportRoe Connect(const LivePairConnectParams&, LivePairCallbacks, int) override { return {}; }
  Roe<void> SendAudio(const std::vector<uint8_t>&, uint32_t, uint8_t) override { return {}; }
  Roe<void> SendMedia(uint8_t, const std::vector<uint8_t>&, uint32_t, uint8_t, uint64_t, uint32_t) override {
    return {};
  }

  bool active = false;
  LivePairConnectParams active_params;
  int connect_calls = 0;
  int detach_calls = 0;
  int detach_unless_active_calls = 0;
  /** A hello lands after the attempt could read IsActive() and before its clean start runs on the transport. */
  bool hello_admitted_before_detach = false;
  int fail_first_n = 0;
  int hang_first_n = 0;
  std::string fail_message = "amp call-media: hello rejected";
  LiveTransportErr fail_code = LiveTransportErr::HelloRejected;
  std::function<void(LiveTransportRoe)> pending;
  test::InboundHelloFake inbound;
  /** Runs as a connect fails, before its answer. */
  std::function<void()> before_fail;
  /** Runs on the UI thread right after a failed completion was delivered (attempt number). */
  std::function<void(int attempt)> after_fail;
};

} // namespace pp::live::live_testing
