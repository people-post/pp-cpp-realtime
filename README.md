# pp-cpp-realtime

People Post's realtime plane: live media sessions between people, and 1:1 and group calls on them. It finds a path
between the devices (a direct link, a circuit, or a seat on a media relay), moves to a better one while people talk,
holds the session's keys, and says who is in and who can be heard. It knows no conversations: the chat a call lands in,
a group's members and the delivery of a call's messages are ports the product answers.

It builds on [pp-cpp-mesh](https://github.com/people-post/pp-cpp-mesh) and
[pp-cpp-amp](https://github.com/people-post/pp-cpp-amp) (reach, relays, links),
[pp-cpp-media](https://github.com/people-post/pp-cpp-media) (devices, codecs, the engine),
[pp-cpp-core](https://github.com/people-post/pp-cpp-core) (people, keys, the runtime's base) and the libraries below
them.

## What is in it

| Module | Holds | Builds on |
|--------|-------|-----------|
| `live` | the live session: its participants, roles and signals, the paths of a pair and the relay seat, the frames' keys, the data track | core, pp-cpp-media's types |
| `calls` | 1:1 and group calls: vocabulary, control messages, stores' ports, the call stack, the ring | live, pp-cpp-media |

| Target | What |
|---|---|
| `pp_live_hub` | the live-session engine (`LiveHost`, `LiveSession`): all a product without calls needs, with or without media's devices |
| `pp_calls_hub` | the call stack and its UI backend (`CallStack`, `CallUiBackend`) |
| `pp_live_testing`, `pp_calls_testing` | for tests: a simulated network, relay and engine; in-memory stores, fakes and a bed of devices in one group call |

Each module is `modules/<name>/`, included as `"<name>/…"`, in namespace `pp::<name>` ([pp-specs
cpp-source-layout](https://github.com/people-post/pp-specs) CS001, CS006): `types/` (vocabulary and ports), the module
root (its logic), `hub/` (what owns its runtime), `testing/` (its test kit). What a consumer may include is `types/`,
`testing/` (from tests) and what the module's `interface.txt` names ([live](modules/live/interface.txt),
[calls](modules/calls/interface.txt)); anything else may change without notice.

The modules hold no storage and no words: a product fills the store ports, and its catalogs hold the text named by key
(`text_keys.txt`). What it gives calls: [modules/calls/README.md](modules/calls/README.md), "The host contract".

`tools/lab` runs calls and live sessions on real sockets, behind NATs, and between this build and older ones:
[tools/lab/README.md](tools/lab/README.md).

## Build

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build -j -LE membership-full --output-on-failure
```

Linux, macOS and Windows build and test; iOS and Android build. Linux needs SDL's development packages, and for real
devices PulseAudio, ALSA and libva: [docs/BUILD.md](docs/BUILD.md), with the options, the sanitizer builds and the
checks. The tests need no microphone, speaker, camera or screen.

## Consume

Pin a release tag (do not track `main`), then either add the root and link `pp_live_hub` or `pp_calls_hub`
([docs/BUILD.md § Inside another project](docs/BUILD.md#inside-another-project)), or, in a build that already has
pp-cpp-core's capabilities, the mesh and Amp:

```cmake
include(PpRealtime)               # this repository's cmake/ on the module path, after pp-cpp-core's
pp_realtime_add_modules(calls)    # with live below it
```

## Docs

The calls' architecture: [docs/architecture/CALLS.md](docs/architecture/CALLS.md); who captures raw self through
`pp::Lifetime`: [docs/architecture/OWNERSHIP.md](docs/architecture/OWNERSHIP.md); each module's `docs/README.md`; the
projects, each with its decisions and current state: [projects/](projects/README.md).

## Versions

- **v2.7.1**: on pp-cpp-common v1.19.0, pp-cpp-mesh v16.39.1, pp-cpp-amp v10.5.1 and pp-cpp-core v9.7.2. Takes the four
  libraries; what calls say to each other, and when, stays as in v2.7.0. A host that pins pp-cpp-common itself pins
  v1.19.0 or newer.
- **v2.7.0**: on pp-cpp-mesh v16.38.1, pp-cpp-amp v10.5.0 and pp-cpp-core v9.7.1. A hello for a call that is over on the
  device it reaches is told so (`ended`), when it comes from someone who was in that call: a call of two then ends, and
  in any other call that attempt alone. A later attempt's wait for the caller's link is a sum of what the caller may
  still take. New in live: `LiveInboundPorts::session_over`, `LiveInboundReply::RejectOver`,
  `LiveTransportErr::OverThere` and `LivePairConnectParams::session_over`; unset, a host says and hears `rejected`.
- **v2.6.0**: on pp-cpp-mesh v16.38.1, pp-cpp-amp v10.5.0 and pp-cpp-core v9.7.1. Who a call takes a direct pair from:
  by the row here of the account the device belongs to, and by this device's copy of the group's list (CALLS.md, "The
  direct pair's doorway"). A host with sessions of its own may answer `LiveInboundPorts::may_take` for them; unset,
  everyone is taken. Nothing new on the wire.
- **v2.5.0**: on pp-cpp-mesh v16.38.1, pp-cpp-amp v10.5.0 and pp-cpp-core v9.7.1. A call's media keys go when the call
  is over for this device: a call of two's at its end, a group call's a day after its end or after this device left it.
  A store answers two new questions for it, each with a default: `ICallMediaKeyStore::KeepOnly` and
  `ICallSessionReader::ListGroupCallsEndedAfter`; without them every key stays, as before. Nothing new on the wire.
- **v2.4.0**: on pp-cpp-mesh v16.38.1, pp-cpp-amp v10.5.0 and pp-cpp-core v9.7.1. In a 1:1 call an attempt that ends
  before media is ready is the end of that attempt alone: the connect goes on with its next one, after 1.5 s, or at once
  (twice at most) on the link that stands when the attempt's own link went. A reach that fails ends the connect, and a
  hang-up ends the call at once, as before. `LivePairCallbacks::on_failed` before media was ready says no more than that;
  `ILiveRelayPathHost::HoldsRelayAddr` answers false by default. Nothing new on the wire.
- **v2.3.0**: on pp-cpp-mesh v16.37.0, pp-cpp-amp v10.4.0 and pp-cpp-core v9.7.1. An IP address of a relay that only a
  participant states is booked behind what this device holds for it, for one quote or attach. While it rings, the relay
  an invite names is asked only for a caller inside the Direct connections audience; a product that gives calls no gate
  has nobody inside it. New: `CallNodePorts::in_direct_audience`, `MediaRelayAttachRequest::hop_multiaddr_stated`,
  `ILiveRelayPathHost::HoldsRelayAddr`; `LiveHopPlanning::ProbeInvite` takes the inviter and whether they are inside.
  Nothing new on the wire.
- **v2.2.0**: the joins of a call are ordered by a count: who lets someone in stamps their join above every stamp seen in
  the call. A ring, a missed group call and a call the audience setting drops are of when the invite came by this
  device's clock, less how long the relay says it held it; `BlockedCallInvite::created_at_ms` is always set. New:
  `CallSessionLogic::InviteMadeAtMs` and `kLatestStatedMs` (`calls/CallTypes.h`). Nothing new on the wire.
- **v2.1.1**: an address is registered for a relay when it is a whole one that names that relay; a contact's row only
  ranks it. No API change, nothing new on the wire.
- **v2.1.0**: on pp-cpp-mesh v16.33.1, pp-cpp-amp v10.0.2, pp-cpp-core v9.6.0 and pp-cpp-common v1.18.0. Where this
  device listens, which the relay ranking goes by, is read from the mesh at each ranking: `LiveHopRelayDeps` gains
  `resolve_local_listen` and `LocalListen()`. Nothing new on the wire.
- **v2.0.1**: a time or a length read from a call message is held to a range: 0 to the end of the year 9999. No API change,
  nothing new on the wire.
- **v2.0.0**: a call takes its peer for the device its messages came from. The host says which:
  `InboundCallControl::from_device`, the PeerId of the device whose key signed the message (`calls/CallControl.h`); a
  host that does not say it does not build. A PeerId or an address of another device in a message is not used, and a
  punch answer counts only from the participant the offer went to. PeerIds learned from calls stay in memory. With
  *Trusted relays only*, the trusted devices are those the address-disclosure policy lists as Friendly
  (`LiveMeshNetwork::Deps::address_disclosure`). On pp-cpp-core v9.5.0. Nothing new on the wire.
- **v1.12.1**: a call reaches its peer by its PeerId. Without one it waits, to the connect's give-up time, for the peer
  to arrive or for its PeerId; later moves skip their turn, which counts as no attempt. In a group call, a probe round in
  which a device's PeerId is not known concludes nothing. No API change, nothing new on the wire.
- **v1.12.0**: on pp-cpp-mesh v16.29.0, pp-cpp-amp v9.30.0 and pp-cpp-core v9.3.0. The mesh's own reaches toward a
  person's device follow the host's "Direct connections" audience, asked by PeerId. A reach refused for it is named
  `outside_audience` in the call's diagnostic line. No API change, nothing new on the wire.
- **v1.11.0**: each step of a call's reach asks the "Direct connections" audience where the step is taken: every attempt,
  a signalled punch, a group's member probe and an upgrade. New `CallStack::OnAddressDisclosureChanged()`: the app calls
  it after it published a new audience, and the active call's policy is judged again; a link that is up stays.
  `ILiveReachCarrier` gains `PairParticipantAt`. Nothing new on the wire.
- **v1.10.1**: a guest of a group call takes no loopback address, and no private one written as IPv6, for the group's
  relay from anyone else: it dials the address its own device has for that relay, or does not dial (V035). No API change,
  nothing new on the wire.
- **v1.10.0**: a person's own nodes, owned or registered at, can carry their group calls (V071). The app gives them in
  `LiveMeshNetwork::Deps::list_own_nodes` (`LiveOwnNode`), optional and answered from memory. The owner of a group call
  asks its relays for a quote while it rings, takes no seat then, and tries one that failed after the rest. New text key
  `call.error.hop_out_of_reach_here`. Nothing new on the wire.
- **v1.9.1**: a guest of a group call asks the address rule (V035) on every way it comes to the group's relay: when it
  joins, when it accepts an invite to a call on a relay already, and when the owner moves the group. A guest that may not
  dial the relay leaves its seat, dials nothing and reports to the owner. No API change, nothing new on the wire.
- **v1.9.0**: in a group call, a guest dials a relay at a private address when the person set that relay on the device:
  at the address set there, never the one named, and only in the device's own subnet (V035). `LiveHopRelayDeps` gains
  `own_relays`, which `LiveMeshNetwork` fills from the settings. Nothing new on the wire.
- **v1.8.0**: on pp-cpp-mesh v16.22.0 and pp-cpp-amp v9.28.0. A relay that did not answer in the last 5 minutes goes
  after the others and before those held down, also where nobody outside is heard. A device is a relay for group calls
  only while its mesh serves as one. `LiveHopRelayDeps` gains `reach_unanswered`, `serves_media_relay` and
  `MayHostHop()`; nothing new on the wire.
- **v1.7.5**: a guest of a group call whose device may not dial the relay's address says so to each attach of the owner, so
  the owner's retries run out and the guest is told why within seconds (V069). No API change, nothing new on the wire.
- **v1.7.4**: when the third person of a group call goes again before the group has its relay (refused, or by their own
  word), the two others, whose direct link still carries them, wait for no relay: their call reads Live at once. A pair
  that is on its relay stays there. No API change, nothing new on the wire.
- **v1.7.3**: a group call forms on the relay in the room it is in: an accept calls that relay unreachable only if this
  device is still not confirmed on its LAN when the accept goes out. The owner does not move the group to a named relay
  that it cannot take itself, and answers whoever waited for a move when it ends. No API change, nothing new on the wire.
- **v1.7.2**: a group call ranks a relay that the mesh holds down after every other one. No API change, nothing new on the
  wire.
- **v1.7.1**: an end that gets a path back from its peer keeps it as the standby only if the peer was heard on it in the
  1.5 s before the call left it, or since (K018).
- **v1.7.0**: a 1:1 call that lost its last path asks for the relay together with the direct dial, for every pair, and goes
  on over the first that lands (call-path-resilience K017). The end that came back over a relay releases the path its peer
  left for it, with the `path_release` that earlier releases know. No API change, no new message on the wire.
- **v1.6.0**: takes pp-cpp-mesh v16.12.0. A reach that dials the peer and its relay side by side goes on redialling after its
  punch, until its deadline: a 1:1 call with an end on mobile data tries for its whole 30 s reconnect window. No
  relay-chosen split in this mesh. No API or wire change here.
- **v1.5.2**: a 1:1 call that came back over the relay after a lost path goes for a direct link again, three tries each time
  it lands on a relay (call-path-resilience K016). An end lets its retiring path go for the peer's next move, and after
  3 s of silence on it for its own. No API change, nothing new on the wire.
- **v1.5.1**: a group call's caller moves its sound onto the relay, and hears the others there, also when the roster that
  has the third member in arrives before that member's `CallAccept`. No API change, nothing new on the wire.
- **v1.5.0**: takes pp-cpp-mesh v16.10.1, which lists the machine's network interfaces off the thread that carries the
  sound, so a slow listing no longer holds the sound up (no relay-chosen split in this mesh). While a mesh host runs, the
  functions of its `Reachability.h` read a listing at most about 5 s old, or the one from the last network change. No API
  or wire change here.
- **v1.4.1**: a 1:1 call finds its path again after its two ends lost different ones, as when a device changes networks:
  an end without a path follows its peer's path number, and one refused for its number offers the next of each path it
  held. It meets a peer of an earlier release too. No API change and no new message. Not yet run on a phone: in the lab
  only (C22).
- **v1.4.0**: takes pp-cpp-amp v9.21.0 and pp-cpp-mesh v16.9.0, which move together (no relay-chosen split in this mesh).
  A link that is let go of stays for a cold window from then, so the last data sent on it, such as a call's end, goes
  out. Labs run one at a time on a machine (`tools/lab/run.sh`). No API or wire change here.
- **v1.3.0**: a fuzz target for each decoder of live and calls (docs/BUILD.md). A number or a length its field has no room
  for is refused, never cut; a punch's window is at most 10 s. Nothing a released version sends is refused.
  `live/testing/FuzzChecks.h` is new, for tests.
- **v1.2.0**: in a group call, a person's own attach (they have their seat on the call's relay) is their join, on a
  device no roster has told of them (membership-convergence MC003 8); one they sent before their last leave is not. Only
  the device that takes the attach needs this version. Takes pp-cpp-media v1.0.2. The test bed's `Check` gains
  `but_never_told`, its switchboard's `SeedDrops` `by_link`.
- **v1.1.0**: in a group call, an answer that did not come to who rang is asked for and sent again
  (membership-convergence MC003 7). Both devices need this version: with an older one at either end, or with every ask or
  answer lost, a call that waits for that answer to move onto its relay does not settle. `CallSessionQueries.h` gains
  `JoinedWithoutTheirAccept`; the test bed's switchboard rules gain `after`.
- **v1.0.0**: live, calls and the lab as they were in pp-cpp-comms v0.95.0, the repository they came from (pp-specs
  `programs/dependency-graph` DG014), with their history: the same include paths, names, targets and behaviour. The
  build's own helpers and options have this repository's name (`PpRealtime*.cmake`, `PP_REALTIME_*`), and so has the
  lab's node. A build cannot hold both copies.

Releases are tags on `main`: [docs/RELEASE.md](docs/RELEASE.md). Changes land by pull request, with the `required` check
and one approving review; [AGENTS.md](AGENTS.md) has the rules for changes, and `.github/CODEOWNERS` the reviewers.

## Licence

[MIT](LICENSE). This repository carries no third-party code; whose notices cover what it builds on:
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
