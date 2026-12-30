# Call path resilience — decisions

<!-- Moved here from the app's repo with the comms modules, 2026-12-06; earlier history is there. -->

Prefix **K**. Status lives in [CURRENT_STATE.md](CURRENT_STATE.md); spec in [DESIGN.md](DESIGN.md).

---

## K001 — A call binds to a path set, not a link

**Date:** 2026-09-24  
**Status:** Accepted (design)  
**Decision:** A call-media bundle owns a **path set** (active / standby / retiring), each path = link + its bound channels + `path_gen`. The session (call id, media key, epoch, seq) is independent of paths. Link loss removes a path; only an empty set past the reconnect window ends the call.  
**Rationale:** Today the bundle is pinned to the first link's mux (`bound_mux`); any link change is a teardown (dogfood 2026-09-24: relay path lost → `peer link lost` while a punched link to the same peer was Connected). Frames are already link-portable (AAD has no path term) and the jitter buffer de-dupes on seq, so multi-path receive costs little.  
**Alternatives rejected:** Re-dial a fresh session on path change (audible gap, new key/epoch handshake, glare); rebinding `bound_mux` in place (no overlap → break-before-make).  
**Cross-link:** [A024](https://github.com/people-post/pp-cpp-amp/blob/main/docs/architecture/DECISIONS.md#a024--amp-call-media-over-circuit--nested-session) nested carrier; [V038](../p2p-av-calls/DECISIONS.md#v038--n2-circuit-for-nat-softmigrate-reserved-for-n3) N=2 path order.

---

## K002 — Make-before-break; a path is released only by explicit two-sided agreement

**Date:** 2026-09-24  
**Status:** Accepted (design)  
**Decision:** Migration opens the new path, switches TX, and releases the old path only after both sides have RX on the new path and a `path_release` is acked. Timers never release a path that carries or backs a live call. The relay path, when superseded, becomes **warm standby** (keepalive-only), not closed (see K003).  
**Rationale:** Supplies "safe" for L3.25c "request circuit close when safe". The 2026-09-24 trace lost media 10 s after the punch while the planner kept media on the relay — exactly the unowned-relay failure. The existing `TryUpgradeToDirectAsync` cancels the tunnel before moving media.  
**Alternatives rejected:** Close relay on punch success (break-before-make); close after fixed grace (races slow peers, loses media on asymmetric switch).  
**Cross-link:** [media-hop-reachability HOLE_PUNCH.md](https://github.com/people-post/pp-cpp-mesh/blob/main/projects/media-hop-reachability/HOLE_PUNCH.md) L3.25c; H005 billing.

---

## K003 — Relay standby requested for every call; best-effort, relay may refuse

**Date:** 2026-09-24  
**Status:** Accepted (design)  
**Decision:** Two relay roles are distinct:
- **Anchor** (relay is the primary path, e.g. Mobile↔NATed): required for the call; a refusing relay is replaced by the next rendezvous candidate as today; never released during the call.
- **Standby** (relay behind a direct/punched primary): **requested for every call**, but the relay **may refuse** under load (reservation/link caps). Priority when full: Mobile or Unknown pairs, then punched primaries, then Stationary↔Stationary direct.

Without a standby, primary-path loss goes to k4 re-anchor (`Reconnecting…`, relay dial) — a few seconds' gap instead of ~2 s, still within the reconnect window (K008).  
**Rationale:** Keeps the core promise — misclassification (K004) or punched-path death never costs the call — without making relays a hard per-call dependency or a load cliff during regional blips. Standby carries no media until failover (a reservation + keepalives, a few hundred bytes/min).  
**Alternatives rejected:** Guaranteed standby for every call (relay capacity becomes a hard limit on call count); standby only for fragile pairs (a stationary laptop that sleeps/roams loses the seamless switch for no capacity reason).  
**Cross-link:** billing K009.

---

## K004 — Mobility is detected automatically as network-attachment stability

**Date:** 2026-09-24  
**Status:** Accepted (design)  
**Decision:** Each endpoint classifies itself `Stationary | Mobile | Unknown` from interface type, metered/expensive, network-change events, own observed-address churn and remote `PathChanged` counts, with hysteresis. No user prompt. Dev override via config / `--mobility=`; optional user preference ("Automatic / Prefer direct / Prefer stable") later.  
**Rationale:** What breaks calls is address/NAT-mapping stability, not motion: a still phone on cellular CGNAT rebinds; a laptop on a phone hotspot looks like Wi-Fi. Users cannot judge this; OS signals can. K003 makes errors cheap.  
**Unknown** (old peers without `caps.mobility`, platforms before k5): Mobile for relay-standby priority, Stationary for punch attempts. Safe because a failed punch/primary falls back to standby or re-anchor (K003).  
**Alternatives rejected:** User-selected mode ("I'm not moving fast") — wrong in the failing cases; motion/location sensors — irrelevant signal, permission + privacy cost.

---

## K005 — Mobility on the wire as optional `caps.mobility`

**Date:** 2026-09-24  
**Status:** Accepted (design)  
**Decision:** Add optional `caps.mobility` to CallInvite/CallAccept caps and a `caps_update` call-control message for mid-call flips. Do **not** bump `caps.v`. Both ends compute the same pair policy deterministically.  
**Rationale:** `ReadPeerCaps` zeroes caps when `v` exceeds the known version, which would silently disable `media_relay` on old peers. Unknown keys are ignored per the wire's unknown-field policy.  
**Alternatives rejected:** Amp ch0 capability payload (nested carrier links skip ch0; mobility is call policy, not link capability).

---

## K006 — No new L4 protocol id; migration rides existing call-media / call-control

**Date:** 2026-09-24  
**Status:** Accepted (design)  
**Decision:** Migration uses hello `type:"migrate"` + `path_gen` and control-channel ops (`path_release`, `hb`); mobility uses call-control caps. No new protocol id.  
**Rationale:** L4 kinds are frozen. Old peers reject the unknown hello type → call continues on its current path (graceful).

---

## K007 — Amp emits link events; the app logs them

**Date:** 2026-09-24  
**Status:** Accepted (design)  
**Decision:** `PeerLinkManager` exposes a multi-listener link event API (Connected / Dropped+reason / PathChanged / Suspect), posted off-strand. Amp stays logging-free; the app logs events under `[MeshLink]` and the call layer consumes them instead of per-tick `FindLink` polling.  
**Rationale:** Dogfood 2026-09-24 could not tell which link died or why — Amp drops are silent and the app notices ~7 s later by polling. Events posted off-strand avoid the re-entrancy class fixed in amp v2.1.9 (drop inside establish callback).  
**Alternatives rejected:** Logging inside Amp (library policy: no product logging); keep polling (late, reasonless).

---

## K008 — Liveness cadence and failover timing

**Date:** 2026-09-24  
**Status:** Accepted (design) — standby interval to be confirmed by device measurement. Standby (and every call path) hot since pp-cpp-amp v3.5.0 / pp-cpp-mesh v3.1.5: the call's control channel asks for the hot tier while open, so it composes with chat's warm mark on a shared link (amp `docs/KEEPALIVE.md`). Before it, nothing marked a direct standby and it died 5 s after it came up.  
**Decision:**
- **Active path:** kept alive by media plus a control-channel heartbeat (~500 ms); no extra keepalive tier needed.
- **Standby path and relay outer links:** hot keepalive every **10–15 s** (pick after measuring standby battery cost on one Android + one iOS device); keepalive burst on network change / suspicion.
- **Failover:** active path with no heartbeat and no media for **1.5 s** (≈ 3 missed heartbeats) → switch to standby.
- **Reconnect window:** **30 s** of `Reconnecting…` with an empty path set before the call fails.

**Rationale:** During a call the radio is already awake for 20 ms audio frames, so active-path keepalives are free; the battery cost is only on standby. Heartbeat-based silence avoids false failover on mute / Opus DTX. 30 s covers tunnels / elevators better than 20 s.  
**Amendment (2026-09-24, k2):** a keepalive interval only keeps a link alive if it beats the **peer's** ADP liveness window (`kAliveTimeoutMs` 5 s) — the far end of our link is usually a cold inbound link that evicts us after 5 s without RX, whatever tier we hold. Interim product hot keepalive was **2 s**. **Resolved (k1, pp-cpp-amp keepalive v2):** keepalives carry the sender's cadence, the peer widens its window to 5/2 × cadence and echoes, warm/hot links are evicted when silent past it. Product cadences now: **hot 10 s** (reservations / standby — cellular NAT), **warm 25 s** (chat) — `AmpLinkConfig.h`. Standby battery measurement may still tune hot within 10–15 s.  
**Alternatives rejected:** Uniform 5 s keepalive on every call link (standby radio wakeups on cellular); media-silence-only failover (mute ⇒ false switches).

---

## K009 — Relay standby billing: free, capped per account; charge on failover

**Date:** 2026-09-24  
**Status:** Accepted (design)  
**Decision:** A standby reservation is free. Relayed bytes after a failover are billed as brokered relay use (H005 unchanged for media). Abuse control: a per-account cap on concurrent standby reservations, and a standby reservation is valid only while its call is live (released at hangup).  
**Rationale:** Standby costs the relay almost nothing (no media); per-minute quoting would add payment traffic to every call.  
**Alternatives rejected:** Per-minute standby fee; free-up-to-N-minutes (complexity for negligible cost).  
**Cross-link:** [H005](https://github.com/people-post/pp-cpp-mesh/blob/main/projects/media-hop-reachability/DECISIONS.md) brokered relay billing.

---

## K010 — Always bind the mesh socket dual-stack

**Date:** 2026-09-24  
**Status:** Accepted (design)  
**Decision:** Bind the Amp UDP socket to `[::]` with `IPV6_V6ONLY=0` whenever the OS supports it, instead of choosing IPv4-only at startup when no global IPv6 exists. No Amp `Endpoint` socket-swap API.  
**Rationale:** The startup choice breaks a device that starts on an IPv4-only network and moves to IPv6-only cellular (NAT64); a dual-stack socket handles both families, so the choice never needs revisiting after a network change.  
**Alternatives rejected:** Endpoint IO swap + rebind on family change (new Amp API for a case dual-stack removes).  
**Still open:** Verify no code path depends on the IPv4-only bind (advertised addrs, dial-back observed parsing) before switching.

---

## K011 — A lost path with another live link to the peer rebinds quietly

**Date:** 2026-09-28  
**Status:** Accepted (k7)  
**Decision:** When a call's active path is lost with no standby but the peer is still Connected on another link, the glare winner (offerer) migrates the call there immediately; `on_path_lost` (planner Reconnecting, UI `Reconnecting…`) is held for **1 s** and raised only if the call still has no path. The lost path's placeholder is dropped on the reconnect switch — never kept as retiring or standby. A bundle created from the peer's hello takes the complementary role; a local leg joining it stamps its own role.  
**Rationale:** Hard lab (cone NAT, k7 `punch` phase): a simultaneous punch brings up two associations and Amp's dual-dial election drops one after both were published Connected; the call had often bound the loser. k4 recovered in ~20 ms, but through `Reconnecting…` — a visible flap on a healthy call. In 2 of 11 lab runs the recovery waited the full second because neither end drove: the offerer, having joined the bundle the answerer's early hello created, still held that bundle's default answerer role. The placeholder, unbound, resolved by alias to the new link and passed for a live channel-less standby a later failover would have switched onto.  
**Alternatives rejected:** Make only one end dial in a punch burst (Amp) — loses the case where only one direction gets through (symmetric NAT on one side). Debounce `Reconnecting…` in the UI only — the transport would still wait for the bridge's re-anchor instead of using the link it already has.

---

## K012 — Network changes: re-validate links, never probe into no route

**Date:** 2026-09-28  
**Status:** Accepted (k5)  
**Decision:** A platform `NetworkMonitor` (one backend per OS) reports material changes — online, transport, cost, or the fingerprint of the default-route interfaces and their addresses. The mesh owner fans them out: online on a new attachment (or back online) → Amp probes every direct link and drops the silent ones after 2 s (pp-cpp-amp v2.7.0), dial backoffs cleared, reachability re-probed 2.5 s later; calls re-anchor once links settle and a relayed call's upgrade punches start over. Going offline does nothing; a cost / label-only change does nothing yet (k6 consumes it).  
**Rationale:** Links outlived the network they were built on for their liveness window — up to 50 s for a hot link — while calls waited on them. Probing from the new address costs one packet per link, moves the peer's path when the peer can still reach us (the relay link survives a NAT rebind), and turns a dead path into an ordinary drop the k4 machinery already handles. Probing while offline would make every send fail and drop every link at once, destroying links a short outage (elevator, tunnel) would not have killed. The fingerprint covers default-route interfaces only, so local container bridges and VPN-less side interfaces do not look like network changes.  
**Alternatives rejected:** Rebind the mesh socket on change (not needed: dual-stack `[::]`, K010). Tear links down proactively on every change (kills links that would have moved). Poll-only detection (slow, battery) except as the Linux fallback.

---

## K013 — Pair policy from the two classes only; relay standby by `path_add`; relay-side standby admission

**Date:** 2026-09-28  
**Status:** Accepted (k6)  
**Decision:**
- The pair policy is a function of the two mobility classes only (`DecideCallPathPolicy`), so both ends compute the same one from `caps.mobility`. Any Mobile end → no call-start punch (the answerer awaits the offerer's circuit), no upgrade punches, the relay is the **anchor**. Stationary / Unknown pairs punch and upgrade with the relay as **standby**; standby priority low (direct), medium (punched), high (any Unknown or Mobile). The design table's "opportunistic upgrade for a Mobile pair when both are unmetered and not cellular" is **deferred** — metered state is not on the wire, and a one-sided decision would break the symmetry.
- A call Live on a direct / punched path gets a relayed standby from its offerer: a circuit under the call (`PeerReachRequest::exclude_direct` — now truly relay-only: a direct link neither short-circuits nor settles it) added with a new call-media hello type **`path_add`** (the k3 migration handshake; the path becomes the standby, TX does not move). Peers without k6 ignore it; the add times out and the call is unchanged.
- Relays admit standby circuits by the bridge request's optional `standby_priority` against a standby capacity (default 64): low below 50 %, medium below 80 %, high up to 100 %; at most 4 per dialer PeerId (K009's per-account cap, device-scoped — a relay sees PeerIds, not accounts). Primary circuits are never refused for standby load. Circuits are not metered today, so K009's "free standby, bill after failover" needs no billing change yet; standby circuits are marked for when metering lands.  
**Rationale:** Hard lab: a flip under a direct call with a relay standby fails over in 1.5 s with no `Reconnecting…` (2.3 s through re-anchor without one). The UPGRADE phase then caught the path a call just moved onto dying before the old one was released (the upgrade's punched link losing the dual-dial election) — the retiring path was ignored and every re-anchor refused; the call now falls back onto it and takes the election's winner at once (5 of 10 lab runs hit it, all recovered) — and a use-after-free in inbound placeholders keyed by channel id. The standby add surfaced two latent bugs the TX-only escalation shared: the reach coordinator settled `exclude_direct` on the direct link, and Amp's nested establish reported OK for a key connected over ADP without building the nested link (pp-cpp-amp v2.7.1).  
**Alternatives rejected:** `migrate` with a `standby` flag (a peer from before k6 would switch onto the relay instead of refusing); relay-side eviction of low-priority standbys when full (disturbs live calls' fallbacks for a new one — refusal keeps it simple); an account id on the bridge request (leaks identity to relays).


---

## K014 — A hangup says `bye`; a close without it is a lost path; a connected call drops, it never times out

**Date:** 2026-11-07  
**Status:** Accepted (shipped — normative: [CALLS.md § Call media paths](../../docs/architecture/CALLS.md#call-media-paths-11--call-path-resilience))  
**Decision:**
- **Wire, additive:** an end whose call closed on its device sends call-media `{"v":1,"type":"bye"}` on the active path's control channel, then closes the call's channels (`ILiveTransport::HangUp` → `LiveLinkCoordinator::HangUpLink`; `CallDirectPath::StopMeshMedia` picks it when the call's `LiveCall` is closed — a stop of a call still open, a failed connect or a restart, closes without it). Best-effort, no ack; the leg coordinator owns "say bye, then close" — the session workflow writes no frames. Older peers ignore the type.
- **Receiver:** `bye` ends the leg at once (`on_remote_ended`); the call stays as it is (no failure, no `Reconnecting…`) until the peer's `call_leave` ends it as `RemoteEnded`; if none comes within **5 s** (`kPeerByeLeaveGrace`), the bye stands in for it (`ParticipantGone`, group rules included). A `peer_close` / `peer_reset` on the active path of a live call **without** `bye` is a lost path, exactly like a dead link: retiring fallback, standby failover, else the reconnect window with the offerer's re-anchor (`DecideLiveActiveClose`). A media-channel close under a still-open control channel waits **1.5 s** (`kLiveByeAwaitMs`) for that channel's `bye` or close — the media CLOSE is best-effort and can overtake the reliable `bye`.
- **Reporting:** a leg that reached MediaReady and is torn down under the call (reconnect window over, link lost) reports `on_failed` with **`LiveTransportErr::Dropped`**; the connect-health tick has a distinct outcome for a stream gone after connect (`PairHealthAction::Dropped`, after a 2 s grace for the leg's own report) and never calls a once-connected call a connect timeout. A dropped call shows "Call dropped" / "通话掉线了" (`call.status.disconnected`, `call.error.call_dropped`, which replaces `call.error.reconnect_failed`). *Amended 2026-11-09:* `call.error.call_dropped` went (the call screen's `Disconnected` page says it, once); past the transport the drop is carried by code, not by the words "call dropped" — `CallDirectPath::SurfaceDropped` (planner `Dropped`, `direct_report::Dropped`, no connect-failed bookkeeping or `call_connect_give_up`) and a media error of kind `CallMediaErrorKind::Dropped` ([CALLS.md](../../docs/architecture/CALLS.md#call-media-paths-11--call-path-resilience)).
- **Re-anchor** builds its reach with the first connect's policy (`CallDirectPath::ApplyReachPolicy`: pair policy — `exclude_direct` for a relay-only pair, `allow_punch` — and the answerer's H013 advertised relays). A peer releasing its 1:1 stream for the hop (SoftMigrate) closes it without `bye`; a path loss while the call moves onto the hop is the hop's (`YieldsToHop`), not a reconnect.
- **Not done:** redialing when a relay link comes back inside the window ([diag](DIAG-reconnect-and-peer-close-2026-11-06.md) suggestion 1) — the offerer's re-anchor already retries every 2 s for the whole window; revisit only if lab or device logs show it missing a link that came back now that it carries the advertised relays and policy.  
**Rationale:** Device test 2026-11-06 ([diag](DIAG-reconnect-and-peer-close-2026-11-06.md)): `LeaveCall` stops media before `call_leave` goes out on the control lane, so the receiver always saw the media channel's CLOSE first; a MediaReady leg had already finished, so its teardown reported nothing, and the 1 s health tick turned "no stream" into "Mesh connect timeout" → ConnectFailed ("通话已中断") ~0.7 s before `RemoteEnded` arrived. The same terminal reading of `peer_close` made one end's lost path (its `EnterPathLost` closes the channels while the link is up) hang the other end up instead of reconnecting, and a young call left with no media sat `InCall` until the 75 s connect budget. Re-ordering `call_leave` before the stop would not help: it rides another lane (DeliveryOutbox) and can lag the mesh by seconds.  
**Alternatives rejected:** Wait for `call_leave` before closing the media (couples hangup latency to the control lane); keep `peer_close` terminal and add only `bye` (old peers' closes and silence-driven closes would still end calls); end the call on `bye` alone (the control lane stays the authority for the call's end, its group rules and summary — the bye only stands in when the leave is lost); a reason inside the channel CLOSE (amp drops the payload; receivers see `peer_close`).

---

## K015 — A call whose relay is the anchor races the circuit beside the direct dial; the app remembers its last good relays

**Date:** 2026-11-10  
**Status:** Accepted (code landed against pp-cpp-mesh `feat/faster-first-call`; the mesh pin follows its release — normative: [CALLS.md § Mobility and pair policy](../../docs/architecture/CALLS.md#call-media-paths-11--call-path-resilience))  
**Decision:**
- **Race for the anchor pair.** `LivePathPolicy::race_circuit_at_start` (`DecideCallPathPolicy`): true exactly when the relay anchors the call because an end is Mobile (K013); false for Stationary / Unknown pairs, which keep a direct path and dial first, and for a relay-only pair (`RelayOnlyPolicy`: no dial to race). `CallDirectPath::ApplyReachPolicy` turns it into `PeerReachRequest::race_circuit` for a Reach (the offerer); the mesh starts the circuit with the direct dial, and whichever link connects first carries the call — a direct link that lands first still settles it Direct, so a reachable peer loses nothing.
- **The re-anchor races too** (it shares `ApplyReachPolicy`): a call that lost its path is silent until the new link lands, which is when the dial's 12 s matter most. The relay standby (K003) and the TX-only escalation ask `exclude_direct` circuits — no direct dial, nothing to race; the answerer's Await ignores it.
- **Last good relays across restarts.** The app's mesh owner keeps connectivity's one `SetOnRelayChosen` slot — calls set their H011 hook through it (`CallStackDeps::set_on_relay_chosen`; a bench or the call probe without it still takes the slot directly) — and notes every chosen relay in the profile's `LastGoodRelayStore` (pp-cpp-mesh's `mesh/reach/relays/`; pp-cpp-core's `core/people` until pp-cpp-mesh v16.3.0): at most 3 PeerIds, most recent first, `mesh_last_good_relays.json`, saved on a worker (never on connectivity's lane), read at mesh start. The hop policy passes them as `MeshHopPolicy::last_good_relays`, keeping only those still a park target (seed or rendezvous relay: trusted-only and a failed seed probe hold) and not demoted; the park dials them first within each band. Plaintext like `mesh_directory_nodes.json`: relay PeerIds are mesh metadata the mesh needs before any PIN unlock, and they never leave the device.
- **Two bridges at once** inside the circuit is the mesh's (no app change).  
**Rationale:** A report of five iPhone (cellular) ↔ Mac (home Wi-Fi) calls with a VPN at both ends, all relayed: with a live link a call connects in 6–9 s, without one in 30 s or more. Every call without a link spent its first ~9 s on a direct dial that ended `handshake-timeout`, pivoted to the circuit at 12 s, and only then built it — the 10:33 call's media connect was 21.8 s = 8.9 s dial + 9.6 s circuit (its first relay was silent: a 4 s bridge timeout; ~3.2 s when it answers) + 2.3 s. For a pair whose relay is the anchor the direct dial is never kept anyway (no upgrade, K013), so waiting for it bought nothing. The first call after a launch took 71 s: the mesh's sticky R1 lives for one run, so the park walked its seeds in listed order (6 of 8 seed dials timed out). pp-cpp-mesh `feat/faster-first-call` adds `race_circuit`, `last_good_relays` and two bridges at once (PEER_REACH § 5). Expected for the report's 10:33 call: no 12 s before the circuit, and a silent first relay costing well under its 4 s — device check pending.  
**Alternatives rejected:** race for every pair (a Stationary pair keeps its direct path; the circuit would cost a relay bridge for most calls that the dial lands); shorten the dial budget for everyone (a slow but reachable direct path is the one a Stationary pair wants); keep the relay memory in the mesh (the mesh holds no profile data; the app owns the profile's disk); keep it in the profile DB (the mesh owner holds no database; its other memory — directory nodes, node reputation — is small JSON files in the profile, and three ids need no schema); let calls own the memory (circuits are chosen for chat too; the memory is the mesh owner's).

---

## K016 — A call back over the relay after a lost path goes for a direct link again

**Date:** 2026-12-29  
**Status:** Accepted (Hongwei, 2026-12-29; normative: [CALLS.md § Call media paths](../../docs/architecture/CALLS.md#call-media-paths-11--call-path-resilience))  
**Decision:**
- **The upgrade punches start over when a reconnect lands on a relayed link**, as they do after a failover onto the relayed standby: from the offerer, by the pair's policy (a pair with a Mobile end and a relay-only pair do not punch, K013). The TX-only escalation starts none: it left a direct link that carried nothing.
- **An end lets its retiring path go when the peer asks for a move, or a standby, with the number after its active path's.** That number says that the peer is not on the retiring path. A retiring path that is alive has the number just before the active one's, so a peer that went back onto it asks for the active path's own number: that is refused (`path_gen`) and nothing is let go, until this end has gone back too. Where Amp ends the dead direct link for a new one between the two, it goes back at once. Where the dead link stays up, this end stays on it until the abandon time (10 s) and then drops the path the peer is on: both reconnect, and until then the peer does not hear this end. That is as in v1.5.0, and only when the peer loses its direct link while this end still drains the path before it (about 5 s after the switch). Nor is the path retiring at the peer: an end asks only with none of its own.
- **For a move of its own it lets that path go once nothing came on it for 3 s** (`kLivePathActiveSilenceLostMs`), when the peer drove the switch. An end that drove it releases the path first, as before. A peer that went back onto the path is heard on it, so it stays.
- **Why it is needed.** An end that lost its last path has none to release: a peer that had not noticed the loss waits for a `path_release` that never comes, and without this rule answers `busy` until the path's abandon time (10 s), to a direct link and to the next reconnect alike, and makes no move itself, while the link a punch opened dies unused after 5 s.

**The bound:**
- At most **three tries** each time the call lands on a relay, 3 s after it and then 20 s and 60 s after the last miss (`kDirectUpgradeDelaysMs`). Then the call stays on the relay until its path or a network changes.
- They end with the first of: a direct link the call moved onto, the third miss, the path lost, the policy turning against it (an end on mobile data), the call's end. A new landing cancels what the last one left, so there is one schedule at a time and one try under way. A punch that lands but whose link the call does not move onto (the peer refused the move) is one of the three, and the next follows it.
- One try is **one punch request** at the circuit's relay when the offerer dialled the circuit. When the peer did, the offerer does not know which relay carries it: it asks the relays it is parked on (the mesh keeps two), one after another, until one knows the peer. No bridge is asked for a try.
- So a call that lost its path once asks relays for three punches (six when the peer dialled and the wrong relay is asked first each time), over 83 s and the misses' own time (2 to 3 s each). A call that keeps losing its path pays the same per landing at most, and one try when it is lost again within 20 s.
- **What a landing is, and what bounds them.** A failover onto the relayed standby, a quiet rebind onto a relayed link, or a reconnect that ends on one. Nothing here caps them per call. A failover costs no bridge and needs 3 s of silence. When the peer is gone, the call goes back and forth between its two silent paths until their links are given up: a landing about every 6 s, each with its one try (three or four in the lab before the reconnect began, as in v1.5.0). A reconnect asks a relay for a bridge, so there the relay's own admission is the bound past that, and a private relay may set none.

**Older peers:**
- An older answerer refuses a move as `busy` while its path retires. The refusal ends that move alone: the call stays on the relay with its sound, and the next try comes 20 s later, past the 10 s.
- An older offerer tries as it does today: after a failover or a quiet rebind onto a relayed link, never after a reconnect of its own. So when it is the one that moved, the call stays on the relay and lasts (C30); when the peer moved, its first punch brings the call onto a direct link, now that the peer lets its retiring path go (C32).

**Rationale:** Lab C30 and C32: a call between two home-type NATs, one device moving to another network, comes back over the relay. The first punch brings it onto a direct link about 3 s later, with no gap past 1 s, whichever end moved. Without this it stayed on the relay for the rest of the call.  
**A limit, not mended here:** the reconnect dials the peer's old addresses for 12 s before the relay carries the call. A NAT that remembers a datagram nobody inside asked for gives the peer's own ones another port as long as the entry lives, and each punch renews it. On Linux with no firewall in front that is 30 s, and up to a clean-up round more (at most 60 s) when the peer dials several addresses: the port given for one is given for the others until the round removes the expired entry. There the tries at 3 and 20 s miss. The third landed in 10 of 12 lab runs, 83 to 88 s after the call was back (C31). In the other two the call stayed on the relay with its sound; in the one looked into, the old port was still given. A router that drops such datagrams, as a home router's firewall does, keeps no entry: there the first try lands (C30, C32).  
**Alternatives rejected:** keep punching for the whole call (three misses say that this pair's NATs let none through; a network change starts them over); space the punches past the entry's life (every other call would wait longer for its direct link); a `path_release` from the end that reconnected (it has no path of its own to name; K017 has it name its peer's).

---

## K017 — Every reconnect races the relay beside the direct dial

**Date:** 2026-12-29  
**Status:** Accepted (Hongwei, 2026-12-30; normative: [CALLS.md § Call media paths](../../docs/architecture/CALLS.md#call-media-paths-11--call-path-resilience))  
**Decision:**
- **A re-anchor asks for the circuit together with its direct dial, for every pair** (`MeshReachRequest`, `LivePairReachCase::Reanchor`). K015 did so for a pair with a Mobile end alone. The first connect stays as K015 has it: a pair without one dials first.
- **The first link up carries the call.** A direct link that lands later takes the call over: the dial that is still out, then K016's punches.
- **An end that comes back onto a relayed path releases the one its peer left for it**: `path_release` with the number just before the new path's, at the peer's first heartbeat on the new path. The peer took the new number as the one after its own path's, so that is the path it left. An end that lost its last path has none of its own to release, and its peer waited for one: until the abandon time (10 s), or for 3 s of silence (K016). The message and what a peer does with it are as they were, in older releases too. Onto a direct path nothing is released: there the number of the next move does it (K016).
- **The raced circuit asks as a call's own path, with no standby priority.** It carries the call until a direct link does. A relay that keeps few standbys refuses those first, and a refusal here would bring the dial's 12 s back.

**What it costs a relay:**
- **Direct dial first:** the circuit is up as well, and becomes the pair's standby at 5 s without another request. One bridge, as without the race, where the pair asks for its standby then.
- **Circuit first:** one bridge. The relay carries the call from about 0.2 s after the reconnect began until a direct link lands. Without the race it carries nothing while the dial runs, 12 s at most: so where a direct link lands the race adds **at most 12 s of relayed call per reconnect**. Where none lands (a pair with a Mobile end does not punch, and some NATs let no punch through) the call stays on the relay for its rest, with the race or without.
- **The peer is gone:** two bridge requests in the 30 s window, as without the race.
- **The relay refuses:** one more request (the reach's own second one). The dial goes on beside it for the whole 30 s window, and the call comes back when it lands, as without the race (C33, C36). The mesh redials a raced reach until its deadline (pp-cpp-mesh v16.12.0).
- **The standby is outside K003's order.** Before, a reconnected pair whose direct dial landed asked for its standby with its priority, and a full relay could refuse it. Now every call that reconnected may hold its standby as a bridge without a priority, which the relay neither refuses for its standby limits nor counts among them, as one kept from a relayed first connect. What bounds those are the relay's totals: 32 bridges per dialer and 4096 in all (pp-cpp-mesh `kCircuitMaxTunnelsPerDialer`, `kCircuitMaxTunnels`).

**Older peers:** the race itself changes nothing on the wire, and the release is a message they know. The end that reconnects races, whatever the other runs; an older end that reconnects dials first, as today. With the release, an older peer that never noticed the loss goes onto a direct link as soon as the first punch lands, whether it is the one that punches (C32) or the one asked (C30): without it, one that punches would keep the call on the relay after the race, and one that is asked answers `busy` until its path's abandon time, and goes direct at the second try, 20 s later.

**Limit: the peer may hold a dead path as its standby** (one that runs K018 mostly does not). It keeps the released path when it has no other standby and the path's link still counts as up:
- A direct path, until the first punch lands and the relayed path takes its place (seconds: C30, C32).
- A direct path with no punch to come (a pair with a Mobile end, C23), or a relayed one over another relay (read in the code, not run): until its link is found lost, 2.5 keepalive intervals after its last word, which is 25 s at a call's 10 s interval.

A failover onto it in that time finds nobody, and the call reconnects from there. If the dead path is a relayed one and the call goes direct meanwhile, the peer takes no new standby until then. Without the release the same path waits as the retiring one, 10 s at most.

**Not covered:** a group call, whose members reconnect to its relay with no direct dial before it.

**Rationale:** a call that lost its path is silent until the next link lands. A device that moves to another Wi-Fi or wired network, behind a NAT its peer's old address does not pass, waited out the dial. Lab, seconds until both hear each other again, four runs each:

| Case | Dial first | Raced |
|---|---|---|
| C22: the caller moves, both behind home NATs | 15.8 to 15.9 | 4.0 |
| C24: the called device moves | 6.7 to 6.8 | 3.9 to 4.1 |
| C29: the direct way opens 4 s after the change | 5.2 | 3.7, on a direct link 0.5 to 0.6 s later |
| C28: the direct dial lands at once | 3.6 to 3.7 | 3.6 to 3.7 |
| C33: C29, the relay refuses | 5.2 to 5.3 | 5.2 |
| C36: the relay refuses, the direct way opens 20 s after the change | 22.7 to 22.8 (2 runs) | 22.6 to 22.7 (7 runs) |

About 3 s of each are the old links' loss and the wait for the new network to settle (K012). Then to a direct link: 2.4 to 2.7 s after the call is back, with an older peer on either end too (C30, C32).  
**Alternatives rejected:** race only at the end that moved (the other end cannot tell a lost network from a moved peer, and is as silent); a shorter dial budget for a reconnect (a slow direct path would be given up too soon, and the wait, though shorter, stays); the pair's standby priority on the raced circuit (above); a release onto a direct path too (the peer would keep the released path as its standby, and refuse the relayed one this end adds next).

---

## K018 — A released path that was silent is not kept as the standby

**Date:** 2026-12-30  
**Status:** Accepted (Hongwei, 2026-12-30; normative: [CALLS.md § Call media paths](../../docs/architecture/CALLS.md#call-media-paths-11--call-path-resilience)). Narrows the limit K017 states  
**Decision:** An end that gets a path back by a release (`path_release`, or its ack) keeps it as the standby only if the path was alive when the end left it: the peer had been heard on it within the 1.5 s after which a silent path fails over (`kLivePathActiveSilenceFailoverMs`), or is heard on it after the switch. Else the path is let go at once, and the place is free for a relayed standby.
- **Measured at the switch, not at the release.** A release comes 1 to 5 s after the switch (`kLivePathRetireAfterSwitchMs`, `kLivePathRetireAtMostMs`), and both ends send on the new path from the switch on, so a good path is as silent as a dead one by then.
- **Heard means heard.** A failover onto a path starts its silence over, so that the path gets its time to answer. That does not count here: an end may fail over to its relay and back onto the dead path before its peer returns (C23).
- **Only with a peer that heartbeats**, as a failover for silence.

**Older peers:** nothing on the wire changes. The rule is the holding end's own, so it helps an end that runs it, whatever its peer runs; an older end keeps the path as K017 says.

**What it costs:** a live path whose words were all lost for 1.5 s before the switch, or a standby that was made active and left again before its peer was heard on it (a standby speaks every 10 s), is let go too. The call then has no standby until the next one is added.

**Limit:** a peer back within 1.5 s of its last word leaves a path that does not count as silent: it is kept, as before, until its link is found lost.

**Lab** (two runs each of C22, C23, C24, C30, C32): the dead path is let go at the release in all ten, the call is back 4.0 to 4.1 s after the change, and direct again 2.5 to 2.7 s later where a direct link lands, as without this rule. The live relayed paths released in the same runs stay as standbys. Beside v1.5.0 on either end (C22, C30, C32) the call comes back as before, and the older end keeps the path. The second cost above was looked for and not seen: in two calls whose direct way was cut and opened again ten times each, for 0.5 to 6 s, no live standby was let go. A plain failover and the way back swap the two paths, with no release.  
**Alternatives rejected:** drop what is silent for 3 s at the release (drops live paths, above); drop any path not heard since the switch (the same); a probe on the released path before it is kept (a wait and a message, for a path that has already said nothing).
