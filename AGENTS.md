# Agent guide for pp-cpp-realtime

Read the [common agent guide](https://github.com/people-post/pp-specs/blob/main/agents/COMMON.md) first. This file adds
what is specific to this repository.

## What this repository is

The realtime plane: `live` (one live media session between people, over a direct link or a relay) and `calls` (1:1 and
group calls on it). Each is `modules/<name>/`, included as `"<name>/…"`, in namespace `pp::<name>`. It knows no
conversations: what calls need of a chat, a group, message delivery, storage or a price is asked through ports calls
own, which the product answers. It holds no storage and no words: the product fills the store ports, and its catalogs
hold the text the modules name by key. In pp's dependency graph it stands beside the records, on reach (pp-specs
`programs/dependency-graph`, DG014).

## What it builds on

All pinned in `cmake/PpPins.cmake`:

- pp-cpp-core: base, people, payment, net;
- pp-cpp-mesh and pp-cpp-amp: the mesh host, the relays, the links;
- pp-cpp-mesh-types, pp-cpp-crypto, pp-cpp-common: the mesh's vocabulary, keys, the runtime;
- pp-cpp-media: the devices, codecs and media engine; its types alone with `PP_HEADLESS`. A change to media is made
  there;
- pp-specs: the shared contracts' frozen vectors, for tests;
- pp-cpp-third-party: googletest, for tests, and the Opus that media takes.

Nothing of a chat, a group or a message's delivery: a new dependency is a design decision, not a build change. No
third-party code is vendored here (pp-specs cpp-source-layout CS023: `third_party/UPSTREAM.json`,
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md), changed together).

## Docs

- [README.md](README.md): the modules, their targets, using them, "Versions".
- [docs/architecture/CALLS.md](docs/architecture/CALLS.md): the call domain as it holds now; read it before any call
  change. Each module's `docs/README.md`, and live's paths:
  [LIVE_PATHS.md](modules/live/docs/LIVE_PATHS.md).
- [docs/architecture/OWNERSHIP.md](docs/architecture/OWNERSHIP.md): this repository's list under the shared lifetime
  rules (who captures raw self through `pp::Lifetime`).
- [docs/BUILD.md](docs/BUILD.md) (options, CI, sanitizers, checks) and [docs/RELEASE.md](docs/RELEASE.md).
- `projects/`: [the list](projects/README.md); each with its `DECISIONS.md` and `CURRENT_STATE.md`.
- [tools/lab/README.md](tools/lab/README.md): the lab, real sockets and older builds.

## Build, test and checks

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build
ctest --test-dir build -j -LE membership-full --output-on-failure
ctest --test-dir build -L '^capability:<name>$'   # one module's tests
python3 scripts/check/check_module_edges.py && python3 scripts/check/check_text_keys.py
./scripts/check/check_platform_ifdefs.sh && ./scripts/check/check_owner_runners.sh
./scripts/check/check_core_cmake_copies.sh && ./scripts/check/check_common_cmake_copies.sh
./scripts/check/check_private_infra.sh --self-test && ./scripts/check/check_private_infra.sh
./scripts/check/check_format.sh                    # clang-format 23.1.5; --fix to format
python3 scripts/check/check_third_party_notices.py # pp-cpp-common's copy, unchanged
python3 scripts/check/check_log_text.py            # pp-cpp-common's copy, unchanged: ids via LogId, addresses via LogAddress
```

These checks are CI's lint job, with the module floors and media's interface, which need a configured build
([docs/BUILD.md](docs/BUILD.md#checks)). A draft pull request builds the Linux job alone and reports `draft`; a PR
marked ready (or a draft labelled `ci-full`), a manual run and a push to `main` build every platform, the phones, the
sanitizers, the fuzz target and the consumer, and report `required`. `ctest -L membership-full` is the larger seeded set
of the membership bed, which CI leaves out: run it when you change who is in a group call.

## Rules here

- **Module edges.** `live` includes nothing of `calls`; both include only what is below them and the pinned libraries
  (`check_module_edges.py`), and of pp-cpp-media only its public surface (`check_media_interface.py`). A consumer may
  include a module's `types/`, `testing/` (from tests) and what its `interface.txt` names (`[testing]`: from tests); a
  change there that breaks it is a major version.
- **Only a hub's runner posts, schedules or waits** (`check_owner_runners.sh`). A hook that may run after its owner is
  gone goes through `pp::Lifetime`, and its owner enters [the list](docs/architecture/OWNERSHIP.md) in the same pull
  request.
- **The wire holds against released builds:** call signalling, the live session, the live paths. A behaviour change on
  the wire gets a run between versions in the lab (`tools/lab/run.sh --old-node <older node>`, the scenarios in
  `VERSIONS`).
- **What the ports carry is met by real chats elsewhere:** a change to `ICallConversation`, `ICallChats` or
  `CallGroupCopy`, or to what calls make of the answers, needs the run [docs/RELEASE.md](docs/RELEASE.md) names.
- **The golden traces** (`call_live_sim_test`; `PP_UPDATE_LIVE_TRACES=1` rewrites one, and the rewrite is part of the
  review) and the lab scenarios go with a change to calls or live.
- **A timing failure stops the work until its cause is named:** no run again first, and no longer limit instead of a
  cause. No test bounds a wait by wall time.
- **MSVC Release:** a `consteval` value built with `?:` that mixes a call and a literal crashed the compiler; use plain
  returns. A raw string that holds a backslash is named outside a test macro.
- **A log line is written as if it will be sent** (pp-specs cpp-source-layout CS029, CS031): never a secret or content;
  an account, device or peer id through `pp::logging::LogId`, an address through `LogAddress` (`common/LogText.h`).
  `check_log_text.py` sees ids by their names; an id under another name (`inviter`, `guest`, a peer's key,
  `account_id`, a `*_device`) still goes through `LogId`. So does a call id, under any name (`call_id`, a live or media
  `session_id`, an audio holder).
- **Hot files** (`CallStack`, `CallDevice`, `LiveSession`): one pull request at a time; merge `main` in rather than
  rebase.
- **Text here names nothing above these modules:** not the libraries or products that use them. Messages and project
  notes from before v1.0.0 stay as they were written.

## Common tasks

| Task | Where to look |
|------|---------------|
| A call's life, its members, its key | `modules/calls/hub/`, [docs/architecture/CALLS.md](docs/architecture/CALLS.md) |
| Who is in a group call | `modules/calls/hub/tests/call_membership_bed_test.cpp`, `projects/membership-convergence/` |
| A live session (calls or a data-only product) | `modules/live/hub/`, `projects/live-sessions/`, `projects/live-products/` |
| The paths of a pair, a relay seat | `modules/live/transport/`, [LIVE_PATHS.md](modules/live/docs/LIVE_PATHS.md) |
| What a product gives calls | [modules/calls/README.md](modules/calls/README.md), "The host contract" |
| Audio devices, codecs, the media engine | [pp-cpp-media](https://github.com/people-post/pp-cpp-media) |
| A lab scenario | `tools/lab/README.md`, `projects/comms-lab/` |
| Release | [docs/RELEASE.md](docs/RELEASE.md): version bump last, tag the green merge commit |
