# Projects

The design projects of live and calls. They came with the modules from pp-cpp-comms (DG014), where the records' projects
stay. Each keeps its `README.md`, `DECISIONS.md` and `CURRENT_STATE.md`; what they say of steps and versions before
v1.0.0 is as it was written there.

| Project | What |
|---------|------|
| [live-sessions](live-sessions/) | One live-session engine in the `live` module that calls and broadcast compose |
| [live-products](live-products/) | A product outside this repo on the engine; keys, the group's relay and in-session signals move into live |
| [p2p-av-calls](p2p-av-calls/) | Voice-first call media on the mesh |
| [call-path-resilience](call-path-resilience/) | Calls survive link and network changes; the mobility-aware path policy |
| [calls-through-live](calls-through-live/) | Calls ask the network only of `live`, in live's words; path and hop choice are the live session's (done) |
| [media-client-layers](media-client-layers/) | Neutral reach, relay-attach, pipeline and device layers; broadcast as a sibling of calls |
| [membership-convergence](membership-convergence/) | Group and call members agree on who is in; a mismatch heals, nobody is dropped silently |
| [comms-lab](comms-lab/) | Calls on real sockets, NATs and time, and between versions: the lab in `tools/lab` |

How a call's audio stays right when the OS or the hardware takes, breaks or holds it is pp-cpp-media's project
[audio-resilience](https://github.com/people-post/pp-cpp-media/tree/main/projects/audio-resilience).

The calls' architecture: [docs/architecture/CALLS.md](../docs/architecture/CALLS.md).
