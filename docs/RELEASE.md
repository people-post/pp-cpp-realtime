# Releasing pp-cpp-realtime

A library: it releases tags, nothing else. Every PR lands on `main` (merge commits; the `required` check of
[build CI](../.github/workflows/build.yml) and one approving review).

A release is the last commit of the feature PR it releases, `release: vX.Y.Z`: it moves
`project(pp-cpp-realtime VERSION …)` in `CMakeLists.txt` (both lines), so the tag's tree says its own version. No
separate bump PR. Once every check of that PR has passed, its merge commit is tagged (annotated), without waiting for
main's build:

```sh
git tag -a vX.Y.Z <merge commit> -m "pp-cpp-realtime X.Y.Z"
git push origin vX.Y.Z
```

**Semver on the modules' public surface:** their `types/`, `testing/`, and what each `interface.txt` names, by path,
name and meaning, with the targets and options of [BUILD.md](BUILD.md). A change that breaks a consumer's build is a
major; additions are minors; fixes that change no surface are patches. `testing/` and the `[testing]` sections are held
to the same, but for a consumer's tests and test tools alone: its product code that includes them has no promise.
Both modules' public headers carry pp-cpp-media's types: a major there is a major here. The first is `v1.0.0`.

**Calls against real chats and groups.** Nothing here answers calls' ports with a real chat, so this repository's tests
do not show a call meeting one. The product that joins them has that run: the joins' tests and the calls in a group
whose list changes, against a named ref and commit of each repository, started by hand. It is due before a release that
changes

- the ports between calls and the chat (`ICallConversation`, `ICallChats`, `CallGroupCopy`), or
- what calls make of the answers: who is a member, a member's standing, which copy of the list a device holds.

Its result is written into the release's pull request (pp-specs `programs/dependency-graph`, DG014's 4). A new kind of
call message needs more than this repository: whoever carries it lists each kind, and refuses one it does not know. It
is released here first, then there, then in the product (DG014's 5).

**Between versions:** a change of what calls or live put on the wire, or of when, is run in the lab against the last
release's node before the tag (`tools/lab/run.sh --old-node`; [the scenarios](../tools/lab/README.md)).

**Pins:** this repository moves its own pins (`cmake/PpPins.cmake`) for its own changes and then tags; consumers pin a
tag and move it after. To work on this repository and a consumer at once, build the consumer against a checkout:
`-DPP_CPP_REALTIME_SOURCE_DIR=…`, or `-DPP_SIBLINGS_DIR=..` for every library.
