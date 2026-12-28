# Ownership and lifetime

**Tier:** architecture

The rules for who may destroy what are one convention across the C++ repositories: [pp-specs cpp-source-layout § 12
"Ownership and
lifetime"](https://github.com/people-post/pp-specs/blob/main/programs/cpp-source-layout/README.md#12-ownership-and-lifetime)
(CS024). This page holds what § 12 leaves to each repository: the list under its rule 7, and what looks like it belongs
there but keeps to other rules.

A new owner that captures its raw `this` through `pp::Lifetime` in work that may outlive it enters the table in the pull
request that adds the capture.

## Owners that capture raw self through `pp::Lifetime` (rule 7)

| Owner | Ticket | What it posts or binds | Cancelled by |
|-------|--------|------------------------|--------------|
| `live::SignalingPunchExchange` (`transport/`) | `alive_` | a punch burst's end, on whichever thread it ends | the destructor, `InvalidateAndWait` |
| `calls::CallStack` (`hub/`) | `inbound_life_` | not queued: the question "does a call go on here", which whoever carries call control may ask after the unbind | `UnbindCallControlInbound` (a new bind of the stores, `Shutdown`), `InvalidateAndWait`, before the stores it reads go |

`calls::CallStack` has a second ticket that captures no raw self: `chrome_self_` binds the chrome refresh posted to the
UI thread (a copy of the app's callback). The destructor, the reset of the sessions and `Shutdown` invalidate it, so a
queued refresh never runs after them.

## A ticket borrowed from below

pp-cpp-mesh's `MeshConnectivity` owns the ticket for the objects a mesh stop replaces (`ObjectsToken`,
`ObjectsSnapshot`); the list it belongs on is the mesh's. `live::LiveHopRelayDeps::objects_alive`
(`live/hub/LiveHopRelayDeps.h`; [CALLS.md](CALLS.md), A2) carries it into work live queues, so the work does nothing
once a stop replaced those objects.

Where the rules show up in checks: `check_owner_runners.sh` keeps posting, scheduling and waiting to a hub's runner
([AGENTS.md](../../AGENTS.md)).
